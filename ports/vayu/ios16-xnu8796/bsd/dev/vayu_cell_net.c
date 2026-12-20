/*
 * en1 / pdp_ip0: the modem's raw IPv4 data path as a real interface, for the POCO X3 Pro
 * (vayu, SM8150-AC). vayu_cell_net=1 keeps the bring-up name en1; vayu_wds=1 creates pdp_ip0,
 * the name configd and a CommCenter-less stack look for, and disables IPv6 on it.
 *
 * The control plane (bsd/dev/vayu_cell_data.c) leaves an IPv4 session behind: WDS says the
 * address, mask, gateway, DNS and MTU, and WDA says the packets are raw IP inside QMAP on mux 1.
 * This file is the smallest interface that can carry that: no Ethernet header, no ARP, no DHCP,
 * no link-layer address, no CommCenter and no configd. The interface is IFNET_FAMILY_CELLULAR/IFT_CELLULAR,
 * a point-to-point link whose peer is the WDS gateway, BPF sees DLT_RAW, and inbound packets are
 * handed to PF_INET with proto_input() after the QMAP layer has removed its 4-byte header
 * (sys/vayu_cell_qmap.h). en0 and en2 are not touched.
 *
 * The shape of the address setup is the proven one of bsd/dev/vayu_usbnet_ecm.c (itself the
 * ifconfig path): SIOCPROTOATTACH for PF_INET through the plumber this file registers, then
 * SIOCAIFADDR with the address, the netmask, and -- because the link is point-to-point -- the
 * gateway in ifra_broadaddr, then SIOCGIFFLAGS/SIOCSIFFLAGS with IFF_UP. IFF_RUNNING is added
 * afterwards, directly and only after the address and peer were installed, so no KEV_DL_LINK_ON
 * is ever posted. bsd/net/if_gif.c is the model for the raw, headerless interface: ifnet_demux
 * reads the IP version nibble, ifnet_attach_protocol registers an input that only calls
 * proto_input(), and BPF is attached with DLT_RAW. Unlike gif there is no encapsulation and no
 * ifra_dstaddr configuration here.
 *
 * What this file does NOT do, and does not pretend to: it does not make the IPA data path work
 * (vayu_ipa_data_transmit() is the main agent's side), it does not tell configd or CommCenter that
 * there is a network service, it does not publish DNS, and it adds no default route unless
 * vayu_cell_net_default=1. IFF_RUNNING means "the address and peer were installed", not "the
 * Internet works". No KEV_DL_LINK_ON/OFF is posted, so no DHCP client is told that a link came up.
 *
 * Boot args:
 *   vayu_cell_net=0          nothing (the default)
 *   vayu_cell_net=1          attach en1 and start the configuration thread
 *   vayu_wds=1               attach pdp_ip0 instead (IPv4 only, IFEF_IPV6_DISABLED)
 *   vayu_cell_net_default=1  also add a global default route via the session's gateway
 *   vayu_wds_cc=1            with vayu_wds=1: pdp_ip0 is CommCenter's, as on an iPhone -- it sets the
 *                            address (SIOCAIFADDR) and publishes the service to configd, which adds
 *                            the route and DNS; IFF_RUNNING follows IFF_UP once vayu_ipa_data_ready().
 *                            Pair it with vayu_cell_data_port=1 so the kernel starts no session.
 *   vayu_cell_ipv6=0|1       (default 0) 1: plumb PF_INET6 on the interface this boot made: the
 *                            demux recognises the IPv6 version nibble, inbound IPv6 goes to
 *                            PF_INET6, outbound IPv6 leaves through the same QMAP/IPA mux, nd6 may
 *                            attach the link-local address and take an RA, and rx6/tx6 are counted.
 *                            Nothing else: no address is written, no route is added, no DHCPv6 is
 *                            started, and a frame that is not a complete IPv6 datagram is still
 *                            counted as dropped. Overrides vayu_ipv4_only=1 for the cellular
 *                            interface only (en0 stays IPv4-only).
 *
 * vayu_cell_ping_size=N (default 0): even 36..1400-byte IPv4 ICMP probe, bounded by session MTU.
 * vayu_cell_boundary_diag=1 (default 0): boolean DMA checks and owner WDS counters.
 * vayu_cell_probe_udp_dns=1 (default 0): replace the diagnostic ICMP probe with
 * bounded raw UDP/DNS to the current session dns1; no system DNS service changes.
 * vayu_cell_probe_dl3=1 (default 0): one combined non-destructive downlink probe instead of the
 * ICMP pings -- an ICMP echo, a TCP SYN to 443 and a raw UDP DNS query to 8.8.8.8, matched with
 * the same references as the vayu_cell_probe_l3 probe; needs vayu_cell_boundary_diag=1.
 * vayu_cell_probe_dl4=1 (default 0): the same three frames, one step at a time and said step by
 * step -- the frame before it is built, after it is built, before and after it is handed to the
 * IPA path (with the reason vayu_ipa_data.c refused it), and how long the wait between two steps
 * really took. The probe also publishes the step it is in (vayu_cell_probe_dl4_state()), so a
 * probe thread that stops between two steps is reported by the IPA deferred thread
 * (vayu_cell_probe_dl4_check()) instead of leaving a log that simply ends. Same requirements as
 * vayu_cell_probe_dl3; the two never run in one boot.
 *
 * Threading: vayu_cell_net_session() only copies its arguments under a mutex and wakes the thread;
 * vayu_cell_net_input() and the output callback never sleep and never open a socket. The input
 * path logs at most one line per recognised ICMP echo reply (vayu_cell_ping=1).
 * All socket/ioctl/route work happens in the one thread this file starts. Teardown only removes
 * the route and the address it added and clears the flags; the ifnet stays attached, so a later
 * session can reuse it, and every teardown step is tolerant of being already done.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <net/bpf.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <net/route.h>
#include <net/route_private.h>
#include <netinet/in.h>
#include <netinet6/in6_var.h>
#include <netinet6/in6_ifattach.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/hakios.net.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/param.h>
#include <sys/random.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/vayu_cell_net.h>
#include <sys/vayu_cell_probe.h>
#include <sys/vayu_cell_probe_l3.h>
#include <sys/vayu_cell_data.h>
#include <sys/vayu_ipa_data.h>
#include <sys/vayu_street_net_power_logic.h>
extern bool vayu_net_linked(void);
extern bool vayu_en2_isolate(void);

extern void loader_log_putc(char c);
/* The main agent's IPA transmit; it must copy the bytes before returning (the mbuf is freed below). */
extern bool vayu_ipa_data_transmit(uint8_t mux, const void *packet, size_t length);
/* bsd/net/route.c; net/route.h keeps the flags but not the prototype. */
extern int rtrequest(int req, struct sockaddr *dst, struct sockaddr *gateway,
    struct sockaddr *netmask, int flags, struct rtentry **ret_nrt);

#define CELL_NET_PREFIX_EN      "en"
#define CELL_NET_PREFIX_PDP     "pdp_ip"
#define CELL_NET_UNIT_EN        1
#define CELL_NET_UNIT_PDP       0
#define CELL_NET_UNIQUEID_EN    "vayu-cell-net"
#define CELL_NET_UNIQUEID_PDP   "vayu-wds-pdp"
#define CELL_NET_IPV4_MIN       20      /* the smallest IPv4 header */
#define CELL_NET_IPV6_MIN       40      /* the IPv6 header, RFC 8200 3 */

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
}

/* The WDS numbers are host order; the log shows them the way ip4_string does in vayu_cell_data.c. */
static void
ip4_string(char *to, size_t size, uint32_t address)
{
	snprintf(to, size, "%u.%u.%u.%u", (address >> 24) & 0xff, (address >> 16) & 0xff,
	    (address >> 8) & 0xff, address & 0xff);
}

/* Logs only: keep the last octet, mask the rest (the task's rule for the session address). */
static void
ip4_masked(char *to, size_t size, uint32_t address)
{
	snprintf(to, size, "x.x.x.%u", address & 0xff);
}

static uint64_t
cell_net_now_ms(void)
{
	uint64_t uptime, nanoseconds;

	clock_get_uptime(&uptime);
	absolutetime_to_nanoseconds(uptime, &nanoseconds);
	return nanoseconds / NSEC_PER_MSEC;
}

/* RFC 1071, over bytes in network order. */
static uint16_t
cell_net_checksum(const uint8_t *data, size_t length)
{
	uint32_t sum = 0;

	for (size_t i = 0; i + 1 < length; i += 2) {
		sum += ((uint32_t)data[i] << 8) | data[i + 1];
	}
	if ((length & 1) != 0) {
		sum += (uint32_t)data[length - 1] << 8;
	}
	while ((sum >> 16) != 0) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

/* ---- state --------------------------------------------------------------------------------------- */

struct cell_net_request {
	bool     up;
	uint32_t address;
	uint32_t mask;
	uint32_t gateway;
	uint32_t dns1;
	uint32_t dns2;
	uint32_t mtu;
	uint32_t generation;
};

/* What the interface currently has; owned by the configuration thread, copied under the lock. */
struct cell_net_applied {
	bool     address_set;
	bool     route_set;
	bool     fully_configured;
	uint32_t address;
	uint32_t mask;
	uint32_t gateway;
	uint32_t dns1;
	uint32_t dns2;
	uint32_t mtu;
};

static struct {
	ifnet_t ifp;
	bool    started;
	bool    thread_started;
	bool    pdp;                    /* vayu_wds=1: the interface is pdp_ip0, IPv6 disabled */
	bool    ipv6;                   /* vayu_cell_ipv6=1: PF_INET6 is plumbed and carries packets */
	bool    default_route;
	bool    cc;                     /* vayu_wds_cc=1: CommCenter configures pdp_ip0, not this file */
	char    name[IFNAMSIZ];         /* "en1" or "pdp_ip0", decided once by the boot arg */
	struct cell_net_request request;
	bool     pending;
	bool     route_reassert;
	uint32_t request_generation;    /* the last request copied into `request` */
	struct cell_net_applied applied;
	uint32_t applied_generation;
	/* statistics; approximate by nature, the data path does not take the lock */
	volatile uint64_t rx_packets, rx_bytes, rx_dropped;
	volatile uint64_t tx_packets, tx_bytes, tx_dropped;
	volatile uint64_t rx6_packets, rx6_bytes, tx6_packets, tx6_bytes;   /* vayu_cell_ipv6=1 */
} cell_net;

static LCK_GRP_DECLARE(cell_net_lock_group, "vayu-cell-net");
static LCK_MTX_DECLARE(cell_net_lock, &cell_net_lock_group);

/* vayu_cell_ipv6=1: explicit opt-in override of vayu_ipv4_only=1 for the cellular interface
 * (pdp_ip0/en1); checked by bsd/netinet6/in6_ifattach.c while keeping en0 IPv4-only. */
int vayu_cell_ipv6_override;
static uint32_t cell_lte_fix;           /* f38 (vayu_lte_fix=1): RX MRU >= 1500 + unconditional default route reassert */
static uint32_t cell_failover_f41;      /* f41-04 (vayu_cell_failover=1): evict stale en0/en2 default route */

/* Same index line shape as vayu_cell_data.c: vayu-data: S9 EN1|PDP_IP0 IFNET: OK|ERROR ... */
static void
cell_net_stage(const char *result, const char *format, ...)
{
	char detail[180], line[260];
	va_list list;

	va_start(list, format);
	vsnprintf(detail, sizeof(detail), format, list);
	va_end(list);
	snprintf(line, sizeof(line), "vayu-data: S9 %s IFNET: %s %s\n",
	    cell_net.pdp ? "PDP_IP0" : "EN1", result, detail);
	for (const char *c = line; *c != 0; c++) loader_log_putc(*c);
	printf("%s", line);
}


/* Which interface this boot made: "en1" or "pdp_ip0". The userland publisher reads it so that a
 * WDS run and a bring-up run do not need different binaries. */
SYSCTL_DECL(_kern_vayu);
SYSCTL_STRING(_kern_vayu, OID_AUTO, cellular_interface, CTLFLAG_RD | CTLFLAG_LOCKED, cell_net.name, 0,
    "the cellular data interface: en1 (vayu_cell_net=1) or pdp_ip0 (vayu_wds=1)");

/*
 * The IPv6 half of the same interface, and the counters that say whether it carries anything.
 * Read-only: enabling it is a boot argument (vayu_cell_ipv6=1), not something sysctl can flip,
 * because the flags it lifts are checked on paths that must not change under a running stack.
 */
static int
cell_net_ipv6_sysctl SYSCTL_HANDLER_ARGS
{
	char line[256];

	snprintf(line, sizeof(line), "vayu-cell-ipv6: enabled=%u ipv4_only=%d rx4=%llu packets "
	    "%llu bytes tx4=%llu packets %llu bytes rx6=%llu packets %llu bytes tx6=%llu packets "
	    "%llu bytes dropped=%llu\n", cell_net.ipv6 ? 1 : 0, hakios_ipv4_only,
	    (unsigned long long)cell_net.rx_packets, (unsigned long long)cell_net.rx_bytes,
	    (unsigned long long)cell_net.tx_packets, (unsigned long long)cell_net.tx_bytes,
	    (unsigned long long)cell_net.rx6_packets, (unsigned long long)cell_net.rx6_bytes,
	    (unsigned long long)cell_net.tx6_packets, (unsigned long long)cell_net.tx6_bytes,
	    (unsigned long long)cell_net.rx_dropped);
	return sysctl_handle_string(oidp, line, sizeof(line), req);
}
SYSCTL_PROC(_kern_vayu, OID_AUTO, cell_ipv6, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    cell_net_ipv6_sysctl, "A", "the IPv6 path of the cellular interface and rx4/tx4/rx6/tx6");

/* A kernel-side ICMP echo test, the first real packet this port can claim. It is not a socket:
 * the request is built here and handed to the same QMAP/IPA TX path en1 uses, and the matching
 * echo reply is recognised on the RX path before the packet is given to PF_INET. 8.8.8.8 is the
 * task's target; its address is not a secret. */
#define CELL_PING_TARGET        0x08080808u
#define CELL_PING_COUNT         4
#define CELL_PING_INTERVAL_MS   1000
#define CELL_PING_WAIT_MS       5000
#define CELL_PING_SIZE          36      /* 20 IPv4 + 8 ICMP + 8 payload */

static struct {
	bool     enabled;
	bool     done;
	uint32_t id;
	uint32_t sent;
	uint32_t replies;
	uint64_t sent_at[CELL_PING_COUNT];
} cell_ping;

static uint64_t cell_net_now_ms(void);
static uint32_t cell_boundary_diag, cell_probe_udp_dns, cell_ping_size;
static uint32_t cell_ping_from_idle, cell_probe_l3, cell_probe_dl3, cell_probe_dl4;
static struct {
	uint64_t seq;
	struct vayu_cell_idle_sample tx;
	int error;
} cell_idle;
static struct {
	uint32_t generation, local, dns, replies, errors, reply_mask, error_mask, published;
	bool finished;
} cell_dns;
#define CELL_PROBE_LOG(...) do { if (cell_boundary_diag == 1) vayu_cell_boundary_log(__VA_ARGS__); else say(__VA_ARGS__); } while (0)

/* vayu_cell_probe_dl4=1: the probe step the ping thread is in, readable from another thread. */
static struct vayu_cell_probe_dl4_state cell_dl4;

bool
vayu_cell_probe_dl4_state(struct vayu_cell_probe_dl4_state *state)
{
	bool armed;

	if (state == NULL) {
		return false;
	}
	lck_mtx_lock(&cell_net_lock);
	*state = cell_dl4;
	armed = cell_dl4.armed;
	lck_mtx_unlock(&cell_net_lock);
	return armed;
}

static void
cell_net_dl4_step(uint32_t step, uint32_t phase)
{
	lck_mtx_lock(&cell_net_lock);
	cell_dl4.step = step;
	cell_dl4.phase = phase;
	cell_dl4.since_ms = cell_net_now_ms();
	lck_mtx_unlock(&cell_net_lock);
}

static bool
cell_net_dns_send(const struct cell_net_applied *applied, uint32_t generation)
{
	uint8_t packet[VAYU_DNS_PROBE_SIZE];
	unsigned sequence = cell_ping.sent + 1;
	if (!applied->dns1) { CELL_PROBE_LOG("vayu-cell-probe: DNS unavailable (WDS dns1 missing); no packet sent\n"); return false; }
	lck_mtx_lock(&cell_net_lock);
	bool current = cell_net.request.up && generation == cell_net.request_generation && generation == cell_net.applied_generation;
	if (cell_ping.sent && cell_dns.generation != generation) current = false;
	if (current) cell_dns.published = sequence;
	if (current && !cell_ping.sent) {
		cell_dns.generation = generation; cell_dns.local = applied->address; cell_dns.dns = applied->dns1;
	}
	lck_mtx_unlock(&cell_net_lock);
	if (!current) { CELL_PROBE_LOG("vayu-cell-probe: DNS session generation changed; probe stopped\n"); return false; }
	size_t n = vayu_probe_build_dns(packet,sizeof(packet),applied->address,applied->dns1,sequence);
	if (!n) return false;
	if (cell_boundary_diag == 1) vayu_cell_boundary_probe(generation);
	if (!vayu_ipa_data_transmit(VAYU_CELL_NET_MUX,packet,n)) {
		lck_mtx_lock(&cell_net_lock); cell_dns.published = cell_ping.sent; lck_mtx_unlock(&cell_net_lock);
		CELL_PROBE_LOG("vayu-cell-probe: UDP/DNS enqueue refused seq=%u\n",sequence); return false;
	}
	vayu_ipa_data_ping_diag(false);
	lck_mtx_lock(&cell_net_lock);
	cell_ping.sent_at[sequence-1] = cell_net_now_ms(); cell_ping.sent = sequence;
	lck_mtx_unlock(&cell_net_lock);
	CELL_PROBE_LOG("vayu-cell-probe: UDP/DNS enqueue seq=%u bytes=%u\n",sequence,(unsigned)n);
	return true;
}

static bool
cell_net_dns_input(const uint8_t *packet, size_t length)
{
	uint32_t local,dns,generation,sent;
	lck_mtx_lock(&cell_net_lock);
	generation = cell_dns.generation; local = cell_dns.local; dns = cell_dns.dns; sent = cell_dns.published;
	bool current = cell_ping.enabled && !cell_dns.finished && cell_net.request.up && generation == cell_net.request_generation && generation == cell_net.applied_generation;
	lck_mtx_unlock(&cell_net_lock);
	if (!current) return false;
	struct vayu_probe_dns_reply r = vayu_probe_dns_reply(packet,length,local,dns,sent);
	if (!r.kind) return false;
	bool fresh = false, recognized = false; unsigned replies,errors;
	lck_mtx_lock(&cell_net_lock);
	if (generation == cell_net.request_generation && generation == cell_dns.generation && cell_net.request.up && !cell_dns.finished) {
		recognized = true;
		uint32_t bit = 1u << (r.seq-1);
		if (r.kind == 1 && !(cell_dns.reply_mask & bit)) { cell_dns.reply_mask |= bit; cell_dns.replies++; cell_ping.replies++; fresh = true; }
		if (r.kind == 2 && !(cell_dns.error_mask & bit)) { cell_dns.error_mask |= bit; cell_dns.errors++; fresh = true; }
	}
	replies = cell_dns.replies; errors = cell_dns.errors;
	lck_mtx_unlock(&cell_net_lock);
	if (!recognized) return false;
	if (!fresh) return true;
	if (r.kind == 1) CELL_PROBE_LOG("vayu-cell-probe: UDP/DNS response rcode=%u truncated=%u answers=%u replies=%u\n",r.rcode,r.truncated,r.answers,replies);
	else CELL_PROBE_LOG("vayu-cell-probe: ICMP error type=%u code=%u errors=%u\n",r.type,r.code,errors);
	return true;
}

/* ---- helpers ------------------------------------------------------------------------------------- */

static bool
cell_net_mask_valid(uint32_t mask)
{
	uint32_t host;

	if (mask == 0) {
		return false;
	}
	host = ~mask;
	return (host & (host + 1)) == 0;        /* the host part is 2^k - 1 */
}

/*
 * A complete IPv4 datagram: version 4, a header that fits, a total length that is at least the
 * header and no larger than what was handed over. `length` comes back as the datagram's own total
 * length; the module trims trailing bytes (padding that survived a QMAP layer) rather than passing
 * them to IP.
 */
static bool
cell_net_ipv4_valid(const uint8_t *packet, size_t available, size_t *length)
{
	size_t header_length, total_length;

	if (packet == NULL || available < CELL_NET_IPV4_MIN || (packet[0] >> 4) != 4) {
		return false;
	}
	header_length = (size_t)(packet[0] & 0x0f) * 4;
	if (header_length < CELL_NET_IPV4_MIN || header_length > available) {
		return false;
	}
	total_length = ((size_t)packet[2] << 8) | packet[3];
	if (total_length < header_length || total_length > available) {
		return false;
	}
	if (length != NULL) {
		*length = total_length;
	}
	return true;
}

/*
 * A complete IPv6 datagram: version 6, the fixed 40-byte header, and a payload length that covers
 * the rest of what was handed over (RFC 8200 3: the header does not count itself). A payload
 * length of 0 is refused: on this link it is a jumbogram (whose real length is in a hop-by-hop
 * option) or an empty datagram, and neither can be handed to PF_INET6 on the strength of the
 * bytes alone. `length` comes back as the datagram's own size, so padding the modem left behind
 * is dropped rather than passed up.
 */
static bool
cell_net_ipv6_valid(const uint8_t *packet, size_t available, size_t *length)
{
	size_t payload_length, total_length;

	if (packet == NULL || available < CELL_NET_IPV6_MIN || (packet[0] >> 4) != 6) {
		return false;
	}
	payload_length = ((size_t)packet[4] << 8) | packet[5];
	if (payload_length == 0 || payload_length > available - CELL_NET_IPV6_MIN) {
		return false;
	}
	total_length = CELL_NET_IPV6_MIN + payload_length;
	if (length != NULL) {
		*length = total_length;
	}
	return true;
}

static bool
cell_net_open_socket(socket_t *so)
{
	errno_t error;

	if (*so != NULL) {
		return true;
	}
	error = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, so);
	if (error != 0) {
		*so = NULL;
		say("vayu-cell-net: no PF_INET socket: %d\n", error);
		return false;
	}
	return true;
}

/*
 * The usbnet pattern's last step: SIOCGIFFLAGS/SIOCSIFFLAGS with IFF_UP. This is what lets the
 * rest of the stack see an administratively up interface; IFF_RUNNING is not part of it and is
 * added separately, only when the address and peer were really installed.
 */
static int
cell_net_set_up(socket_t so)
{
	struct ifreq ifr;
	int error;

	bzero(&ifr, sizeof(ifr));
	strlcpy(ifr.ifr_name, cell_net.name, sizeof(ifr.ifr_name));
	error = sock_ioctl(so, SIOCGIFFLAGS, &ifr);
	if (error == 0) {
		ifr.ifr_flags |= IFF_UP;
		error = sock_ioctl(so, SIOCSIFFLAGS, &ifr);
	}
	return error;
}

/* ---- the address, route and flags (only ever called from cell_net_thread) ------------------------ */

/*
 * struct in_aliasreq as bsd/netinet/in.c casts the SIOCAIFADDR argument: three sockaddr_in after
 * the name, the second one being the point-to-point destination (ifra_broadaddr in if.h).
 */
struct cell_net_aliasreq {
	char ifra_name[IFNAMSIZ];
	struct sockaddr_in ifra_addr;
	struct sockaddr_in ifra_broadaddr;
	struct sockaddr_in ifra_mask;
};

static int
cell_net_address_set(socket_t so, const struct cell_net_request *request)
{
	struct cell_net_aliasreq ifra;
	struct sockaddr_in *sin;
	bool numbered = request->gateway == 0;
	int error;

	bzero(&ifra, sizeof(ifra));
	strlcpy(ifra.ifra_name, cell_net.name, sizeof(ifra.ifra_name));
	sin = &ifra.ifra_addr;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(request->address);
	sin = &ifra.ifra_broadaddr;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(request->gateway);
	sin = &ifra.ifra_mask;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(request->mask);

	/*
	 * in_control() refuses a point-to-point SIOCAIFADDR with a zero destination (EDESTADDRREQ,
	 * bsd/netinet/in.c). With no gateway there is no peer to name, but the requirement is to
	 * keep a valid address: make this one call as a numbered link address, then put the
	 * interface back to point-to-point. The state stays "not fully configured", no peer route
	 * is made and no default route is added; the log says why.
	 */
	if (numbered) {
		ifnet_set_flags(cell_net.ifp, 0, IFF_POINTOPOINT);
	}
	error = sock_ioctl(so, SIOCAIFADDR, &ifra);
	if (numbered) {
		ifnet_set_flags(cell_net.ifp, IFF_POINTOPOINT, IFF_POINTOPOINT);
	}
	return error;
}

static bool
cell_net_route_add(uint32_t gateway)
{
	struct sockaddr_in dst = { .sin_len = sizeof(dst), .sin_family = AF_INET };
	struct sockaddr_in mask = { .sin_len = sizeof(mask), .sin_family = AF_INET };
	struct sockaddr_in peer = { .sin_len = sizeof(peer), .sin_family = AF_INET };
	char gateway_text[16];
	int error;

	ip4_masked(gateway_text, sizeof(gateway_text), gateway);
	peer.sin_addr.s_addr = htonl(gateway);
	error = rtrequest(RTM_ADD, (struct sockaddr *)&dst, (struct sockaddr *)&peer,
	    (struct sockaddr *)&mask, RTF_UP | RTF_GATEWAY | RTF_STATIC, NULL);
	if (error != 0) {
		say("vayu-cell-net: default route via %s was not added: %d\n", gateway_text, error);
		return false;
	}
	say("vayu-cell-net: default route via %s added (vayu_cell_net_default=1)\n", gateway_text);
	return true;
}

static void
cell_net_route_delete(uint32_t gateway)
{
	struct sockaddr_in dst = { .sin_len = sizeof(dst), .sin_family = AF_INET };
	struct sockaddr_in mask = { .sin_len = sizeof(mask), .sin_family = AF_INET };
	struct sockaddr_in peer = { .sin_len = sizeof(peer), .sin_family = AF_INET };
	char gateway_text[16];
	int error;

	ip4_masked(gateway_text, sizeof(gateway_text), gateway);
	peer.sin_addr.s_addr = htonl(gateway);
	bool evict_other = false;
	{
		struct rtentry *rt = rtalloc1_scoped((struct sockaddr *)&dst, 0, 0, IFSCOPE_NONE);
		if (rt != NULL) {
			bool rt_pdp = (rt->rt_ifp == cell_net.ifp);
			bool rt_en0 = (rt->rt_ifp == ifunit("en0"));
			bool rt_en2 = (rt->rt_ifp == ifunit("en2"));
			rtfree(rt);
			if (!vayu_f41_cell_should_evict_default(cell_failover_f41 != 0, rt_pdp,
			    rt_en0, rt_en2, vayu_net_linked(), vayu_en2_isolate())) {
				say("vayu-cell-net: default route belongs to another active interface, keeping it\n");
				return;
			}
			if (!rt_pdp) {
				evict_other = true;
			}
		}
	}
	if (evict_other) {
		error = rtrequest(RTM_DELETE, (struct sockaddr *)&dst, NULL, (struct sockaddr *)&mask, 0, NULL);
		say("vayu-cell-net: vayu_cell_failover=1: evicted stale non-pdp default route (%d)\n", error);
		return;
	}
	error = rtrequest(RTM_DELETE, (struct sockaddr *)&dst, (struct sockaddr *)&peer,
	    (struct sockaddr *)&mask, RTF_UP | RTF_GATEWAY | RTF_STATIC, NULL);
	if (error != 0) {
		say("vayu-cell-net: default route via %s delete: %d (already gone)\n", gateway_text, error);
	} else {
		say("vayu-cell-net: default route via %s removed\n", gateway_text);
	}
}

/*
 * Remove only what this module installed: the default route it added, the address it set, and
 * the interface flags. Not the ifnet: en1 stays attached for the next session. Idempotent; the
 * address is named exactly, so en0 and en2 cannot be touched.
 */
static void
cell_net_teardown(struct cell_net_applied *applied, socket_t *so)
{
	bool had_address = applied->address_set;
	bool had_route = applied->route_set;

	if ((had_address || had_route) && cell_net_open_socket(so)) {
		if (had_route) {
			cell_net_route_delete(applied->gateway);
		}
		if (had_address) {
			struct ifreq ifr;
			struct sockaddr_in *sin;
			char address[16];
			int error;

			bzero(&ifr, sizeof(ifr));
			strlcpy(ifr.ifr_name, cell_net.name, sizeof(ifr.ifr_name));
			sin = (struct sockaddr_in *)&ifr.ifr_addr;
			sin->sin_len = sizeof(*sin);
			sin->sin_family = AF_INET;
			sin->sin_addr.s_addr = htonl(applied->address);
			error = sock_ioctl(*so, SIOCDIFADDR, &ifr);
			ip4_masked(address, sizeof(address), applied->address);
			if (error != 0 && error != EADDRNOTAVAIL) {
				say("vayu-cell-net: address %s remove: %d\n", address, error);
			} else {
				say("vayu-cell-net: address %s removed\n", address);
			}
		}
	} else if (had_address || had_route) {
		say("vayu-cell-net: no socket to remove the address or route; flags dropped\n");
	}

	bzero(applied, sizeof(*applied));
	if (cell_net.ifp != NULL) {
		ifnet_set_flags(cell_net.ifp, 0, IFF_UP | IFF_RUNNING);
	}
}

static void
cell_net_apply(const struct cell_net_request *request, struct cell_net_applied *applied,
    socket_t *so)
{
	char address[16], mask[16], gateway_text[16], dns1_text[16], dns2_text[16];
	uint32_t mtu;
	int error;

	if (!request->up) {
		cell_net_teardown(applied, so);
		say("vayu-cell-net: session down, %s stays attached\n", cell_net.name);
		return;
	}

	ip4_masked(address, sizeof(address), request->address);
	ip4_string(mask, sizeof(mask), request->mask);
	ip4_masked(gateway_text, sizeof(gateway_text), request->gateway);
	ip4_masked(dns1_text, sizeof(dns1_text), request->dns1);
	ip4_masked(dns2_text, sizeof(dns2_text), request->dns2);

	mtu = request->mtu != 0 ? request->mtu : VAYU_CELL_NET_MTU_DEFAULT;
	if (request->address == 0 || !cell_net_mask_valid(request->mask) ||
	    mtu < VAYU_CELL_NET_MTU_MIN || mtu > VAYU_CELL_NET_MTU_MAX) {
		say("vayu-cell-net: session refused: address %s mask %s mtu %u\n", address, mask, mtu);
		cell_net_teardown(applied, so);
		return;
	}

	if (!cell_net_open_socket(so)) {
		cell_net_teardown(applied, so);
		return;
	}

	/* A new session replaces the previous one; remove its route and address first. */
	cell_net_teardown(applied, so);

	error = ifnet_set_mtu(cell_net.ifp, mtu);
	if (error != 0) {
		say("vayu-cell-net: MTU %u refused: %d\n", mtu, error);
		return;
	}

	{
		struct ifreq ifr;

		bzero(&ifr, sizeof(ifr));
		strlcpy(ifr.ifr_name, cell_net.name, sizeof(ifr.ifr_name));
		error = sock_ioctl(*so, SIOCPROTOATTACH, &ifr);
		if (error != 0 && error != EEXIST) {
			say("vayu-cell-net: SIOCPROTOATTACH: %d\n", error);
			return;
		}
	}
	if (cell_net.ipv6) {
		error = in6_domifattach(cell_net.ifp);
		if (error != 0 && error != EEXIST) {
			say("vayu-cell-net: %s: PF_INET6 attach: %d\n", cell_net.name, error);
		}
	}

	error = cell_net_address_set(*so, request);
	if (error != 0) {
		say("vayu-cell-net: address %s/%s peer %s: %d\n", address, mask, gateway_text, error);
		cell_net_teardown(applied, so);  /* in_ifinit() may have raised IFF_UP before failing */
		return;
	}

	applied->address_set = true;
	applied->address = request->address;
	applied->mask = request->mask;
	applied->gateway = request->gateway;
	applied->dns1 = request->dns1;
	applied->dns2 = request->dns2;
	applied->mtu = mtu;
	applied->fully_configured = request->gateway != 0;

	if (cell_net.default_route && applied->fully_configured) {
		applied->route_set = cell_net_route_add(request->gateway);
	}

	error = cell_net_set_up(*so);
	if (error != 0) {
		say("vayu-cell-net: SIOCGIFFLAGS/SIOCSIFFLAGS up: %d\n", error);
	}
	error = ifnet_set_flags(cell_net.ifp, IFF_UP | (applied->fully_configured ? IFF_RUNNING : 0),
	    IFF_UP | IFF_RUNNING);
	if (error != 0) {
		say("vayu-cell-net: flags: %d\n", error);
	}

	say("vayu-cell-net: %s address %s mask %s peer %s mtu %u, DNS %s %s (recorded only), "
	    "link %s\n", cell_net.name, address, mask, gateway_text, mtu, dns1_text, dns2_text,
	    applied->fully_configured ? "configured" : "address only (gateway 0)");
	if (hakios_ipv4_only != 0 && !cell_net.ipv6) {
		say("vayu-cell-net: vayu_ipv4_only=1: %s carries IPv4 only; no inet6 is attached to %s or "
		    "pdp_ip0\n", cell_net.name, cell_net.name);
	} else if (cell_net.ipv6) {
		say("vayu-cell-net: vayu_cell_ipv6=1: %s carries IPv4 and IPv6%s\n", cell_net.name,
		    hakios_ipv4_only != 0 ? " (overrides vayu_ipv4_only=1 for cellular; en0 stays IPv4-only)" : "");
	}
	cell_net_stage(applied->fully_configured ? "OK" : "ERROR",
	    "%s %s/%s peer %s mtu %u, flags %s%s", cell_net.name, address, mask, gateway_text, mtu,
	    applied->fully_configured ? "UP|RUNNING" : "address only",
	    applied->route_set ? ", default route added" : "");
	if (!applied->fully_configured) {
		say("vayu-cell-net: gateway 0: address kept, no default route, not fully configured\n");
	}
}

/* ---- the kernel ICMP echo test ------------------------------------------------------------------- */

static bool
cell_net_ping_send(void)
{
	struct cell_net_applied applied;
	uint8_t packet[1400];
	size_t packet_length = cell_ping_size ? cell_ping_size : CELL_PING_SIZE;
	uint32_t sequence, address, generation = 0;
	bool current = true;
	uint16_t checksum;

	lck_mtx_lock(&cell_net_lock);
	applied = cell_net.applied;
	if (cell_boundary_diag == 1 || cell_probe_udp_dns == 1 || cell_ping_size != 0 || cell_ping_from_idle == 1) {
		generation = cell_net.applied_generation;
		current = cell_net.request.up && generation == cell_net.request_generation;
	}
	lck_mtx_unlock(&cell_net_lock);
	if (!current) return false;
	if (!applied.fully_configured || applied.address == 0) {
		return false;
	}
	if (cell_ping_size && applied.mtu && packet_length > applied.mtu) {
		CELL_PROBE_LOG("vayu-cell-probe: ICMP size exceeds session MTU; no packet sent\n"); return false;
	}
	if (cell_probe_udp_dns == 1) return cell_net_dns_send(&applied,generation);
	if (cell_boundary_diag == 1) vayu_cell_boundary_probe(generation);
	sequence = cell_ping.sent + 1;
	bzero(packet, packet_length);
	packet[0] = 0x45;                               /* IPv4, 5 words */
	packet[2] = (uint8_t)(packet_length >> 8);
	packet[3] = (uint8_t)packet_length;
	packet[4] = (uint8_t)(cell_ping.id >> 8);        /* IP id, arbitrary */
	packet[5] = (uint8_t)cell_ping.id;
	packet[8] = 64;                                 /* TTL */
	packet[9] = 1;                                  /* ICMP */
	address = applied.address;
	packet[12] = (uint8_t)(address >> 24);
	packet[13] = (uint8_t)(address >> 16);
	packet[14] = (uint8_t)(address >> 8);
	packet[15] = (uint8_t)address;
	packet[16] = (uint8_t)(CELL_PING_TARGET >> 24);
	packet[17] = (uint8_t)(CELL_PING_TARGET >> 16);
	packet[18] = (uint8_t)(CELL_PING_TARGET >> 8);
	packet[19] = (uint8_t)CELL_PING_TARGET;
	checksum = cell_net_checksum(packet, 20);
	packet[10] = (uint8_t)(checksum >> 8);
	packet[11] = (uint8_t)checksum;
	packet[20] = 8;                                 /* echo request */
	packet[21] = 0;
	packet[24] = (uint8_t)(cell_ping.id >> 8);
	packet[25] = (uint8_t)cell_ping.id;
	packet[26] = (uint8_t)(sequence >> 8);
	packet[27] = (uint8_t)sequence;
	memcpy(packet + 28, "vayu-lte", 8);
	for (size_t i=36;i<packet_length;i++) packet[i]=(uint8_t)(i-28);
	checksum = cell_net_checksum(packet + 20, packet_length - 20);
	packet[22] = (uint8_t)(checksum >> 8);
	packet[23] = (uint8_t)checksum;
	if (cell_ping_from_idle == 1) {
		cell_idle.error = vayu_cell_data_idle_tx(cell_idle.seq, packet, packet_length, &cell_idle.tx);
		if (cell_idle.error) return false;
	} else if (!vayu_ipa_data_transmit(VAYU_CELL_NET_MUX, packet, packet_length)) {
		say("vayu-cell-ping: echo request seq %u was refused by the IPA/QMAP TX path "
		    "(no GSI channel or no QMAP slot)\n", sequence);
		return false;
	}
	vayu_ipa_data_ping_diag(false);
	cell_ping.sent_at[sequence - 1] = cell_net_now_ms();
	cell_ping.sent = sequence;
	if (cell_boundary_diag == 1 || cell_ping_size != 0) CELL_PROBE_LOG("vayu-cell-probe: ICMP enqueue seq=%u bytes=%u\n",sequence,(unsigned)packet_length);
	else say("vayu-cell-ping: echo request 8.8.8.8 seq %u sent via IPA mux %u (%u bytes)\n",
	    sequence, VAYU_CELL_NET_MUX, (unsigned)packet_length);
	return true;
}

/* Called on the raw IPv4 packet before PF_INET sees it. Only an echo reply with our id counts. */
static void
cell_net_ping_input(const uint8_t *packet, size_t length)
{
	if (cell_probe_udp_dns == 1) { cell_net_dns_input(packet,length); return; }
	size_t header_length;
	const uint8_t *icmp;
	uint32_t source;
	uint16_t id, sequence;
	uint64_t now, rtt = 0;
	char source_text[20];

	if (!cell_ping.enabled || cell_ping.done || packet == NULL || length < 28 ||
	    (packet[0] >> 4) != 4 || packet[9] != 1) {
		return;
	}
	header_length = (size_t)(packet[0] & 0x0f) * 4;
	if (header_length < 20 || length < header_length + 8) {
		return;
	}
	icmp = packet + header_length;
	if (icmp[0] != 0 || icmp[1] != 0) {              /* echo reply only */
		return;
	}
	id = (uint16_t)((icmp[4] << 8) | icmp[5]);
	sequence = (uint16_t)((icmp[6] << 8) | icmp[7]);
	if (id != (uint16_t)cell_ping.id || sequence == 0 || sequence > cell_ping.sent) {
		return;
	}
	now = cell_net_now_ms();
	if (cell_ping.sent_at[sequence - 1] != 0 && now >= cell_ping.sent_at[sequence - 1]) {
		rtt = now - cell_ping.sent_at[sequence - 1];
	}
	cell_ping.replies++;
	source = ((uint32_t)packet[12] << 24) | ((uint32_t)packet[13] << 16) |
	    ((uint32_t)packet[14] << 8) | packet[15];
	ip4_masked(source_text, sizeof(source_text), source);
	if (cell_boundary_diag == 1 || cell_ping_size != 0) CELL_PROBE_LOG("vayu-cell-probe: ICMP echo reply seq=%u bytes=%u rtt_ms=%llu\n",sequence,(unsigned)length,(unsigned long long)rtt);
	else say("vayu-cell-ping: echo reply from %s seq %u (%u bytes), %llu ms\n", source_text,
	    sequence, (unsigned)length, (unsigned long long)rtt);
}

static void
cell_net_idle_probe(void)
{
	unsigned clean = 0, woke = 0, fast = 0, spurious = 0;
	CELL_PROBE_LOG("cell-idle: [cell177] cycles=3 dorm_wait_ms=30000 active_wait_ms=5000\n");
	for (unsigned cycle = 1; cycle <= 3; cycle++) {
		unsigned retry = 0;
		bool reached = false;
		uint64_t dorm_ms;
		struct vayu_cell_idle_sample before, after;
		bool sent = false;
		for (; retry <= 2; retry++) {
			if (!vayu_cell_data_idle_wait(cell_idle.seq, &cell_idle.seq, &dorm_ms)) break;
			reached = true;
			vayu_ipa_data_idle_sample(&before, false);
			bool baseline = vayu_cell_data_probe_stats(false);
			delay_for_interval(200, NSEC_PER_MSEC);
			cell_idle.error = 0;
			sent = cell_net_ping_send();
			if (sent) {
				CELL_PROBE_LOG("cell-idle: cycle=%u dorm_reached=1 dorm_ms=%llu t_tx=%llu stats_before=%u spurious_before=%u\n",
				    cycle, (unsigned long long)dorm_ms, (unsigned long long)cell_idle.tx.t, baseline, retry);
				break;
			}
			if (cell_idle.error != -EAGAIN) {
				CELL_PROBE_LOG("cell-idle: cycle=%u tx_refused=1 error=%d\n", cycle, cell_idle.error);
				break;
			}
			spurious++;
			CELL_PROBE_LOG("cell-idle: cycle=%u spurious_active=1 attempt=%u\n", cycle, retry + 1);
		}
		if (!sent) {
			CELL_PROBE_LOG("cell-idle: cycle=%u no_tx=1 dorm_reached=%u retries=%u\n",
			    cycle, reached, retry);
			continue;
		}

		uint64_t now = cell_net_now_ms();
		uint64_t deadline = cell_idle.tx.t + 5000;
		if (now < deadline) delay_for_interval((uint32_t)(deadline - now), NSEC_PER_MSEC);
		uint64_t active_ms;
		bool current = vayu_cell_data_idle_finish(&active_ms);
		vayu_ipa_data_idle_sample(&after, true);
		bool stats = vayu_cell_data_probe_stats(true);
		struct vayu_cell_probe_delta d;
		vayu_cell_data_probe_delta(&d);
		const struct vayu_cell_idle_sample *tx = &cell_idle.tx;
		bool ambiguous = active_ms && active_ms <= tx->t;
		bool active_seen = active_ms > tx->t && active_ms <= deadline;
		uint64_t active_delay = active_seen ? active_ms - tx->t : 0;
		bool clean_tx = current && stats && !ambiguous && after.errors == tx->errors && before.tx == tx->tx &&
		    after.tx == tx->tx + 1 && d.tx_valid && d.tx == 1 && d.drop_valid && !d.drop;
		if (clean_tx) {
			clean++;
			if (active_seen) {
				woke++;
				if (active_delay <= 1000) fast++;
			}
		}
		CELL_PROBE_LOG("cell-idle: cycle=%u current=%u clean_tx=%u active_seen=%u active_ambiguous=%u dt_active_ms=%llu bnd_tx_d=%llu wds_tx_v=%u wds_tx_d=%llu wds_rx_v=%u wds_rx_d=%llu drop_v=%u drop_d=%llu\n",
		    cycle, current, clean_tx, active_seen, ambiguous, (unsigned long long)active_delay,
		    (unsigned long long)(after.tx - tx->tx), d.tx_valid, (unsigned long long)d.tx,
		    d.rx_valid, (unsigned long long)d.rx, d.drop_valid, (unsigned long long)d.drop);
		CELL_PROBE_LOG("cell-idle: cycle=%u ep11_compl=%llu ep11_records=%llu ep11_ip=%llu first_ms=%llu errors=%llu\n",
		    cycle, (unsigned long long)(after.completions - tx->completions), (unsigned long long)(after.records - tx->records),
		    (unsigned long long)(after.ip - tx->ip), (unsigned long long)(after.first >= tx->t ? after.first - tx->t : 0),
		    (unsigned long long)(after.errors - tx->errors));
	}
	CELL_PROBE_LOG("cell-idle: summary clean_cycles=%u woke_any=%u woke_le_1000ms=%u spurious_total=%u\n",
	    clean, woke, fast, spurious);
}

static void
cell_net_l3_probe(void)
{
	struct cell_net_applied applied;
	uint32_t generation;
	lck_mtx_lock(&cell_net_lock);
	applied = cell_net.applied;
	generation = cell_net.applied_generation;
	bool current = cell_net.request.up && generation == cell_net.request_generation && applied.fully_configured;
	lck_mtx_unlock(&cell_net_lock);
	const uint32_t targets[] = { CELL_PING_TARGET, applied.gateway, 0x01010101u };
	unsigned sent = 0;
	CELL_PROBE_LOG("vayu-boundary: [cell177] probe_l3=1 interval_ms=1000 kinds=ttl1,gateway,tcp443 gw_valid=%u\n", applied.gateway != 0);
	for (unsigned i = 0; current && i < VAYU_L3_LEGACY_COUNT; i++) {
		struct vayu_l3_ref ref = { .src = applied.address, .dst = targets[i], .generation = generation };
		if (i == VAYU_L3_TCP) read_random(&ref.isn, sizeof(ref.isn));
		uint8_t packet[40];
		size_t length = vayu_l3_build(packet, sizeof(packet), i, &ref);
		if (length) {
			vayu_cell_boundary_probe(generation);
			if (vayu_ipa_data_l3_transmit(packet, length, i, &ref)) sent |= 1u << i;
			else CELL_PROBE_LOG("vayu-boundary: [cell177] TX refused kind=%u\n", i);
		}
		if (i + 1 < VAYU_L3_COUNT) delay_for_interval(CELL_PING_INTERVAL_MS, NSEC_PER_MSEC);
	}
	delay_for_interval(5000, NSEC_PER_MSEC);
	unsigned hits = vayu_ipa_data_l3_finish(generation);
	bool stats = vayu_cell_data_probe_stats(true);
	struct vayu_cell_probe_delta d;
	vayu_cell_data_probe_delta(&d);
	CELL_PROBE_LOG("vayu-boundary: probe_l3_summary current=%u tx_mask=%#x hit_mask=%#x wds_tx_v=%u wds_tx_d=%llu wds_rx_v=%u wds_rx_d=%llu\n",
	    hits != ~0u, sent, hits == ~0u ? 0 : hits, stats && d.tx_valid, (unsigned long long)d.tx,
	    stats && d.rx_valid, (unsigned long long)d.rx);
}

/*
 * vayu_cell_probe_dl3=1: one probe per carrier shape, sent through the same QMAP/IPA transmit path
 * and matched by the same references as vayu_cell_probe_l3: an ICMP echo, a TCP SYN for 443 and a
 * raw UDP DNS query for 8.8.8.8:53. Nothing is retransmitted and no host is asked to open a flow
 * beyond that one SYN, so a link that answers nothing still costs three frames.
 */
static void
cell_net_l3_probe_dl3(void)
{
	static const uint32_t targets[VAYU_L3_COUNT] = {
		[VAYU_L3_TTL1] = 0, [VAYU_L3_GATEWAY] = CELL_PING_TARGET,
		[VAYU_L3_TCP] = CELL_PING_TARGET, [VAYU_L3_DNS] = CELL_PING_TARGET,
	};
	static const unsigned kinds[VAYU_L3_COUNT] = {
		[VAYU_L3_GATEWAY] = 1, [VAYU_L3_TCP] = 1, [VAYU_L3_DNS] = 1,
	};
	struct cell_net_applied applied;
	struct vayu_cell_probe_delta d;
	uint32_t generation;
	unsigned sent = 0, hits;
	bool current, stats;
	uint8_t packet[VAYU_DNS_PROBE_SIZE];

	lck_mtx_lock(&cell_net_lock);
	applied = cell_net.applied;
	generation = cell_net.applied_generation;
	current = cell_net.request.up && generation == cell_net.request_generation &&
	    applied.fully_configured;
	lck_mtx_unlock(&cell_net_lock);
	CELL_PROBE_LOG("vayu-boundary: [cell177] probe_dl3=1 interval_ms=%u kinds=icmp,tcp443,udp-dns "
	    "boundary=%u\n", CELL_PING_INTERVAL_MS, current);
	for (unsigned i = 0; current && i < VAYU_L3_COUNT; i++) {
		struct vayu_l3_ref ref = { .src = applied.address, .dst = targets[i], .generation = generation };
		size_t length;

		if (!kinds[i]) continue;
		if (i == VAYU_L3_TCP) read_random(&ref.isn, sizeof(ref.isn));
		length = vayu_l3_build(packet, sizeof(packet), (enum vayu_l3_kind)i, &ref);
		if (!length) {
			CELL_PROBE_LOG("vayu-boundary: [cell177] dl3 kind=%u not built\n", i);
			continue;
		}
		vayu_cell_boundary_probe(generation);
		if (vayu_ipa_data_l3_transmit(packet, length, i, &ref)) sent |= 1u << i;
		else CELL_PROBE_LOG("vayu-boundary: [cell177] dl3 TX refused kind=%u\n", i);
		delay_for_interval(CELL_PING_INTERVAL_MS, NSEC_PER_MSEC);
	}
	delay_for_interval(5000, NSEC_PER_MSEC);
	hits = vayu_ipa_data_l3_finish(generation);
	stats = vayu_cell_data_probe_stats(true);
	vayu_cell_data_probe_delta(&d);
	CELL_PROBE_LOG("vayu-boundary: probe_dl3_summary tx_mask=%#x hit_mask=%#x tcp=%u dns=%u icmp=%u "
	    "wds_tx_v=%u wds_tx_d=%llu wds_rx_v=%u wds_rx_d=%llu\n", sent, hits == ~0u ? 0 : hits,
	    (hits != ~0u && (hits & (1u << VAYU_L3_TCP))) ? 1u : 0u,
	    (hits != ~0u && (hits & (1u << VAYU_L3_DNS))) ? 1u : 0u,
	    (hits != ~0u && (hits & (1u << VAYU_L3_GATEWAY))) ? 1u : 0u,
	    stats && d.tx_valid, (unsigned long long)d.tx, stats && d.rx_valid, (unsigned long long)d.rx);
}

/*
 * vayu_cell_probe_dl4=1: the three frames of vayu_cell_probe_dl3 with every step said out loud.
 * The dl3 run on the phone stopped after its first frame and left a log that simply ended at the
 * line of that frame, so two very different causes looked the same: a step that was refused inside
 * the IPA path (where nothing is printed) and a probe thread that never came back from the wait or
 * from the next step. Here the frame is said before and after it is built, before and after it is
 * handed over, with the reason the IPA path gives when it refuses it, and with the length of the
 * wait that was really spent. Nothing is retransmitted and no host sees more than the three frames
 * the dl3 probe sends. Needs vayu_cell_boundary_diag=1, like the probes it stands next to.
 */
static void
cell_net_l3_probe_dl4(void)
{
	static const uint32_t targets[VAYU_L3_COUNT] = {
		[VAYU_L3_GATEWAY] = CELL_PING_TARGET, [VAYU_L3_TCP] = CELL_PING_TARGET,
		[VAYU_L3_DNS] = CELL_PING_TARGET,
	};
	struct cell_net_applied applied;
	struct vayu_cell_probe_delta d;
	uint32_t generation, sent = 0, refused = 0, built = 0, accepted = 0;
	unsigned hits;
	bool current, stats;
	uint8_t packet[VAYU_DNS_PROBE_SIZE];

	lck_mtx_lock(&cell_net_lock);
	applied = cell_net.applied;
	generation = cell_net.applied_generation;
	current = cell_net.request.up && generation == cell_net.request_generation &&
	    applied.fully_configured;
	cell_dl4 = (struct vayu_cell_probe_dl4_state){
	    .armed = cell_probe_dl4 == 1, .interval_ms = CELL_PING_INTERVAL_MS,
	    .since_ms = cell_net_now_ms() };
	lck_mtx_unlock(&cell_net_lock);
	CELL_PROBE_LOG("vayu-boundary: [cell177] probe_dl4=1 interval_ms=%u kinds=icmp,tcp443,udp-dns "
	    "boundary=%u\n", CELL_PING_INTERVAL_MS, current);
	for (unsigned i = 0; current && i < VAYU_L3_COUNT; i++) {
		struct vayu_l3_ref ref = { .src = applied.address, .dst = targets[i],
		    .generation = generation };
		uint64_t at, spent;
		size_t length;

		if (i == VAYU_L3_TTL1) continue;
		if (i == VAYU_L3_TCP) read_random(&ref.isn, sizeof(ref.isn));
		cell_net_dl4_step(i, VAYU_DL4_BUILD);
		length = vayu_l3_build(packet, sizeof(packet), (enum vayu_l3_kind)i, &ref);
		if (!length) {
			refused |= 1u << i;
			CELL_PROBE_LOG("vayu-boundary: [cell177] dl4 kind=%u not built cap=%u "
			    "addr=%u\n", i, (unsigned)sizeof(packet), applied.address != 0);
			continue;
		}
		built |= 1u << i;
		CELL_PROBE_LOG("vayu-boundary: [cell177] dl4 kind=%u built len=%u ttl=%u l4=%u\n", i,
		    (unsigned)length, packet[8], packet[9]);
		vayu_cell_boundary_probe(generation);
		cell_net_dl4_step(i, VAYU_DL4_TRANSMIT);
		at = cell_net_now_ms();
		if (vayu_ipa_data_l3_transmit(packet, length, i, &ref)) {
			sent |= 1u << i;
			accepted++;
			CELL_PROBE_LOG("vayu-boundary: [cell177] dl4 kind=%u accepted after %llu ms\n", i,
			    (unsigned long long)(cell_net_now_ms() - at));
		} else {
			refused |= 1u << i;
			CELL_PROBE_LOG("vayu-boundary: [cell177] dl4 kind=%u refused reason=%s\n", i,
			    vayu_ipa_data_l3_refuse_name(vayu_ipa_data_l3_refuse()));
		}
		cell_net_dl4_step(i, VAYU_DL4_WAIT);
		at = cell_net_now_ms();
		delay_for_interval(CELL_PING_INTERVAL_MS, NSEC_PER_MSEC);
		spent = cell_net_now_ms() - at;
		if (spent > CELL_PING_INTERVAL_MS + CELL_PING_INTERVAL_MS / 2) {
			CELL_PROBE_LOG("vayu-boundary: [cell177] dl4 kind=%u wait overrun asked=%u "
			    "spent=%llu ms\n", i, CELL_PING_INTERVAL_MS, (unsigned long long)spent);
		}
		lck_mtx_lock(&cell_net_lock);
		cell_dl4.sent_mask = sent; cell_dl4.refused_mask = refused;
		cell_dl4.built = built; cell_dl4.accepted = accepted;
		lck_mtx_unlock(&cell_net_lock);
	}
	cell_net_dl4_step(VAYU_L3_COUNT, VAYU_DL4_FINISH);
	delay_for_interval(5000, NSEC_PER_MSEC);
	hits = vayu_ipa_data_l3_finish(generation);
	stats = vayu_cell_data_probe_stats(true);
	vayu_cell_data_probe_delta(&d);
	CELL_PROBE_LOG("vayu-boundary: probe_dl4_summary tx_mask=%#x refused_mask=%#x built=%#x "
	    "tcp=%u dns=%u icmp=%u wds_tx_v=%u wds_tx_d=%llu wds_rx_v=%u wds_rx_d=%llu\n", sent,
	    refused, built, (hits != ~0u && (hits & (1u << VAYU_L3_TCP))) ? 1u : 0u,
	    (hits != ~0u && (hits & (1u << VAYU_L3_DNS))) ? 1u : 0u,
	    (hits != ~0u && (hits & (1u << VAYU_L3_GATEWAY))) ? 1u : 0u, stats && d.tx_valid,
	    (unsigned long long)d.tx, stats && d.rx_valid, (unsigned long long)d.rx);
	lck_mtx_lock(&cell_net_lock);
	cell_dl4.armed = false;
	cell_dl4.since_ms = cell_net_now_ms();
	lck_mtx_unlock(&cell_net_lock);
}

static void
cell_net_ping_thread(void *argument __unused, wait_result_t wait __unused)
{
	uint64_t last_send = 0;
	bool stats_started = false, stats_finished = false;
	bool observe_started = false, observe_finished = false;

	while (!cell_ping.done) {
		bool configured;

		if (!cell_ping.enabled) {
			break;
		}
		lck_mtx_lock(&cell_net_lock);
		configured = cell_net.applied.fully_configured && cell_net.ifp != NULL &&
		    (ifnet_flags(cell_net.ifp) & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING);
		lck_mtx_unlock(&cell_net_lock);
		if (!configured) {
			delay_for_interval(500, NSEC_PER_MSEC);
			continue;
		}
		if (!observe_started) {
			observe_started = true;
			if (vayu_cell_data_observe_probes(false)) continue;
		}
		if (cell_ping_from_idle == 1) {
			cell_net_idle_probe();
			cell_ping.done = true;
			break;
		}
		if (cell_boundary_diag == 1 && !stats_started) {
			stats_started = true;
			(void)vayu_cell_data_probe_stats(false);
			continue; /* Recheck the current session after the owner read. */
		}
		if (cell_probe_dl4 == 1) {
			cell_net_l3_probe_dl4();
			cell_ping.done = true;
			stats_finished = true;
			break;
		}
		if (cell_probe_dl3 == 1) {
			cell_net_l3_probe_dl3();
			cell_ping.done = true;
			stats_finished = true;
			break;
		}
		if (cell_probe_l3 == 1) {
			cell_net_l3_probe();
			cell_ping.done = true;
			stats_finished = true;
			break;
		}
		if (cell_ping.sent < CELL_PING_COUNT) {
			if (last_send != 0 && cell_net_now_ms() - last_send < CELL_PING_INTERVAL_MS) {
				delay_for_interval(100, NSEC_PER_MSEC);
				continue;
			}
			if (!cell_net_ping_send()) {
				cell_ping.done = true;
				break;
			}
			last_send = cell_net_now_ms();
			continue;
		}
		if (cell_net_now_ms() - last_send < CELL_PING_WAIT_MS) {
			delay_for_interval(200, NSEC_PER_MSEC);
			continue;
		}
		vayu_ipa_data_ping_diag(true);
		(void)vayu_cell_data_observe_probes(true); observe_finished = true;
		if (cell_boundary_diag == 1) { (void)vayu_cell_data_probe_stats(true); stats_finished = true; }
		if (cell_probe_udp_dns == 1) {
			lck_mtx_lock(&cell_net_lock);
			unsigned replies = cell_dns.replies, errors = cell_dns.errors; cell_dns.finished = true;
			lck_mtx_unlock(&cell_net_lock);
			CELL_PROBE_LOG("vayu-cell-probe: RESULT UDP/DNS sent=%u replies=%u icmp_errors=%u\n",cell_ping.sent,replies,errors);
		} else if (cell_ping_size != 0) CELL_PROBE_LOG("vayu-cell-probe: RESULT ICMP size=%u sent=%u replies=%u\n",cell_ping_size,cell_ping.sent,cell_ping.replies);
		else if (cell_boundary_diag == 1) CELL_PROBE_LOG("vayu-cell-probe: RESULT ICMP sent=%u replies=%u\n",cell_ping.sent,cell_ping.replies);
		else say("vayu-cell-ping: RESULT: %u/%u replies from 8.8.8.8 in %u ms; IPA TX packets %llu, "
		    "RX packets %llu\n", cell_ping.replies, cell_ping.sent, CELL_PING_WAIT_MS,
		    (unsigned long long)cell_net.tx_packets, (unsigned long long)cell_net.rx_packets);
		cell_ping.done = true;
	}
	if (observe_started && !observe_finished) (void)vayu_cell_data_observe_probes(true);
	if (cell_boundary_diag == 1 && stats_started && !stats_finished) (void)vayu_cell_data_probe_stats(true);
	if (cell_probe_udp_dns == 1) { lck_mtx_lock(&cell_net_lock); cell_dns.finished = true; lck_mtx_unlock(&cell_net_lock); }
	thread_terminate(current_thread());
}

/* ---- the configuration thread -------------------------------------------------------------------- */

static void
cell_net_thread(void *argument __unused, wait_result_t wait __unused)
{
	struct cell_net_request request;
	socket_t so = NULL;

	lck_mtx_lock(&cell_net_lock);
	for (;;) {
		struct cell_net_applied applied;

		bool do_reassert;
		while (!cell_net.pending && !cell_net.route_reassert) {
			msleep(&cell_net.pending, &cell_net_lock, PZERO, "vayu-cell-net", NULL);
		}
		do_reassert = cell_net.route_reassert && !cell_net.pending;
		cell_net.route_reassert = false;
		request = cell_net.request;
		cell_net.pending = false;
		applied = cell_net.applied;
		lck_mtx_unlock(&cell_net_lock);

		if (do_reassert) {
			/* f38/f41-04: evict stale en0/en2 default route when Wi-Fi is down before installing pdp_ip0 */
			if (cell_net.default_route && applied.fully_configured && applied.gateway != 0 &&
			    (!applied.route_set || cell_lte_fix != 0 || cell_failover_f41 != 0)) {
				if ((cell_lte_fix != 0 && applied.route_set) || cell_failover_f41 != 0) {
					cell_net_route_delete(applied.gateway);
				}
				applied.route_set = cell_net_route_add(applied.gateway);
			}
		} else {
			cell_net_apply(&request, &applied, &so);
		}

		lck_mtx_lock(&cell_net_lock);
		cell_net.applied = applied;
		if (!do_reassert) {
			cell_net.applied_generation = request.generation;
		}
	}
}

/* ---- the ifnet ------------------------------------------------------------------------------------ */

static errno_t
cell_net_output(ifnet_t ifp, mbuf_t packet)
{
	size_t length = mbuf_pkthdr_len(packet);
	size_t total = 0;
	const uint8_t *data = NULL;
	mbuf_t flat = NULL;
	bool sent = false, ip6 = false;

	if (length < CELL_NET_IPV4_MIN || length > ifnet_mtu(ifp) ||
	    (ifnet_flags(ifp) & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) {
		goto done;
	}

	if (mbuf_next(packet) == NULL && mbuf_len(packet) >= length) {
		data = mbuf_data(packet);
	} else {
		unsigned int chunks = 1;

		if (mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &flat) != 0) {
			goto done;
		}
		if (mbuf_copydata(packet, 0, length, mbuf_data(flat)) != 0) {
			goto done;
		}
		data = mbuf_data(flat);
	}
	if (!cell_net_ipv4_valid(data, length, &total)) {
		if (!cell_net.ipv6 || !cell_net_ipv6_valid(data, length, &total)) {
			goto done;
		}
		ip6 = true;
	}
	if (total != length) {
		goto done;
	}

	bpf_tap_out(ifp, DLT_RAW, packet, NULL, 0);
	sent = vayu_ipa_data_transmit(VAYU_CELL_NET_MUX, data, length);

done:
	if (flat != NULL) {
		mbuf_freem(flat);
	}
	if (sent) {
		if (ip6) {
			cell_net.tx6_packets++;
			cell_net.tx6_bytes += length;
		} else {
			cell_net.tx_packets++;
			cell_net.tx_bytes += length;
		}
		(void)ifnet_stat_increment_out(ifp, 1, (uint32_t)length, 0);
	} else {
		cell_net.tx_dropped++;
		(void)ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	mbuf_freem(packet);
	return 0;
}

static errno_t
cell_net_demux(ifnet_t ifp __unused, mbuf_t packet, char *frame_header __unused,
    protocol_family_t *protocol)
{
	const uint8_t *data;
	unsigned version;

	while (packet != NULL && mbuf_len(packet) < 1) {
		packet = mbuf_next(packet);
	}
	if (packet == NULL) {
		return ENOENT;
	}
	data = mbuf_data(packet);
	if (data == NULL) {
		return ENOENT;
	}
	version = data[0] >> 4;
	if (version == 4) {
		*protocol = PF_INET;
		return 0;
	}
	if (version == 6 && cell_net.ipv6) {
		*protocol = PF_INET6;
		return 0;
	}
	return ENOENT;
}

/* The families this file plumbs: IPv4 always, IPv6 only when vayu_cell_ipv6=1 asked for it. */
static bool
cell_net_family(protocol_family_t family)
{
	return family == PF_INET || (family == PF_INET6 && cell_net.ipv6);
}

static errno_t
cell_net_add_proto(ifnet_t ifp __unused, protocol_family_t protocol,
    const struct ifnet_demux_desc *demux_array __unused, u_int32_t demux_count __unused)
{
	return cell_net_family(protocol) ? 0 : ENOPROTOOPT;
}

static errno_t
cell_net_del_proto(ifnet_t ifp __unused, protocol_family_t protocol)
{
	return cell_net_family(protocol) ? 0 : ENOPROTOOPT;
}

static errno_t
cell_net_proto_input(ifnet_t ifp, protocol_family_t protocol, mbuf_t packet,
    char *frame_header __unused)
{
	if (proto_input(protocol, packet) != 0) {
		(void)ifnet_stat_increment_in(ifp, 0, 0, 1);
		mbuf_freem(packet);
	}
	return 0;
}

static errno_t
cell_net_attach_proto(ifnet_t ifp, protocol_family_t protocol)
{
	struct ifnet_attach_proto_param register_param;
	errno_t error;

	if (!cell_net_family(protocol)) {
		return ENOPROTOOPT;
	}
	bzero(&register_param, sizeof(register_param));
	register_param.input = cell_net_proto_input;
	error = ifnet_attach_protocol(ifp, protocol, &register_param);
	if (error != 0 && error != EEXIST) {
		say("vayu-cell-net: %s attach: %d\n", protocol == PF_INET6 ? "PF_INET6" : "PF_INET", error);
	}
	return error;
}

static errno_t
cell_net_ioctl(ifnet_t ifp, u_long command, void *data)
{
	struct ifreq *request = data;
	uint16_t flags;
	bool configured;

	switch (command) {
	case SIOCSIFADDR:
		/* bsd/netinet/in.c calls this with a struct ifaddr while it installs the address. */
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		if (cell_net.cc) {
			/* CommCenter's own address: the link runs once the IPA carries packets. */
			ifnet_set_flags(ifp, vayu_ipa_data_ready() ? IFF_RUNNING : 0, IFF_RUNNING);
		}
		break;
	case SIOCSIFFLAGS:
		lck_mtx_lock(&cell_net_lock);
		configured = cell_net.cc ? vayu_ipa_data_ready() : cell_net.applied.fully_configured;
		lck_mtx_unlock(&cell_net_lock);
		flags = ifnet_flags(ifp);
		ifnet_set_flags(ifp, ((flags & IFF_UP) && configured) ? IFF_RUNNING : 0, IFF_RUNNING);
		break;
	case SIOCSIFMTU:
		if (request == NULL || request->ifr_mtu < VAYU_CELL_NET_MTU_MIN ||
		    request->ifr_mtu > VAYU_CELL_NET_MTU_MAX) {
			return EINVAL;
		}
		return ifnet_set_mtu(ifp, (uint32_t)request->ifr_mtu);
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		break;                          /* no link layer and no multicast on this mux */
	default:
		return EOPNOTSUPP;
	}
	return 0;
}

static bool
cell_net_attach(void)
{
	struct ifnet_init_eparams init;
	const char *uniqueid = cell_net.pdp ? CELL_NET_UNIQUEID_PDP : CELL_NET_UNIQUEID_EN;
	errno_t error;

	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
	init.uniqueid = uniqueid;
	init.uniqueid_len = (u_int32_t)strlen(uniqueid);
	init.name = cell_net.pdp ? CELL_NET_PREFIX_PDP : CELL_NET_PREFIX_EN;
	init.unit = cell_net.pdp ? CELL_NET_UNIT_PDP : CELL_NET_UNIT_EN;
	init.family = IFNET_FAMILY_CELLULAR;
	init.type = IFT_CELLULAR;
	init.output = cell_net_output;
	init.demux = cell_net_demux;
	init.add_proto = cell_net_add_proto;
	init.del_proto = cell_net_del_proto;
	init.ioctl = cell_net_ioctl;

	error = ifnet_allocate_extended(&init, &cell_net.ifp);
	if (error != 0) {
		say("vayu-cell-net: %s cannot be made: %d (already taken?)\n", cell_net.name, error);
		cell_net.ifp = NULL;
		return false;
	}
	ifnet_set_capabilities_enabled(cell_net.ifp, 0, (u_int32_t)-1);
	ifnet_set_offload(cell_net.ifp, 0);
	ifnet_set_mtu(cell_net.ifp, VAYU_CELL_NET_MTU_DEFAULT);
	ifnet_set_hdrlen(cell_net.ifp, 0);
	ifnet_set_flags(cell_net.ifp, IFF_POINTOPOINT, IFF_POINTOPOINT);
	if (cell_net.pdp && !cell_net.ipv6) {
		/*
		 * The owner's gate: no IPv6 at all. IFEF_IPV6_DISABLED makes nd6/ip6_output refuse
		 * the interface; IFEF_NOAUTOIPV6LL keeps in6_ifattach from making a fe80:: address
		 * when the link goes up. add_proto() already refuses PF_INET6, so this is the second,
		 * explicit layer. IFEF_IPV6_DISABLED is checked by nd6.c and ip6_input.c.
		 * vayu_cell_ipv6=1 is the exception: it asks for the opposite and clears both below.
		 */
		error = ifnet_set_eflags(cell_net.ifp, IFEF_IPV6_DISABLED | IFEF_NOAUTOIPV6LL,
		    IFEF_IPV6_DISABLED | IFEF_NOAUTOIPV6LL);
		if (error != 0) {
			say("vayu-wds: %s: cannot disable IPv6: %d; PF_INET6 is still not plumbed\n",
			    cell_net.name, error);
		} else {
			say("vayu-wds: %s: IPv6 disabled by construction (no inet6, no RA/ND, no DHCPv6)\n",
			    cell_net.name);
		}
	}
	if (cell_net.ipv6) {
		/*
		 * vayu_cell_ipv6=1 lifts both layers: the interface accepts PF_INET6 and in6_ifattach
		 * may make the link-local address, which is what makes an RS leave and an RA come
		 * back. in6_ifattach_prelim() requires IFF_MULTICAST on the ifnet before plumbing
		 * PF_INET6 (cell_net_ioctl already handles SIOCADDMULTI/SIOCDELMULTI).
		 */
		(void)ifnet_set_flags(cell_net.ifp, IFF_MULTICAST, IFF_MULTICAST);
		error = ifnet_set_eflags(cell_net.ifp, 0, IFEF_IPV6_DISABLED | IFEF_NOAUTOIPV6LL);
		if (error != 0) {
			say("vayu-cell-net: %s: the IPv6 flags are not cleared: %d; PF_INET6 stays off\n",
			    cell_net.name, error);
			cell_net.ipv6 = false;
			vayu_cell_ipv6_override = 0;
		}
	}

	error = ifnet_attach(cell_net.ifp, NULL);
	if (error != 0) {
		say("vayu-cell-net: %s cannot be attached: %d\n", cell_net.name, error);
		ifnet_release(cell_net.ifp);
		cell_net.ifp = NULL;
		return false;
	}
	bpfattach(cell_net.ifp, DLT_RAW, 0);
	say("vayu-cell-net: %s attached, IFT_CELLULAR, raw %s, link down\n", cell_net.name,
	    cell_net.ipv6 ? "IPv4 and IPv6" : "IPv4");
	return true;
}

/* ---- what the rest of the kernel calls --------------------------------------------------------- */

void
vayu_cell_net_init(void)
{
	uint32_t enabled = 0, wds = 0;
	uint32_t default_route = 0;
	bool want_wds;
	thread_t thread;
	errno_t error;

	/* vayu_wds=1 is the WDS/ifnet switch: pdp_ip0, IPv4 only. vayu_cell_net=1 stays the
	 * bring-up switch with en1. Both are default off and one boot makes one interface. */
	want_wds = PE_parse_boot_argn("vayu_wds", &wds, sizeof(wds)) && wds == 1;
	if (wds != 0 && !want_wds) {
		say("vayu-wds: vayu_wds=%u is refused: only 1 creates pdp_ip0\n", wds);
		return;
	}
	if (!want_wds) {
		if (!PE_parse_boot_argn("vayu_cell_net", &enabled, sizeof(enabled)) || enabled == 0) {
			return;
		}
		if (enabled != 1) {
			say("vayu-cell-net: vayu_cell_net=%u is refused: only 1 creates en1 (use vayu_wds=1 for pdp_ip0)\n",
			    enabled);
			return;
		}
	} else if (PE_parse_boot_argn("vayu_cell_net", &enabled, sizeof(enabled)) && enabled != 0) {
		say("vayu-wds: vayu_cell_net=%u is ignored: this boot makes pdp_ip0, not en1\n", enabled);
	}

	lck_mtx_lock(&cell_net_lock);
	if (cell_net.started) {
		lck_mtx_unlock(&cell_net_lock);
		return;
	}
	cell_net.started = true;
	cell_net.pdp = want_wds;
	strlcpy(cell_net.name, want_wds ? VAYU_CELL_NET_NAME_WDS : VAYU_CELL_NET_NAME_LEGACY,
	    sizeof(cell_net.name));
	{
		/*
		 * vayu_cell_ipv6=1: PF_INET6 on the cellular interface this boot made (pdp_ip0 or en1).
		 * Explicit vayu_cell_ipv6=1 takes precedence over vayu_ipv4_only=1 for the cellular
		 * interface only; en0 keeps vayu_ipv4_only=1 intact, and vayu_cell_ipv6=0 keeps the
		 * IPv4-only baseline unchanged.
		 */
		uint32_t ipv6 = 0;

		cell_net.ipv6 = PE_parse_boot_argn("vayu_cell_ipv6", &ipv6, sizeof(ipv6)) && ipv6 == 1;
		if (ipv6 != 0 && !cell_net.ipv6) {
			say("vayu-cell-net: vayu_cell_ipv6=%u is refused: only 1 plumbs PF_INET6\n", ipv6);
		}
		if (cell_net.ipv6) {
			vayu_cell_ipv6_override = 1;
			if (hakios_ipv4_only != 0) {
				say("vayu-cell-net: vayu_cell_ipv6=1 overrides vayu_ipv4_only=1 for %s "
				    "(en0 stays IPv4-only)\n", cell_net.name);
			}
		}
	}
	lck_mtx_unlock(&cell_net_lock);

	if (want_wds) {
		/* configd owns the default route and DNS through the service net_test publishes (the
		 * same shape as for en0). The kernel adds no route by default; vayu_wds_default=1 is
		 * the explicit fallback for a run without configd. */
		uint32_t wds_default = 0;

		PE_parse_boot_argn("vayu_wds_default", &wds_default, sizeof(wds_default));
		cell_net.default_route = wds_default == 1;
		wds_default = 0;
		PE_parse_boot_argn("vayu_wds_cc", &wds_default, sizeof(wds_default));
		cell_net.cc = wds_default == 1;
	} else {
		PE_parse_boot_argn("vayu_cell_net_default", &default_route, sizeof(default_route));
		cell_net.default_route = default_route == 1;
	}

	{
		uint32_t ping = 0;

		{
			uint32_t f38 = 0;
			if (PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) cell_lte_fix = 1;
			PE_parse_boot_argn("vayu_cell_failover", &cell_failover_f41, sizeof(cell_failover_f41));
			if (cell_failover_f41 != 0) cell_lte_fix = 1;
			PE_parse_boot_argn("vayu_lte_fix", &cell_lte_fix, sizeof(cell_lte_fix));
			if (cell_lte_fix != 0) {
				say("vayu-cell-net: vayu_lte_fix=1: RX MRU >= 1500 B + unconditional default-route reassert\n");
			}
		}
		PE_parse_boot_argn("vayu_cell_ping", &ping, sizeof(ping));
		PE_parse_boot_argn("vayu_cell_boundary_diag", &cell_boundary_diag, sizeof(cell_boundary_diag));
		PE_parse_boot_argn("vayu_cell_probe_udp_dns", &cell_probe_udp_dns, sizeof(cell_probe_udp_dns));
		if (cell_boundary_diag > 1) cell_boundary_diag = 0;
		if (cell_probe_udp_dns > 1) cell_probe_udp_dns = 0;
		uint32_t wanted_size=0;
		PE_parse_boot_argn("vayu_cell_ping_size", &wanted_size, sizeof(wanted_size));
		cell_ping_size=vayu_probe_ping_size(wanted_size);
		if (wanted_size && !cell_ping_size) CELL_PROBE_LOG("vayu-cell-probe: ICMP invalid size=%u; fallback=36\n",wanted_size);
		if (cell_ping_size) CELL_PROBE_LOG("vayu-cell-probe: ICMP cfg size=%u icmp_len=%u qmap_pad=%u\n",cell_ping_size,cell_ping_size-20,(4-(cell_ping_size&3))&3);
		PE_parse_boot_argn("vayu_cell_ping_from_idle", &cell_ping_from_idle, sizeof(cell_ping_from_idle));
		PE_parse_boot_argn("vayu_cell_probe_l3", &cell_probe_l3, sizeof(cell_probe_l3));
		PE_parse_boot_argn("vayu_cell_probe_dl3", &cell_probe_dl3, sizeof(cell_probe_dl3));
		PE_parse_boot_argn("vayu_cell_probe_dl4", &cell_probe_dl4, sizeof(cell_probe_dl4));
		if (cell_ping_from_idle > 1) cell_ping_from_idle = 0;
		if (cell_probe_l3 > 1) cell_probe_l3 = 0;
		if (cell_probe_dl3 > 1) cell_probe_dl3 = 0;
		if (cell_probe_dl4 > 1) cell_probe_dl4 = 0;
		cell_ping.enabled = ping == 1;
		if ((cell_ping_from_idle || cell_probe_l3 || cell_probe_dl3 || cell_probe_dl4) &&
		    (cell_boundary_diag != 1 || cell_probe_udp_dns || cell_ping_size || (cell_ping_from_idle && cell_probe_l3))) {
			say("vayu-cell-probe: [cell177] invalid probe combination or missing boundary diagnostics\n");
			cell_ping.enabled = false;
		}
		if (cell_probe_dl3 == 1 && cell_probe_l3 == 1) {
			say("vayu-cell-probe: vayu_cell_probe_dl3=1 and vayu_cell_probe_l3=1 ask for two probes in "
			    "one run; none is sent\n");
			cell_probe_dl3 = 0;
			cell_ping.enabled = false;
		}
		if ((cell_probe_dl4 == 1 && cell_probe_dl3 == 1) || (cell_probe_dl4 == 1 && cell_probe_l3 == 1)) {
			say("vayu-cell-probe: vayu_cell_probe_dl4=1 asks for one probe of its own; with "
			    "vayu_cell_probe_dl3=1 or vayu_cell_probe_l3=1 none is sent\n");
			cell_probe_dl4 = 0;
			cell_ping.enabled = false;
		}
		cell_ping.id = 0x5601;
	}

	error = proto_register_plumber(PF_INET, IFNET_FAMILY_CELLULAR, cell_net_attach_proto, NULL);
	if (error != 0 && error != EEXIST) {
		say("vayu-cell-net: proto_register_plumber: %d\n", error);
		return;
	}
	if (cell_net.ipv6) {
		/* The plumber is what makes proto_plumb(PF_INET6) reach cell_net_attach_proto(). */
		error = proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, cell_net_attach_proto, NULL);
		if (error != 0 && error != EEXIST) {
			say("vayu-cell-net: proto_register_plumber(PF_INET6): %d; IPv6 stays off\n", error);
			cell_net.ipv6 = false;
			vayu_cell_ipv6_override = 0;
		}
	}

	if (!cell_net_attach()) {
		vayu_cell_ipv6_override = 0;
		return;
	}
	if (kernel_thread_start(cell_net_thread, NULL, &thread) != KERN_SUCCESS) {
		say("vayu-cell-net: no configuration thread; %s stays down\n", cell_net.name);
		return;
	}
	thread_deallocate(thread);

	lck_mtx_lock(&cell_net_lock);
	cell_net.thread_started = true;
	lck_mtx_unlock(&cell_net_lock);
	if (cell_ping.enabled) {
		thread_t ping_thread;

		if (kernel_thread_start(cell_net_ping_thread, NULL, &ping_thread) == KERN_SUCCESS) {
			thread_deallocate(ping_thread);
			if (cell_boundary_diag == 1 || cell_probe_udp_dns == 1) CELL_PROBE_LOG("vayu-cell-probe: [cell172] mode=%s after current WDS configuration, max_requests=4\n",cell_probe_udp_dns==1?"UDP/DNS":"ICMP");
			else say("vayu-cell-ping: vayu_cell_ping=1: 8.8.8.8 after %s has an address, up to "
			    "%u requests\n", cell_net.name, CELL_PING_COUNT);
		} else {
			cell_ping.enabled = false;
			say("vayu-cell-ping: no thread; the ping test is off\n");
		}
	}
	if (cell_net.cc) {
		say("vayu-cell-net: ready: %s for CommCenter (vayu_wds_cc=1): it sets the address, configd the "
		    "route and DNS; this file only carries packets once the IPA path is ready\n", cell_net.name);
	} else {
		say("vayu-cell-net: ready: %s, %s=1 default_route=%u; no CommCenter, no configd, no DNS publication\n",
		    cell_net.name, want_wds ? "vayu_wds" : "vayu_cell_net", cell_net.default_route ? 1 : 0);
	}
	if (cell_net.ipv6) {
		say("vayu-cell-net: vayu_cell_ipv6=1: PF_INET6 on %s -- raw IPv6 in QMAP mux %u, address by "
		    "ND/RA or from the owner, rx6/tx6 counted; no DHCPv6\n", cell_net.name,
		    VAYU_CELL_NET_MUX);
	}
}

const char *
vayu_cell_net_name(void)
{
	/* Written once, before the thread starts; an empty name can only mean "not initialized". */
	return cell_net.name[0] != 0 ? cell_net.name : VAYU_CELL_NET_NAME_LEGACY;
}

bool
vayu_cell_net_ready(void)
{
	bool ready;

	lck_mtx_lock(&cell_net_lock);
	ready = cell_net.ifp != NULL && cell_net.thread_started;
	lck_mtx_unlock(&cell_net_lock);
	return ready;
}

void
vayu_cell_net_session(bool up, uint32_t address, uint32_t mask, uint32_t gateway,
    uint32_t dns1, uint32_t dns2, uint32_t mtu)
{
	lck_mtx_lock(&cell_net_lock);
	/* Copied even before vayu_cell_net_init() has started the thread: the thread will take
	 * the latest request when it appears. Without the opt-in nothing ever reads it. */
	cell_net.request.up = up;
	cell_net.request.address = address;
	cell_net.request.mask = mask;
	cell_net.request.gateway = gateway;
	cell_net.request.dns1 = dns1;
	cell_net.request.dns2 = dns2;
	cell_net.request.mtu = mtu;
	cell_net.request.generation = ++cell_net.request_generation;
	uint32_t generation = cell_net.request.generation;
	cell_net.pending = true;
	wakeup(&cell_net.pending);
	lck_mtx_unlock(&cell_net_lock);
	if (cell_boundary_diag == 1) vayu_cell_boundary_session(up,address,dns1,generation);
}

void
vayu_cell_net_input(uint8_t mux, const uint8_t *packet, size_t length)
{
	struct ifnet_stat_increment_param stats = { .packets_in = 1 };
	size_t total = 0;
	unsigned int chunks = 1;
	bool ip6 = false;
	mbuf_t mbuf;
	ifnet_t ifp;

	if (mux != VAYU_CELL_NET_MUX) {
		cell_net.rx_dropped++;
		return;
	}
	if (!cell_net_ipv4_valid(packet, length, &total)) {
		if (!cell_net.ipv6 || !cell_net_ipv6_valid(packet, length, &total)) {
			cell_net.rx_dropped++;
			return;
		}
		ip6 = true;
	}
	/* The two probes below speak IPv4 only; an IPv6 datagram is theirs to ignore. */
	if (!ip6) {
		if (cell_probe_udp_dns == 1) {
			if (cell_net_dns_input(packet,total)) return;
		} else cell_net_ping_input(packet, total);
	}
	ifp = cell_net.ifp;
	if (ifp == NULL ||
	    (ifnet_flags(ifp) & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) {
		cell_net.rx_dropped++;
		return;
	}
	{
		size_t rx_limit = ifnet_mtu(ifp);
		if (cell_lte_fix != 0 && rx_limit < 1500u) {
			rx_limit = 1500u;
		}
		if (total > rx_limit) {
			cell_net.rx_dropped++;
			return;
		}
	}
	if (mbuf_allocpacket(MBUF_DONTWAIT, total, &chunks, &mbuf) != 0) {
		cell_net.rx_dropped++;
		return;
	}
	if (mbuf_copyback(mbuf, 0, total, packet, MBUF_DONTWAIT) != 0) {
		mbuf_freem(mbuf);
		cell_net.rx_dropped++;
		return;
	}
	mbuf_pkthdr_setrcvif(mbuf, ifp);
	bpf_tap_in(ifp, DLT_RAW, mbuf, NULL, 0);
	stats.bytes_in = (u_int32_t)total;
	if (ifnet_input(ifp, mbuf, &stats) == 0) {
		if (ip6) {
			cell_net.rx6_packets++;
			cell_net.rx6_bytes += total;
		} else {
			cell_net.rx_packets++;
			cell_net.rx_bytes += total;
		}
	} else {
		cell_net.rx_dropped++;
	}
}

void
vayu_cell_net_reassert_default(void)
{
	lck_mtx_lock(&cell_net_lock);
	if (cell_net.thread_started && cell_net.default_route && cell_net.request.up &&
	    cell_net.applied.fully_configured && (!cell_net.applied.route_set || cell_lte_fix != 0 || cell_failover_f41 != 0) &&
	    cell_net.applied.gateway != 0) {
		cell_net.route_reassert = true;
		wakeup(&cell_net.pending);
	}
	lck_mtx_unlock(&cell_net_lock);
}

void
vayu_cell_net_get_status(struct vayu_cell_net_status *status)
{
	struct cell_net_applied applied;
	ifnet_t ifp;
	bool thread_started;

	if (status == NULL) {
		return;
	}
	bzero(status, sizeof(*status));
	lck_mtx_lock(&cell_net_lock);
	applied = cell_net.applied;
	ifp = cell_net.ifp;
	thread_started = cell_net.thread_started;
	status->generation = cell_net.applied_generation;
	status->rx_packets = cell_net.rx_packets;
	status->rx_bytes = cell_net.rx_bytes;
	status->rx_dropped = cell_net.rx_dropped;
	status->tx_packets = cell_net.tx_packets;
	status->tx_bytes = cell_net.tx_bytes;
	status->tx_dropped = cell_net.tx_dropped;
	status->rx6_packets = cell_net.rx6_packets;
	status->rx6_bytes = cell_net.rx6_bytes;
	status->tx6_packets = cell_net.tx6_packets;
	status->tx6_bytes = cell_net.tx6_bytes;
	if (cell_net.ipv6) {
		status->flags |= VAYU_CELL_NET_FLAG_IPV6;
	}
	lck_mtx_unlock(&cell_net_lock);

	if (ifp != NULL) {
		uint16_t flags = ifnet_flags(ifp);

		status->flags |= VAYU_CELL_NET_FLAG_ATTACHED;
		if ((flags & IFF_UP) != 0) {
			status->flags |= VAYU_CELL_NET_FLAG_UP;
		}
		if ((flags & IFF_RUNNING) != 0) {
			status->flags |= VAYU_CELL_NET_FLAG_RUNNING;
		}
	}
	if (thread_started) {
		status->flags |= VAYU_CELL_NET_FLAG_THREAD;
	}
	if (applied.address_set) {
		status->flags |= VAYU_CELL_NET_FLAG_ADDRESS;
		status->address = applied.address;
		status->mask = applied.mask;
		status->gateway = applied.gateway;
		status->dns1 = applied.dns1;
		status->dns2 = applied.dns2;
		status->mtu = applied.mtu;
	}
	if (applied.route_set) {
		status->flags |= VAYU_CELL_NET_FLAG_DEFAULT_ROUTE;
	}
	if (applied.fully_configured) {
		status->flags |= VAYU_CELL_NET_FLAG_FULLY_CONFIGURED;
	}
}
