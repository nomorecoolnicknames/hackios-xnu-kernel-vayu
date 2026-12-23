/*
 * vayu_airdrop_probe.c -- Native cross-OS Darwin CLI for live AirDrop / AWDL /
 * Bonjour P2P verification on HakiOS (iOS 16.5 arm64, iOS 27 arm64e pac=0, macOS 13 arm64).
 *
 * Uses ONLY standard Apple system libraries/frameworks:
 *   - libSystem.B.dylib (<dns_sd.h>, <ifaddrs.h>, <sys/sysctl.h>, <net/if.h>)
 *   - CoreFoundation.framework (safe DiscoverableMode preference read/opt-in write)
 *
 * Privacy guarantee:
 *   - NEVER reads or dumps Apple IDs, emails, hashes, Wi-Fi passwords/PMKs, or raw MACs.
 *   - Strictly read-only by default; ONLY writes DiscoverableMode="Everyone" when
 *     explicitly invoked with `--set-everyone`.
 *
 * Build targets (via build_f47_04_probe.sh):
 *   - i16   : arm64  (iPhoneOS16.5.sdk)
 *   - i27   : arm64e (-fno-ptrauth-returns -fno-ptrauth-calls -fno-ptrauth-intrinsics, pac=0)
 *   - mac13 : arm64  (MacOSX13.3.sdk)
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#if defined(__APPLE__) && !defined(VAYU_PROBE_HOST_TEST)
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <dns_sd.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

/* ---- Pure portable helpers (shared with host unit tests) ---- */

struct vayu_probe_opts {
	int  timeout_sec;
	bool include_companion;
	bool include_airplay;
	bool set_everyone;
	bool no_browse;
	bool show_help;
	char iface_filter[32];
};

static inline void
vayu_probe_opts_init(struct vayu_probe_opts *o)
{
	memset(o, 0, sizeof(*o));
	o->timeout_sec = 10;
}

/*
 * Parse CLI arguments. Returns 0 on success, -1 on invalid argument.
 */
static inline int
vayu_probe_parse_args(int argc, char **argv, struct vayu_probe_opts *o)
{
	vayu_probe_opts_init(o);
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			o->show_help = true;
			return 0;
		} else if (strcmp(a, "--timeout") == 0 || strcmp(a, "-t") == 0) {
			if (i + 1 >= argc) {
				return -1;
			}
			char *end = NULL;
			long v = strtol(argv[++i], &end, 10);
			if (end == NULL || *end != '\0' || v < 1 || v > 300) {
				return -1;
			}
			o->timeout_sec = (int)v;
		} else if (strncmp(a, "--timeout=", 10) == 0) {
			char *end = NULL;
			long v = strtol(a + 10, &end, 10);
			if (end == NULL || *end != '\0' || v < 1 || v > 300) {
				return -1;
			}
			o->timeout_sec = (int)v;
		} else if (strcmp(a, "--companion") == 0) {
			o->include_companion = true;
		} else if (strcmp(a, "--airplay") == 0) {
			o->include_airplay = true;
		} else if (strcmp(a, "--all") == 0) {
			o->include_companion = true;
			o->include_airplay = true;
		} else if (strcmp(a, "--set-everyone") == 0) {
			o->set_everyone = true;
		} else if (strcmp(a, "--no-browse") == 0) {
			o->no_browse = true;
		} else if (strcmp(a, "--iface") == 0) {
			if (i + 1 >= argc) {
				return -1;
			}
			const char *ifn = argv[++i];
			size_t n = strlen(ifn);
			if (n == 0U || n >= sizeof(o->iface_filter)) {
				return -1;
			}
			memcpy(o->iface_filter, ifn, n + 1U);
		} else {
			return -1;
		}
	}
	return 0;
}

/*
 * Privacy allowlist for com.apple.sharingd DiscoverableMode.
 * Only known safe Apple mode tokens are echoed verbatim; anything unexpected is
 * redacted so no private preference value can ever leak to console logs.
 */
static inline const char *
vayu_probe_sanitize_discoverable_mode(const char *raw)
{
	if (raw == NULL || raw[0] == '\0') {
		return "<unset>";
	}
	if (strcmp(raw, "Everyone") == 0) {
		return "Everyone";
	}
	if (strcmp(raw, "Contacts Only") == 0) {
		return "Contacts Only";
	}
	if (strcmp(raw, "Off") == 0) {
		return "Off";
	}
	return "<other-redacted>";
}

/*
 * Darwin embeds the KAME link-local scope ID in bytes [2..3] of fe80::/10
 * sin6_addr. Clear those two bytes before inet_ntop() so addresses format cleanly
 * as fe80::... rather than fe80:5::....
 */
static inline void
vayu_probe_clear_kame_scope(uint8_t addr16[16])
{
	if (addr16 == NULL) {
		return;
	}
	if (addr16[0] == 0xfe && (addr16[1] & 0xc0) == 0x80) {
		addr16[2] = 0U;
		addr16[3] = 0U;
	} else if (addr16[0] == 0xff && ((addr16[1] & 0x0f) == 0x01 || (addr16[1] & 0x0f) == 0x02)) {
		addr16[2] = 0U;
		addr16[3] = 0U;
	}
}

/* Format printable ASCII service label safely (strip control chars / newlines). */
static inline void
vayu_probe_sanitize_label(const char *src, char *dst, size_t cap)
{
	if (dst == NULL || cap == 0U) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t out = 0U;
	for (size_t i = 0U; src[i] != '\0' && out + 1U < cap; i++) {
		unsigned char c = (unsigned char)src[i];
		if (c >= 0x20U && c <= 0x7eU) {
			dst[out++] = (char)c;
		} else {
			dst[out++] = '?';
		}
	}
	dst[out] = '\0';
}

/* Format interface flag bits into human-readable string. */
static inline void
vayu_probe_format_ifflags(unsigned int flags, unsigned int bit_up, unsigned int bit_running,
    unsigned int bit_bcast, unsigned int bit_mcast, unsigned int bit_p2p,
    char *dst, size_t cap)
{
	if (dst == NULL || cap == 0U) {
		return;
	}
	dst[0] = '\0';
	const struct {
		unsigned int mask;
		const char  *name;
	} bits[] = {
		{ bit_up,      "UP" },
		{ bit_running, "RUNNING" },
		{ bit_bcast,   "BROADCAST" },
		{ bit_mcast,   "MULTICAST" },
		{ bit_p2p,     "POINTOPOINT" },
	};
	size_t pos = 0U;
	for (size_t i = 0U; i < sizeof(bits) / sizeof(bits[0]); i++) {
		if (bits[i].mask != 0U && (flags & bits[i].mask) != 0U) {
			int w = snprintf(dst + pos, cap - pos, "%s%s", pos > 0U ? "," : "", bits[i].name);
			if (w <= 0 || (size_t)w >= cap - pos) {
				break;
			}
			pos += (size_t)w;
		}
	}
	if (pos == 0U) {
		(void)snprintf(dst, cap, "NONE");
	}
}

#if defined(__APPLE__) && !defined(VAYU_PROBE_HOST_TEST)

static volatile sig_atomic_t g_stop = 0;

static void
on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void
print_usage(const char *prog)
{
	printf("Usage: %s [options]\n"
	       "  --timeout N, -t N  DNS-SD browse duration in seconds (1..300, default 10)\n"
	       "  --companion        Also browse _companion-link._tcp.\n"
	       "  --airplay          Also browse _airplay._tcp.\n"
	       "  --all              Browse _airdrop._tcp., _companion-link._tcp., and _airplay._tcp.\n"
	       "  --iface NAME       Restrict DNS-SD browse to interface (e.g. awdl0 or en0)\n"
	       "  --no-browse        Only print sysctls, interfaces, and DiscoverableMode\n"
	       "  --set-everyone     OPT-IN: set com.apple.sharingd DiscoverableMode=Everyone\n"
	       "  -h, --help         Show this help\n",
	       prog != NULL ? prog : "vayu_airdrop_probe");
}

static void
print_sysctl_string(const char *name)
{
	char buf[512];
	size_t len = sizeof(buf) - 1U;

	memset(buf, 0, sizeof(buf));
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
		printf("sysctl %-20s : <absent: %s (%d)>\n", name, strerror(errno), errno);
		return;
	}
	if (len >= sizeof(buf)) {
		len = sizeof(buf) - 1U;
	}
	buf[len] = '\0';
	while (len > 0U && (buf[len - 1U] == '\n' || buf[len - 1U] == '\r' || buf[len - 1U] == '\0')) {
		buf[--len] = '\0';
	}
	printf("sysctl %-20s : %s\n", name, buf[0] != '\0' ? buf : "<empty>");
}

static int
query_if_mtu(const char *ifname)
{
	struct ifreq ifr;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		fd = socket(AF_INET6, SOCK_DGRAM, 0);
	}
	if (fd < 0) {
		return -1;
	}
	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifname, sizeof(ifr.ifr_name) - 1U);
	int mtu = (ioctl(fd, SIOCGIFMTU, &ifr) == 0) ? ifr.ifr_mtu : -1;
	close(fd);
	return mtu;
}

static void
inspect_one_iface(struct ifaddrs *ifap, const char *target)
{
	bool found = false;
	unsigned int flags = 0U;
	unsigned int ifidx = if_nametoindex(target);
	int mtu = query_if_mtu(target);
	char ipv4_list[256];
	char ipv6_list[512];
	bool has_fe80 = false;

	ipv4_list[0] = '\0';
	ipv6_list[0] = '\0';

	for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
		if (ifa->ifa_name == NULL || strcmp(ifa->ifa_name, target) != 0) {
			continue;
		}
		found = true;
		flags = ifa->ifa_flags;
		if (ifa->ifa_addr == NULL) {
			continue;
		}
		/* Intentionally skip AF_LINK so raw hardware MACs are never dumped. */
		if (ifa->ifa_addr->sa_family == AF_INET) {
			const struct sockaddr_in *sin = (const struct sockaddr_in *)(const void *)ifa->ifa_addr;
			char abuf[INET_ADDRSTRLEN];
			if (inet_ntop(AF_INET, &sin->sin_addr, abuf, sizeof(abuf)) != NULL) {
				size_t cur = strlen(ipv4_list);
				(void)snprintf(ipv4_list + cur, sizeof(ipv4_list) - cur,
				    "%s%s", cur > 0U ? "," : "", abuf);
			}
		} else if (ifa->ifa_addr->sa_family == AF_INET6) {
			const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)(const void *)ifa->ifa_addr;
			struct in6_addr clean = sin6->sin6_addr;
			if (clean.s6_addr[0] == 0xfe && (clean.s6_addr[1] & 0xc0) == 0x80) {
				has_fe80 = true;
			}
			vayu_probe_clear_kame_scope(clean.s6_addr);
			char abuf[INET6_ADDRSTRLEN];
			if (inet_ntop(AF_INET6, &clean, abuf, sizeof(abuf)) != NULL) {
				size_t cur = strlen(ipv6_list);
				(void)snprintf(ipv6_list + cur, sizeof(ipv6_list) - cur,
				    "%s%s%%%s", cur > 0U ? "," : "", abuf, target);
			}
		}
	}

	if (!found) {
		printf("iface  %-6s : <absent>\n", target);
		return;
	}
	char flbuf[96];
	vayu_probe_format_ifflags(flags, IFF_UP, IFF_RUNNING, IFF_BROADCAST,
	    IFF_MULTICAST, IFF_POINTOPOINT, flbuf, sizeof(flbuf));
	printf("iface  %-6s : idx=%u mtu=%d flags=0x%x<%s> ipv4=%s ipv6=%s fe80=%s\n",
	    target, ifidx, mtu, flags, flbuf,
	    ipv4_list[0] != '\0' ? ipv4_list : "<none>",
	    ipv6_list[0] != '\0' ? ipv6_list : "<none>",
	    has_fe80 ? "yes" : "no");
}

static void
inspect_interfaces(void)
{
	struct ifaddrs *ifap = NULL;
	if (getifaddrs(&ifap) != 0) {
		printf("iface  <err>  : getifaddrs failed: %s (%d)\n", strerror(errno), errno);
		return;
	}
	inspect_one_iface(ifap, "en0");
	inspect_one_iface(ifap, "awdl0");
	freeifaddrs(ifap);
}

static void
read_discoverable_mode(const char *tag)
{
	static const CFStringRef kApp = CFSTR("com.apple.sharingd");
	static const CFStringRef kKey = CFSTR("DiscoverableMode");
	CFPropertyListRef val = CFPreferencesCopyAppValue(kKey, kApp);
	if (val == NULL) {
		val = CFPreferencesCopyValue(kKey, kApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	}
	char raw[64];
	raw[0] = '\0';
	if (val != NULL) {
		if (CFGetTypeID(val) == CFStringGetTypeID()) {
			(void)CFStringGetCString((CFStringRef)val, raw, (CFIndex)sizeof(raw), kCFStringEncodingUTF8);
		}
		CFRelease(val);
	}
	printf("prefs  %-16s : DiscoverableMode=%s\n",
	    tag, vayu_probe_sanitize_discoverable_mode(raw));
}

static void
set_discoverable_mode_everyone(void)
{
	static const CFStringRef kApp = CFSTR("com.apple.sharingd");
	static const CFStringRef kKey = CFSTR("DiscoverableMode");
	CFPreferencesSetAppValue(kKey, CFSTR("Everyone"), kApp);
	Boolean ok = CFPreferencesAppSynchronize(kApp);
	printf("prefs  set-everyone     : sync=%s\n", ok ? "ok" : "fail");
	read_discoverable_mode("sharingd(after)");
}

struct browse_slot {
	const char   *regtype;
	DNSServiceRef sdref;
	int           fd;
	uint32_t      add_total;
	uint32_t      rmv_total;
	uint32_t      add_awdl0;
	uint32_t      add_en0;
	uint32_t      add_other;
};

static void DNSSD_API
on_browse_reply(DNSServiceRef sdref, DNSServiceFlags flags, uint32_t ifidx,
    DNSServiceErrorType err, const char *service_name, const char *regtype,
    const char *reply_domain, void *ctx)
{
	struct browse_slot *slot = (struct browse_slot *)ctx;
	(void)sdref;

	if (err != kDNSServiceErr_NoError) {
		printf("dnssd  ERR   type=%s err=%d\n",
		    slot != NULL ? slot->regtype : "?", (int)err);
		return;
	}
	char ifname[IF_NAMESIZE];
	if (ifidx == 0U) {
		snprintf(ifname, sizeof(ifname), "any");
	} else if (if_indextoname(ifidx, ifname) == NULL) {
		snprintf(ifname, sizeof(ifname), "if%u", (unsigned)ifidx);
	}

	bool is_add = ((flags & kDNSServiceFlagsAdd) != 0U);
	if (slot != NULL) {
		if (is_add) {
			slot->add_total++;
			if (strcmp(ifname, "awdl0") == 0) {
				slot->add_awdl0++;
			} else if (strcmp(ifname, "en0") == 0) {
				slot->add_en0++;
			} else {
				slot->add_other++;
			}
		} else {
			slot->rmv_total++;
		}
	}

	char safe_name[128];
	char safe_type[64];
	char safe_dom[64];
	vayu_probe_sanitize_label(service_name, safe_name, sizeof(safe_name));
	vayu_probe_sanitize_label(regtype, safe_type, sizeof(safe_type));
	vayu_probe_sanitize_label(reply_domain, safe_dom, sizeof(safe_dom));

	printf("dnssd  %-3s   if=%-6s(idx=%2u) flags=0x%04x type=%-20s domain=%-8s name=%s\n",
	    is_add ? "ADD" : "RMV",
	    ifname, (unsigned)ifidx, (unsigned)flags,
	    safe_type, safe_dom, safe_name);
	fflush(stdout);
}

static uint64_t
now_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0ULL;
	}
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int
run_dnssd_browse(const struct vayu_probe_opts *opts)
{
	struct browse_slot slots[3];
	size_t nslots = 0U;

	memset(slots, 0, sizeof(slots));
	slots[nslots++].regtype = "_airdrop._tcp.";
	if (opts->include_companion) {
		slots[nslots++].regtype = "_companion-link._tcp.";
	}
	if (opts->include_airplay) {
		slots[nslots++].regtype = "_airplay._tcp.";
	}

	uint32_t ifidx = kDNSServiceInterfaceIndexAny;
	if (opts->iface_filter[0] != '\0') {
		ifidx = if_nametoindex(opts->iface_filter);
		if (ifidx == 0U) {
			fprintf(stderr, "dnssd: unknown interface '%s'\n", opts->iface_filter);
			return 2;
		}
	}

	DNSServiceFlags bflags = kDNSServiceFlagsIncludeP2P;
	size_t active = 0U;
	for (size_t i = 0U; i < nslots; i++) {
		slots[i].fd = -1;
		DNSServiceErrorType e = DNSServiceBrowse(&slots[i].sdref, bflags, ifidx,
		    slots[i].regtype, NULL, on_browse_reply, &slots[i]);
		if (e != kDNSServiceErr_NoError) {
			printf("dnssd  START FAIL type=%s err=%d (mDNSResponder unavailable?)\n",
			    slots[i].regtype, (int)e);
			slots[i].sdref = NULL;
			continue;
		}
		slots[i].fd = DNSServiceRefSockFD(slots[i].sdref);
		if (slots[i].fd < 0) {
			printf("dnssd  START FAIL type=%s bad sockfd\n", slots[i].regtype);
			DNSServiceRefDeallocate(slots[i].sdref);
			slots[i].sdref = NULL;
			continue;
		}
		printf("dnssd  START OK   type=%-20s flags=IncludeP2P(0x%x) if=%s(idx=%u) timeout=%ds\n",
		    slots[i].regtype, (unsigned)bflags,
		    opts->iface_filter[0] != '\0' ? opts->iface_filter : "any",
		    (unsigned)ifidx, opts->timeout_sec);
		active++;
	}
	fflush(stdout);

	if (active == 0U) {
		return 1;
	}

	uint64_t deadline = now_ms() + (uint64_t)opts->timeout_sec * 1000ULL;
	while (!g_stop) {
		uint64_t tnow = now_ms();
		if (tnow >= deadline) {
			break;
		}
		uint64_t rem = deadline - tnow;
		struct timeval tv;
		tv.tv_sec = (time_t)(rem / 1000ULL);
		tv.tv_usec = (suseconds_t)((rem % 1000ULL) * 1000ULL);
		if (tv.tv_sec > 1) {
			tv.tv_sec = 1;
			tv.tv_usec = 0;
		}

		fd_set rfds;
		FD_ZERO(&rfds);
		int maxfd = -1;
		for (size_t i = 0U; i < nslots; i++) {
			if (slots[i].fd >= 0) {
				FD_SET(slots[i].fd, &rfds);
				if (slots[i].fd > maxfd) {
					maxfd = slots[i].fd;
				}
			}
		}
		if (maxfd < 0) {
			break;
		}
		int rc = select(maxfd + 1, &rfds, NULL, NULL, &tv);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			printf("dnssd  SELECT ERR %s (%d)\n", strerror(errno), errno);
			break;
		}
		if (rc == 0) {
			continue;
		}
		for (size_t i = 0U; i < nslots; i++) {
			if (slots[i].fd >= 0 && FD_ISSET(slots[i].fd, &rfds)) {
				DNSServiceErrorType pe = DNSServiceProcessResult(slots[i].sdref);
				if (pe != kDNSServiceErr_NoError) {
					printf("dnssd  PROCESS ERR type=%s err=%d\n", slots[i].regtype, (int)pe);
					DNSServiceRefDeallocate(slots[i].sdref);
					slots[i].sdref = NULL;
					slots[i].fd = -1;
				}
			}
		}
	}

	for (size_t i = 0U; i < nslots; i++) {
		if (slots[i].sdref != NULL) {
			DNSServiceRefDeallocate(slots[i].sdref);
			slots[i].sdref = NULL;
			slots[i].fd = -1;
		}
	}

	printf("SUMMARY:");
	for (size_t i = 0U; i < nslots; i++) {
		printf(" [%s add=%u rmv=%u awdl0=%u en0=%u other=%u]",
		    slots[i].regtype,
		    slots[i].add_total, slots[i].rmv_total,
		    slots[i].add_awdl0, slots[i].add_en0, slots[i].add_other);
	}
	printf("\n");
	return 0;
}

int
main(int argc, char **argv)
{
	struct vayu_probe_opts opts;
	if (vayu_probe_parse_args(argc, argv, &opts) != 0) {
		print_usage(argc > 0 ? argv[0] : "vayu_airdrop_probe");
		return 2;
	}
	if (opts.show_help) {
		print_usage(argc > 0 ? argv[0] : "vayu_airdrop_probe");
		return 0;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	printf("=== vayu_airdrop_probe (F47-04 native Darwin) ===\n");
	print_sysctl_string("kern.awdl_ctl");
	print_sysctl_string("kern.vayu_wifi_sta");
	inspect_interfaces();
	read_discoverable_mode("sharingd");
	if (opts.set_everyone) {
		set_discoverable_mode_everyone();
	}
	if (opts.no_browse) {
		return 0;
	}
	return run_dnssd_browse(&opts);
}

#endif /* __APPLE__ && !VAYU_PROBE_HOST_TEST */
