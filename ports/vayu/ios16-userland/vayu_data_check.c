/*
 * vayu_data_check: whether the cellular data session that CommCenter's shim started can carry
 * packets, asked one layer at a time from userland.
 *
 * The kernel side is the IPA downlink receiver (bsd/dev/vayu_ipa_dl_fix4.inc) and the interface the
 * WDS session configured (en1 -> pdp_ip0, bsd/dev/vayu_cell_net.c). This program never configures
 * anything and never starts anything: it reads the interface the kernel already has and, with
 * VAYU_DATA_CHECK=1 in the environment, sends the smallest traffic that tells each layer apart:
 *
 *   addr            the interface, whether it is up, its address, netmask and MTU (read only)
 *   dns HOST        getaddrinfo(), which goes to mDNSResponder and from there to the servers the
 *                   session's settings name -- the first layer that needs a real downlink
 *   icmp HOST       one ICMP echo (SOCK_DGRAM ICMP as ping(8) uses it, SOCK_RAW if the kernel
 *                   refuses the dgram form) -- the layer that shows the downlink as a round trip
 *   tcp HOST [PORT] one TCP handshake, 443 by default: the SYN leaves, the SYN-ACK must come
 *   tls HOST [PORT] the first flight of a TLS 1.2/1.3 handshake: a real ClientHello (SNI, the
 *                   modern cipher suites, supported_versions, ALPN h2/http/1.1) goes out and the
 *                   server's ServerHello is parsed -- version, cipher suite, ALPN, and whether an
 *                   alert came instead.  It stops there: no handshake is completed and no
 *                   certificate chain is verified (that needs a trust store and the signature
 *                   algorithms), and the program says so on the line it prints
 *   http HOST [PATH]
 *                   the same socket on port 80 with "GET <path> HTTP/1.1" -- a whole request and
 *                   the first line of the answer, so a proxy or a captive portal is told apart from
 *                   a dead link
 *
 *   vayu_data_check                        every step, with the defaults below
 *   vayu_data_check addr                   only the read-only view (no packet is sent)
 *   vayu_data_check icmp HOST tls HOST 443 http HOST /generate_204
 *
 *   -i NAME  interface (default pdp_ip0)     -t SECONDS  timeout per step (default 2, max 30)
 *   -v       the errno of every failing call
 *
 * VAYU_DATA_CHECK=1 is required for every step that sends a packet; without it the program prints
 * the interface and exits 2, the same rule the kernel side follows, where nothing new runs without
 * its boot argument. No secret is read or printed: nothing of the SIM's identity, no card or
 * subscriber identifier, no number, no key. This host's own address is shown with its last octet
 * masked, the way the kernel logs it; the names and public addresses of the servers asked are the
 * answers themselves.
 *
 * Built by userland/build.sh (obj/vayu_data_check), run by hand or by a run script. There is no job
 * that starts it at boot, so a phone that boots with the defaults sends nothing.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <mach/mach_time.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define DEFAULT_HOST      "captive.apple.com"
#define DEFAULT_TLS_PORT  443
#define ICMP_PAYLOAD      16
#define ICMP_SEQUENCE     0x5601
#define ADDRESS_TEXT      32

static const char *interface_name = "pdp_ip0";
static double timeout_seconds = 2.0;
static bool verbose;

static double
now_seconds(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return (double)mach_absolute_time() * base.numer / base.denom / 1e9;
}

/* A dotted quad; with the last octet masked when it is this host's own address. */
static void
address_text(struct in_addr address, char *buffer, size_t size, bool mask_last)
{
	const uint8_t *b = (const uint8_t *)&address.s_addr;

	if (mask_last) {
		snprintf(buffer, size, "%u.%u.%u.x", b[0], b[1], b[2]);
	} else {
		snprintf(buffer, size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
	}
}

static void
fail(const char *what, int error)
{
	if (verbose) {
		printf("vayu_data_check: %s: errno %d (%s)\n", what, error, strerror(error));
	} else {
		printf("vayu_data_check: %s: %s\n", what, strerror(error));
	}
}

/* ---- addr: what the kernel has, read only -------------------------------------------------- */

static bool
check_address(void)
{
	struct ifaddrs *list = NULL, *a, *head;
	struct in_addr address = { 0 }, mask = { 0 };
	uint8_t address6[16] = { 0 };
	bool found = false, up = false, has_address = false, has_address6 = false;
	struct ifreq request;
	char where[ADDRESS_TEXT], what[ADDRESS_TEXT];
	int fd, mtu = 0;

	if (getifaddrs(&list) != 0) {
		fail("getifaddrs", errno);
		return false;
	}
	head = list;
	for (a = list; a != NULL; a = a->ifa_next) {
		if (a->ifa_name == NULL || strcmp(a->ifa_name, interface_name) != 0) continue;
		found = true;
		up = (a->ifa_flags & IFF_UP) != 0;
		if (a->ifa_addr == NULL) continue;
		if (a->ifa_addr->sa_family == AF_INET6) {
			/* vayu_cell_ipv6=1: whatever in6 holds -- link-local from ND, or a global one */
			memcpy(address6, &((struct sockaddr_in6 *)a->ifa_addr)->sin6_addr, sizeof(address6));
			has_address6 = true;
			continue;
		}
		if (a->ifa_addr->sa_family != AF_INET) continue;
		address = ((struct sockaddr_in *)a->ifa_addr)->sin_addr;
		if (a->ifa_netmask != NULL) {
			mask = ((struct sockaddr_in *)a->ifa_netmask)->sin_addr;
		}
		has_address = true;
	}
	freeifaddrs(head);
	if (!found) {
		printf("vayu_data_check: %s: the interface does not exist (no WDS session has "
		    "configured it)\n", interface_name);
		return false;
	}
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd >= 0) {
		memset(&request, 0, sizeof(request));
		strlcpy(request.ifr_name, interface_name, sizeof(request.ifr_name));
		if (ioctl(fd, SIOCGIFMTU, &request) == 0) {
			mtu = request.ifr_mtu;
		}
		close(fd);
	}
	if (has_address6) {
		/* Only the first two groups: the rest of an address is the operator's to know. */
		printf("vayu_data_check: %s: inet6 %02x%02x:%02x%02x:...:x\n", interface_name,
		    address6[0], address6[1], address6[2], address6[3]);
	}
	if (!has_address) {
		printf("vayu_data_check: %s: %s, mtu %d, no IPv4 address\n", interface_name,
		    up ? "up" : "down", mtu);
		return false;
	}
	address_text(address, where, sizeof(where), true);
	address_text(mask, what, sizeof(what), false);
	printf("vayu_data_check: %s: %s, mtu %d, address %s mask %s\n", interface_name,
	    up ? "up" : "down", mtu, where, what);
	return up;
}

/* ---- dns: the name service the session's settings feed -------------------------------------- */

static bool
check_dns(const char *host, struct in_addr *first)
{
	struct addrinfo hints, *answer = NULL, *a;
	double started = now_seconds();
	int ret, count = 0;
	char text[ADDRESS_TEXT];

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	ret = getaddrinfo(host, NULL, &hints, &answer);
	if (ret != 0) {
		printf("vayu_data_check: dns %s: %s (%d) after %.0f ms\n", host,
		    ret == EAI_SYSTEM ? strerror(errno) : gai_strerror(ret), ret,
		    (now_seconds() - started) * 1000.0);
		return false;
	}
	for (a = answer; a != NULL; a = a->ai_next) {
		if (a->ai_family != AF_INET) continue;
		if (count == 0 && first != NULL) {
			*first = ((struct sockaddr_in *)a->ai_addr)->sin_addr;
		}
		count++;
	}
	if (count == 0) {
		printf("vayu_data_check: dns %s: no IPv4 address in the answer\n", host);
	} else if (first == NULL) {
		printf("vayu_data_check: dns %s: %d address(es) after %.0f ms\n", host, count,
		    (now_seconds() - started) * 1000.0);
	} else {
		address_text(*first, text, sizeof(text), false);
		printf("vayu_data_check: dns %s: %d address(es), first %s after %.0f ms\n", host,
		    count, text, (now_seconds() - started) * 1000.0);
	}
	freeaddrinfo(answer);
	return count > 0;
}

/* ---- icmp: one echo, the layer that shows the downlink as a round trip ---------------------- */

static uint16_t
checksum(const uint8_t *data, size_t length)
{
	uint32_t sum = 0;

	for (size_t i = 0; i + 1 < length; i += 2) {
		sum += (uint32_t)data[i] << 8 | data[i + 1];
	}
	if (length & 1) {
		sum += (uint32_t)data[length - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

static bool
check_icmp(struct in_addr target)
{
	struct sockaddr_in peer;
	uint8_t packet[8 + ICMP_PAYLOAD], reply[64];
	struct pollfd waiting;
	char text[ADDRESS_TEXT];
	double started;
	ssize_t got;
	int fd, type = SOCK_DGRAM;
	uint16_t sum;

	address_text(target, text, sizeof(text), false);
	memset(&peer, 0, sizeof(peer));
	peer.sin_len = sizeof(peer);
	peer.sin_family = AF_INET;
	peer.sin_addr = target;
	fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
	if (fd < 0) {
		type = SOCK_RAW;
		fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
	}
	if (fd < 0) {
		fail("socket(ICMP)", errno);
		return false;
	}
	memset(packet, 0, sizeof(packet));
	packet[0] = 8;                        /* echo request */
	packet[4] = (uint8_t)(getpid() >> 8); /* identifier; the kernel rewrites it for SOCK_DGRAM */
	packet[5] = (uint8_t)getpid();
	packet[6] = (uint8_t)(ICMP_SEQUENCE >> 8);
	packet[7] = (uint8_t)ICMP_SEQUENCE;
	for (unsigned i = 0; i < ICMP_PAYLOAD; i++) {
		packet[8 + i] = (uint8_t)('a' + (i % 26));
	}
	sum = checksum(packet, sizeof(packet));
	packet[2] = (uint8_t)(sum >> 8);
	packet[3] = (uint8_t)sum;
	started = now_seconds();
	if (sendto(fd, packet, sizeof(packet), 0, (struct sockaddr *)&peer, sizeof(peer)) !=
	    (ssize_t)sizeof(packet)) {
		fail("sendto(ICMP)", errno);
		close(fd);
		return false;
	}
	waiting.fd = fd;
	waiting.events = POLLIN;
	waiting.revents = 0;
	for (;;) {
		double left = timeout_seconds - (now_seconds() - started);
		int ready;

		if (left <= 0) break;
		ready = poll(&waiting, 1, (int)(left * 1000.0));
		if (ready < 0) {
			if (errno == EINTR) continue;
			fail("poll(ICMP)", errno);
			break;
		}
		if (ready == 0) break;
		got = recv(fd, reply, sizeof(reply), 0);
		if (got < 8) continue;
		/* SOCK_DGRAM ICMP hands over the ICMP message alone; SOCK_RAW hands over the IPv4
		 * header too, so the message starts at the IHL the sender wrote. */
		if (type == SOCK_RAW) {
			size_t header = (size_t)(reply[0] & 15) * 4;

			if ((size_t)got < header + 8) continue;
			memmove(reply, reply + header, (size_t)got - header);
			got -= (ssize_t)header;
		}
		if (reply[0] != 0 || reply[1] != 0) continue;   /* not an echo reply */
		if (reply[6] != (uint8_t)(ICMP_SEQUENCE >> 8) ||
		    reply[7] != (uint8_t)ICMP_SEQUENCE) continue;
		printf("vayu_data_check: icmp %s: echo reply in %.0f ms (%zd bytes, %s)\n", text,
		    (now_seconds() - started) * 1000.0, got,
		    type == SOCK_DGRAM ? "SOCK_DGRAM" : "SOCK_RAW");
		close(fd);
		return true;
	}
	printf("vayu_data_check: icmp %s: no echo reply within %.1f s\n", text, timeout_seconds);
	close(fd);
	return false;
}

/* ---- tcp and http: one handshake, then optionally one request ------------------------------ */

static int
connect_timeout(struct in_addr target, unsigned port, double *elapsed)
{
	struct sockaddr_in peer;
	struct pollfd waiting;
	double started = now_seconds();
	socklen_t length = sizeof(int);
	int fd, flags, error = 0;

	memset(&peer, 0, sizeof(peer));
	peer.sin_len = sizeof(peer);
	peer.sin_family = AF_INET;
	peer.sin_port = htons((uint16_t)port);
	peer.sin_addr = target;
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		fail("socket(TCP)", errno);
		return -1;
	}
	flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
		fail("fcntl(O_NONBLOCK)", errno);
		close(fd);
		return -1;
	}
	if (connect(fd, (struct sockaddr *)&peer, sizeof(peer)) != 0 && errno != EINPROGRESS) {
		fail("connect", errno);
		close(fd);
		return -1;
	}
	waiting.fd = fd;
	waiting.events = POLLOUT;
	waiting.revents = 0;
	for (;;) {
		double left = timeout_seconds - (now_seconds() - started);
		int ready;

		if (left <= 0) {
			printf("vayu_data_check: tcp %u: no answer within %.1f s\n", port,
			    timeout_seconds);
			close(fd);
			return -1;
		}
		ready = poll(&waiting, 1, (int)(left * 1000.0));
		if (ready < 0) {
			if (errno == EINTR) continue;
			fail("poll(TCP)", errno);
			close(fd);
			return -1;
		}
		if (ready > 0) break;
	}
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error != 0) {
		printf("vayu_data_check: tcp %u: %s\n", port, strerror(error ? error : errno));
		close(fd);
		return -1;
	}
	*elapsed = now_seconds() - started;
	return fd;
}

static bool
check_tcp(struct in_addr target, unsigned port)
{
	double elapsed = 0;
	int fd = connect_timeout(target, port, &elapsed);

	if (fd < 0) return false;
	printf("vayu_data_check: tcp %u: connected in %.0f ms\n", port, elapsed * 1000.0);
	close(fd);
	return true;
}

static bool
check_http(struct in_addr target, const char *host, const char *path)
{
	char request[512], answer[512];
	double elapsed = 0, started;
	size_t used = 0;
	int fd = connect_timeout(target, 80, &elapsed), attempts;
	char *end;

	if (fd < 0) return false;
	printf("vayu_data_check: http: connected in %.0f ms\n", elapsed * 1000.0);
	snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: "
	    "vayu_data_check\r\nAccept: */*\r\nConnection: close\r\n\r\n", path, host);
	if (write(fd, request, strlen(request)) != (ssize_t)strlen(request)) {
		fail("write(HTTP)", errno);
		close(fd);
		return false;
	}
	started = now_seconds();
	answer[0] = 0;
	for (attempts = 0; attempts < 8 && used < sizeof(answer) - 1; attempts++) {
		struct pollfd waiting = { .fd = fd, .events = POLLIN, .revents = 0 };
		double left = timeout_seconds - (now_seconds() - started);
		ssize_t got;

		if (left <= 0) break;
		if (poll(&waiting, 1, (int)(left * 1000.0)) <= 0) break;
		got = read(fd, answer + used, sizeof(answer) - 1 - used);
		if (got <= 0) break;
		used += (size_t)got;
		answer[used] = 0;
		if (strstr(answer, "\r\n") != NULL) break;
	}
	close(fd);
	if (used == 0) {
		printf("vayu_data_check: http %s%s: no answer within %.1f s\n", host, path,
		    timeout_seconds);
		return false;
	}
	end = strstr(answer, "\r\n");
	if (end != NULL) {
		*end = 0;
	}
	printf("vayu_data_check: http %s%s: %s after %.0f ms\n", host, path, answer,
	    (now_seconds() - started) * 1000.0);
	if (strncmp(answer, "HTTP/1.", 7) != 0) {
		printf("vayu_data_check: http: the first line is not an HTTP status line\n");
		return false;
	}
	return true;
}

/* ---- tls: the first flight of a handshake, and what the server picked ------------------------ */

/*
 * TLS 1.2/1.3 as far as the server's first flight: the ClientHello below is a real one (SNI, the
 * cipher suites this program can name, supported_groups, signature_algorithms, ALPN h2/http/1.1,
 * supported_versions 1.3 and 1.2, and a key share for x25519), and the answer is parsed rather
 * than assumed. What that establishes is the transport: a captive portal, a plain-HTTP port, a
 * reset in the middle and a TLS server that refuses the client are all told apart, and the version,
 * cipher suite and ALPN the server chose are printed. The handshake is deliberately not completed
 * and the certificate chain is not verified -- that needs a trust store and the signature
 * primitives, which this program does not carry -- so the line says so instead of claiming HTTPS.
 */
#define TLS_RECORD_CHANGE_CIPHER 20
#define TLS_RECORD_ALERT         21
#define TLS_RECORD_HANDSHAKE     22
#define TLS_HANDSHAKE_CLIENT_HELLO  1
#define TLS_HANDSHAKE_SERVER_HELLO  2
#define TLS_HANDSHAKE_CERTIFICATE   11
#define TLS_ALERT_CLOSE_NOTIFY      0
#define TLS_ALERT_LEVEL_WARNING     1
#define TLS_RECORD_MAX              18432

static void
tls_put16(uint8_t *to, uint16_t value)
{
	to[0] = (uint8_t)(value >> 8);
	to[1] = (uint8_t)value;
}

static uint16_t
tls_get16(const uint8_t *from)
{
	return (uint16_t)(from[0] << 8 | from[1]);
}

static const char *
tls_version_name(uint16_t version)
{
	switch (version) {
	case 0x0301: return "TLS 1.0";
	case 0x0302: return "TLS 1.1";
	case 0x0303: return "TLS 1.2";
	case 0x0304: return "TLS 1.3";
	default: return NULL;
	}
}

/* The suites this program offers, by their IANA names (RFC 8446 B.4, RFC 5289, RFC 7905, RFC 5288). */
static const char *
tls_suite_name(uint16_t suite)
{
	switch (suite) {
	case 0x1301: return "TLS_AES_128_GCM_SHA256";
	case 0x1302: return "TLS_AES_256_GCM_SHA384";
	case 0x1303: return "TLS_CHACHA20_POLY1305_SHA256";
	case 0xc02b: return "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256";
	case 0xc02f: return "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256";
	case 0xc02c: return "TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384";
	case 0xc030: return "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384";
	case 0xcca8: return "TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256";
	case 0xcca9: return "TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256";
	case 0x009c: return "TLS_RSA_WITH_AES_128_GCM_SHA256";
	case 0x009d: return "TLS_RSA_WITH_AES_256_GCM_SHA384";
	default: return NULL;
	}
}

/* The alert descriptions of RFC 8446 6 and RFC 5246 7.2, the ones a server sends in practice. */
static const char *
tls_alert_name(uint8_t description)
{
	switch (description) {
	case 0: return "close_notify";
	case 10: return "unexpected_message";
	case 20: return "bad_record_mac";
	case 22: return "record_overflow";
	case 40: return "handshake_failure";
	case 42: return "bad_certificate";
	case 47: return "illegal_parameter";
	case 48: return "unknown_ca";
	case 49: return "access_denied";
	case 70: return "protocol_version";
	case 71: return "insufficient_security";
	case 80: return "internal_error";
	case 86: return "inappropriate_fallback";
	case 90: return "user_canceled";
	case 100: return "no_renegotiation";
	case 109: return "missing_extension";
	case 110: return "unsupported_extension";
	case 112: return "unrecognized_name";
	case 115: return "unknown_psk_identity";
	case 116: return "certificate_required";
	case 120: return "no_application_protocol";
	default: return NULL;
	}
}

/*
 * The ClientHello, in one record. Written by hand because there is no TLS library in this image to
 * ask: every number below is a wire constant (RFC 8446 4.1.2 for the layout, 9.2 for the cipher
 * suites and 4.2 for the extensions), and the random values come from arc4random_buf().
 */
static size_t
tls_client_hello(uint8_t *out, size_t capacity, const char *host)
{
	static const uint16_t suites[] = {
		0x1301, 0x1302, 0x1303, 0xc02b, 0xc02f, 0xc02c, 0xc030, 0xcca8, 0xcca9, 0x009c, 0x009d,
	};
	static const uint16_t groups[] = { 0x001d, 0x0017 };            /* x25519, secp256r1 */
	static const uint16_t signatures[] = { 0x0403, 0x0401, 0x0804, 0x0503, 0x0805 };
	uint8_t random[64];
	uint8_t *body, *extensions, *list;
	size_t body_length, extensions_length, host_length = strlen(host), at;
	bool sni = inet_pton(AF_INET, host, random) != 1;

	if (capacity < 512 || host_length > 200) {
		return 0;
	}
	/* 5-byte record header, then the handshake header, then the fixed half of the ClientHello. */
	out[0] = TLS_RECORD_HANDSHAKE;
	tls_put16(out + 1, 0x0301);                     /* legacy_record_version, RFC 8446 5.1 */
	body = out + 5;
	body[0] = TLS_HANDSHAKE_CLIENT_HELLO;
	arc4random_buf(random, sizeof(random));
	body[4] = 0x03; body[5] = 0x03;                 /* legacy_version: TLS 1.2 or above */
	memcpy(body + 6, random, 32);                   /* ClientHello.random */
	body[38] = 32;                                  /* legacy_session_id: 32 bytes, 4.1.2 */
	memcpy(body + 39, random + 32, 32);
	at = 71;                                        /* after the session id */
	tls_put16(body + at, (uint16_t)(sizeof(suites) / sizeof(suites[0]) * 2));
	at += 2;
	for (unsigned i = 0; i < sizeof(suites) / sizeof(suites[0]); i++) {
		tls_put16(body + at, suites[i]);
		at += 2;
	}
	body[at++] = 1;                                 /* one compression method */
	body[at++] = 0;                                 /* null */
	extensions = body + at;
	at += 2;                                        /* the extensions' length goes here */
	list = body + at;

	/* server_name (RFC 6066 3): only a name is a name; a literal address is not sent as one. */
	if (sni) {
		size_t name_length = host_length;
		size_t entry = 5 + name_length;

		if (entry > 0xffff) {
			return 0;
		}
		tls_put16(list, 0x0000);
		tls_put16(list + 2, (uint16_t)entry);
		tls_put16(list + 4, (uint16_t)(entry - 2));
		list[6] = 0;                                /* host_name */
		tls_put16(list + 7, (uint16_t)name_length);
		memcpy(list + 9, host, name_length);
		list += 4 + entry;
	}
	tls_put16(list, 0x000a);                        /* supported_groups */
	tls_put16(list + 2, (uint16_t)(2 + sizeof(groups)));
	tls_put16(list + 4, (uint16_t)sizeof(groups));
	tls_put16(list + 6, groups[0]);
	tls_put16(list + 8, groups[1]);
	list += 4 + 2 + sizeof(groups);
	tls_put16(list, 0x000b);                        /* ec_point_formats: uncompressed */
	tls_put16(list + 2, 2);
	list[4] = 1;
	list[5] = 0;
	list += 6;
	tls_put16(list, 0x000d);                        /* signature_algorithms */
	tls_put16(list + 2, (uint16_t)(2 + sizeof(signatures)));
	tls_put16(list + 4, (uint16_t)sizeof(signatures));
	for (unsigned i = 0; i < sizeof(signatures) / sizeof(signatures[0]); i++) {
		tls_put16(list + 6 + 2 * i, signatures[i]);
	}
	list += 4 + 2 + sizeof(signatures);
	tls_put16(list, 0x0010);                        /* ALPN (RFC 7301) */
	tls_put16(list + 2, 2 + 3 + 1 + 8);
	tls_put16(list + 4, 3 + 1 + 8);
	list[6] = 2;
	list[7] = 'h';
	list[8] = '2';
	list[9] = 8;
	memcpy(list + 10, "http/1.1", 8);
	list += 4 + 2 + 3 + 1 + 8;
	tls_put16(list, 0x002b);                        /* supported_versions (RFC 8446 4.2.1) */
	tls_put16(list + 2, 5);
	list[4] = 4;                                    /* the list's own length, in bytes */
	tls_put16(list + 5, 0x0304);
	tls_put16(list + 7, 0x0303);
	list += 9;
	tls_put16(list, 0x0033);                        /* key_share: one x25519 share, 4.2.8 */
	tls_put16(list + 2, 2 + 4 + 32);
	tls_put16(list + 4, 4 + 32);
	tls_put16(list + 6, 0x001d);
	tls_put16(list + 8, 32);
	arc4random_buf(list + 10, 32);
	list += 4 + 2 + 4 + 32;

	extensions_length = (size_t)(list - (extensions + 2));
	tls_put16(extensions, (uint16_t)extensions_length);
	body_length = (size_t)(list - body);            /* handshake type and length included */
	body[1] = (uint8_t)((body_length - 4) >> 16);
	body[2] = (uint8_t)((body_length - 4) >> 8);
	body[3] = (uint8_t)(body_length - 4);
	tls_put16(out + 3, (uint16_t)body_length);
	if (body_length + 5 > 16384) {
		return 0;
	}
	return body_length + 5;
}

/*
 * One record into `record`: the five header bytes first, the body right after them, so record[0] is
 * the content type and record[5] the first body byte. Returns the body's length, or -1 on a
 * timeout, a short read or a record larger than `capacity` holds.
 */
static ssize_t
tls_read_record(int fd, uint8_t *record, size_t capacity, double deadline)
{
	size_t got = 0, want;

	while (got < 5) {
		double left = deadline - now_seconds();
		struct pollfd waiting = { .fd = fd, .events = POLLIN, .revents = 0 };
		ssize_t part;

		if (left <= 0) {
			return -1;
		}
		if (poll(&waiting, 1, (int)(left * 1000.0)) <= 0) {
			return -1;
		}
		part = read(fd, record + got, 5 - got);
		if (part <= 0) {
			return -1;
		}
		got += (size_t)part;
	}
	want = tls_get16(record + 3);
	if (want == 0 || want + 5 > capacity) {
		return -1;
	}
	got = 0;
	while (got < want) {
		double left = deadline - now_seconds();
		struct pollfd waiting = { .fd = fd, .events = POLLIN, .revents = 0 };
		ssize_t part;

		if (left <= 0) {
			return -1;
		}
		if (poll(&waiting, 1, (int)(left * 1000.0)) <= 0) {
			return -1;
		}
		part = read(fd, record + 5 + got, want - got);
		if (part <= 0) {
			return -1;
		}
		got += (size_t)part;
	}
	return (ssize_t)want;
}

/*
 * The ServerHello: legacy_version, random, session id, cipher suite, compression, extensions. Only
 * the fields a reader can act on are taken -- the version the supported_versions extension names,
 * the cipher suite, and the ALPN protocol the server chose.
 */
static bool
tls_parse_server_hello(const uint8_t *handshake, size_t length, unsigned *version,
    uint16_t *suite, char *alpn, size_t alpn_size)
{
	const uint8_t *extensions, *end;
	size_t session_length, extensions_length;

	if (length < 39 || handshake[0] != TLS_HANDSHAKE_SERVER_HELLO) {
		return false;
	}
	*version = tls_get16(handshake + 4);
	session_length = handshake[38];
	if (39 + session_length + 3 > length) {
		return false;
	}
	*suite = tls_get16(handshake + 39 + session_length);
	extensions = handshake + 39 + session_length + 3;   /* cipher suite and compression */
	if (extensions + 2 > handshake + length) {
		return true;                                /* no extensions: the legacy version stands */
	}
	extensions_length = tls_get16(extensions);
	extensions += 2;
	end = extensions + extensions_length;
	if (end > handshake + length) {
		end = handshake + length;
	}
	while (extensions + 4 <= end) {
		uint16_t type = tls_get16(extensions);
		uint16_t size = tls_get16(extensions + 2);
		const uint8_t *data = extensions + 4;

		if (data + size > end) {
			break;
		}
		if (type == 0x002b && size >= 2) {
			*version = tls_get16(data);             /* the version 1.3 negotiated in */
		} else if (type == 0x0010 && size >= 3) {
			size_t name_length = data[2];

			if (2u + 1u + name_length <= size && name_length < alpn_size) {
				memcpy(alpn, data + 3, name_length);
				alpn[name_length] = 0;
			}
		}
		extensions = data + size;
	}
	return true;
}

static bool
check_tls(struct in_addr target, const char *host, unsigned port)
{
	uint8_t hello[1024], record[TLS_RECORD_MAX];
	char text[ADDRESS_TEXT], alpn[32] = { 0 };
	uint16_t suite = 0;
	unsigned version = 0, certificates = 0;
	bool server_hello = false;
	double elapsed = 0, deadline, started;
	size_t hello_length;
	int fd = connect_timeout(target, port, &elapsed), records;

	address_text(target, text, sizeof(text), false);
	if (fd < 0) {
		return false;
	}
	hello_length = tls_client_hello(hello, sizeof(hello), host);
	if (hello_length == 0) {
		printf("vayu_data_check: tls %s:%u: the ClientHello does not fit %zu bytes\n", text, port,
		    sizeof(hello));
		close(fd);
		return false;
	}
	if (write(fd, hello, hello_length) != (ssize_t)hello_length) {
		fail("write(ClientHello)", errno);
		close(fd);
		return false;
	}
	printf("vayu_data_check: tls %s:%u: connected in %.0f ms, ClientHello %zu bytes sent\n",
	    text, port, elapsed * 1000.0, hello_length);
	started = now_seconds();
	deadline = started + timeout_seconds;
	for (records = 0; records < 4; records++) {
		ssize_t length = tls_read_record(fd, record, sizeof(record), deadline);
		uint8_t type;
		const uint8_t *handshake;
		size_t handshake_length;

		if (length < 0) {
			break;                          /* a timeout here is the answer: nothing came */
		}
		type = record[0];
		if (type == TLS_RECORD_ALERT) {
			uint8_t level = length >= 6 ? record[5] : 0xff;
			uint8_t description = length >= 7 ? record[6] : 0xff;
			const char *name = tls_alert_name(description);

			printf("vayu_data_check: tls %s:%u: the server sent an alert %s (%u)%s in %.0f ms\n",
			    text, port, name != NULL ? name : "of unknown description", description,
			    level == 2 ? " at fatal level" : "", (now_seconds() - started) * 1000.0);
			close(fd);
			return false;
		}
		if (type != TLS_RECORD_HANDSHAKE || length < 4) {
			continue;                       /* not the handshake record this step reads */
		}
		handshake = record + 5;
		handshake_length = ((size_t)record[6] << 16) | ((size_t)record[7] << 8) | record[8];
		if (handshake_length + 4 > (size_t)length) {
			handshake_length = (size_t)length - 4;
		}
		if (handshake[0] == TLS_HANDSHAKE_SERVER_HELLO &&
		    tls_parse_server_hello(handshake, handshake_length + 4, &version, &suite, alpn,
		    sizeof(alpn))) {
			const char *suite_name = tls_suite_name(suite);
			const char *version_name = tls_version_name((uint16_t)version);

			printf("vayu_data_check: tls %s:%u: ServerHello %s, cipher 0x%04x (%s)%s%s in "
			    "%.0f ms\n", text, port,
			    version_name != NULL ? version_name : "of an unknown version", suite,
			    suite_name != NULL ? suite_name : "an unnamed suite",
			    alpn[0] != 0 ? ", ALPN " : "", alpn);
			server_hello = true;
			continue;
		}
		if (handshake[0] == TLS_HANDSHAKE_CERTIFICATE) {
			certificates = (unsigned)handshake_length;
			break;                          /* the chain's size is all this step needs */
		}
	}
	/* A close_notify is what a client that stops here sends, so the server's log is not an error. */
	{
		uint8_t goodbye[7] = { TLS_RECORD_ALERT, 0x03, 0x03, 0x00, 0x02, TLS_ALERT_LEVEL_WARNING,
		    TLS_ALERT_CLOSE_NOTIFY };

		(void)write(fd, goodbye, sizeof(goodbye));
	}
	close(fd);
	if (!server_hello) {
		printf("vayu_data_check: tls %s:%u: no ServerHello within %.1f s (the record did not "
		    "come back)\n", text, port, timeout_seconds);
		return false;
	}
	if (certificates != 0) {
		printf("vayu_data_check: tls %s:%u: the certificate message is %u bytes; the chain is "
		    "not verified here\n", text, port, certificates);
	}
	printf("vayu_data_check: tls %s:%u: the first flight completed in %.0f ms\n", text, port,
	    (now_seconds() - started) * 1000.0);
	return true;
}

/* ---- main ---------------------------------------------------------------------------------- */

static void
usage(void)
{
	printf("usage: vayu_data_check [addr|dns HOST|icmp HOST|tcp HOST [PORT]|tls HOST [PORT]|"
	    "http HOST [PATH]] ...\n       -i NAME (default %s)  -t SECONDS (default 2)  -v\n",
	    interface_name);
}

int
main(int argc, char **argv)
{
	const char *steps[16], *resolved = NULL, *allow;
	int step_count = 0, failures = 0, i;
	bool have_address, traffic, gated = false;
	struct in_addr first = { 0 };
	const char *host = DEFAULT_HOST;
	unsigned port;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
			interface_name = argv[++i];
		} else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
			timeout_seconds = atof(argv[++i]);
			if (timeout_seconds < 0.2) timeout_seconds = 0.2;
			if (timeout_seconds > 30.0) timeout_seconds = 30.0;
		} else if (strcmp(argv[i], "-v") == 0) {
			verbose = true;
		} else if (argv[i][0] == '-' && argv[i][1] != 0) {
			usage();
			return 2;
		} else if (step_count < (int)(sizeof(steps) / sizeof(steps[0]))) {
			steps[step_count++] = argv[i];
		} else {
			printf("vayu_data_check: too many steps (at most %zu)\n",
			    sizeof(steps) / sizeof(steps[0]));
			return 2;
		}
	}
	if (step_count == 0) {
		steps[step_count++] = "addr";
		steps[step_count++] = "dns";
		steps[step_count++] = "icmp";
		steps[step_count++] = "tcp";
		steps[step_count++] = "tls";
		steps[step_count++] = "http";
	}
	traffic = step_count > 1 || strcmp(steps[0], "addr") != 0;
	allow = getenv("VAYU_DATA_CHECK");
	if (traffic && (allow == NULL || strcmp(allow, "1") != 0)) {
		printf("vayu_data_check: VAYU_DATA_CHECK=1 is not set: read only, no packet is sent\n");
		gated = true;
		step_count = 1;
		steps[0] = "addr";
	}
	have_address = check_address();
	if (gated) {
		return 2;
	}
	if (!have_address && step_count == 1) {
		return 1;
	}
	for (i = 0; i < step_count; i++) {
		const char *step = steps[i];

		if (strcmp(step, "addr") == 0) {
			continue;               /* printed above; it is the gate for the rest */
		}
		if (strcmp(step, "dns") == 0) {
			if (i + 1 < step_count) host = steps[++i];
			if (!check_dns(host, &first)) failures++;
			else resolved = host;
			continue;
		}
		if (strcmp(step, "icmp") == 0 || strcmp(step, "tcp") == 0 ||
		    strcmp(step, "tls") == 0 || strcmp(step, "http") == 0) {
			if (i + 1 < step_count) host = steps[++i];
			/* A name is resolved for the step that asks for it, once: the address of an
			 * earlier name is never sent to a later one. */
			if (resolved == NULL || strcmp(resolved, host) != 0) {
				if (!check_dns(host, &first)) {
					printf("vayu_data_check: %s %s: no address to send to\n", step,
					    host);
					failures++;
					continue;
				}
				resolved = host;
			}
			if (strcmp(step, "icmp") == 0) {
				if (!check_icmp(first)) failures++;
			} else if (strcmp(step, "tcp") == 0 || strcmp(step, "tls") == 0) {
				port = DEFAULT_TLS_PORT;
				if (i + 1 < step_count && steps[i + 1][0] >= '0' &&
				    steps[i + 1][0] <= '9') {
					port = (unsigned)atoi(steps[++i]);
				}
				if (strcmp(step, "tcp") == 0) {
					if (!check_tcp(first, port)) failures++;
				} else if (!check_tls(first, host, port)) {
					failures++;
				}
			} else if (!check_http(first, host, i + 1 < step_count &&
			    steps[i + 1][0] == '/' ? steps[++i] : "/")) {
				failures++;
			}
			continue;
		}
		printf("vayu_data_check: unknown step \"%s\"\n", step);
		usage();
		return 2;
	}
	printf("vayu_data_check: %s\n", failures ? "not every step passed" : "every step passed");
	return failures ? 1 : 0;
}
