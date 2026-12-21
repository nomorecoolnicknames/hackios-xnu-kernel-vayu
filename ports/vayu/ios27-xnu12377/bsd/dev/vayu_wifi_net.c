/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * Origin: rb-k33 wt/daily5-tree bsd/dev/vayu_wifi_net.c (the 8796 line, iOS 16.5). Ported to xnu-12377:
 *  - struct hakios_net_link on this tree has a `counts` member (left NULL here) and hakios_net_has_ipv4() is gone: its
 *    one question is asked of the interface KPI instead (net_en0_has_ipv4() below,
 *    ifnet_find_by_name()/ifnet_get_address_list_family());
 *  - en0 itself is bsd/dev/hakios.net.c, which this tree builds for scion_vayu since i27-04, behind vayu_net27=1 /
 *    vayu_radio27=1 (default 0): with either argument the attach makes the interface, and with neither it answers
 *    false, the frames are dropped (the weak answer of bsd/dev/vayu_wifi27_deps.c) and this file says so in its log;
 *  - SIOCPROTOATTACH (the ioctl that attaches IPv4 to en0) lives in <sys/sockio_private.h> on this tree
 *    (bsd/sys/sockio.h:176 on the 8796 line), which <sys/sockio.h> includes when the kernel is built with -DPRIVATE:
 *    the code is unchanged;
 *  - the data path is opened only with vayu_wifi27=1 (and vayu_wifi_dhcp=, vayu_wifi_join=, as before).
 */
/*
 * W25: the data path after the handshake — en0 on the Wi-Fi link, and (behind vayu_wifi_dhcp)
 * a minimal DHCP client with an ARP/ICMP proof that the network is reachable.  vayu_wifi_dhcp=1
 * starts it at once (a run without userland), vayu_wifi_dhcp=2 only as a fallback: if iOS's
 * configd has not put an IPv4 address on en0 within 30 s of the link coming up, the kernel asks
 * for a lease itself and gives en0 the address and default route (W25o).
 *
 * Frames cross here in Ethernet form: the driver converts to and from the native-wifi shape the
 * firmware's HTT data path carries (24-byte header, to/from DS, LLC/SNAP), and hands what arrives
 * to hakios_net_input() (bsd/dev/hakios.net.c), which is the interface iOS and configd see as en0.
 * With vayu_wifi_dhcp=1 the kernel also asks for a lease itself, so a run without userland still
 * proves the path end to end: DISCOVER/OFFER/REQUEST/ACK, then ARP for the router and one ICMP
 * echo to it.  iOS's configd stays free to do its own DHCP; the two do not interfere (different
 * xids, one lease).
 *
 * Nothing secret is logged: no passphrase, no keys, no addresses beyond what the rest of the
 * Wi-Fi lines already say.
 *
 * MIT License.  Copyright (c) 2026 The Redwood Project (W25 adaptation).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/route.h>
#include <netinet/in.h>
#include <pexpert/pexpert.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/random.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/hakios.net.h>
#include <sys/hakios.sta.h>
#include <sys/vayu_wifi_ap.h>
#include <sys/vayu_wifi_net.h>
#include <sys/vayu_wifi_rsn.h>
#include <sys/vayu_wifi_scan.h>
#include <sys/vayu_wifi_sta.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_wifi27.h>
#include <sys/vayu_i27_outdoor_f45_logic.h>

#define ETH_HLEN                14U
#define ETH_TYPE_IP             0x0800U
#define ETH_TYPE_ARP            0x0806U
#define ETH_TYPE_EAPOL          0x888eU
#define IP_PROTO_ICMP           1U
#define IP_PROTO_UDP            17U
#define DHCP_CLIENT_PORT        68U
#define DHCP_SERVER_PORT        67U
#define DHCP_MAGIC              0x63825363U
#define IP4(a)                  (a)[0], (a)[1], (a)[2], (a)[3]
#define KEEP_SECS_DEFAULT       180U    /* vayu_wifi_keep=1 without vayu_wifi_keep_secs */

enum dhcp_state { DHCP_OFF, DHCP_INIT, DHCP_SELECTING, DHCP_REQUESTING, DHCP_BOUND, DHCP_FAILED };

static struct {
	bool started, linked, sta_attached, dhcp_on, keep;
	bool protected;                 /* the pairwise key is in: data frames Protected and encrypted, else (open) neither */
	uint32_t dhcp_mode;             /* 0 off, 1 at once, 2 fallback after 30 s */
	uint32_t keep_secs;             /* vayu_wifi_keep_secs: hold time, 0 = until the run ends */
	bool fallback_armed, fallback_said, fallback_bound;
	bool f45_wifi_linkloss;         /* F45-09 (vayu_wifi_linkloss=1): flush en0 route/IP on link loss */
	uint64_t link_ms;
	uint32_t chan;                  /* the channel and rssi of the join, for Apple80211's state */
	int32_t rssi;
	uint32_t dhcp_state, dhcp_tries, arp_tries, icmp_tries, probe_stage;
	uint32_t xid;
	/* W25n: addresses stay in the packet's byte order, as four bytes.  They used to be read
	 * with memcpy into a u32 and written back the same way, but the requested-address option
	 * (50) was built from a host-order value, so the REQUEST asked for 41.0.0.10 instead of
	 * 10.0.0.41 and the server NAKed us.  Printing was swapped for the same reason. */
	uint8_t offered_ip[4], server_ip[4], lease_ip[4], mask[4], router[4], dns[4];
	uint32_t dhcp_seen;
	uint64_t next_send_ms, deadline_ms;
	uint32_t tx_frames, tx_bytes, tx_drop, rx_frames, rx_bytes, rx_drop;
	uint8_t mac[6], bssid[6], router_mac[6], ssid[32];
	uint32_t ssid_len;
	int (*tx80211)(const uint8_t *frame, uint32_t len, bool clear);
	int (*log)(const char *format, ...) __printflike(1, 2);
} net;

/* W25r: en0 exists as soon as the radio's address is known, not only when a join has come through.
 * iOS's wifid finds the interface and its IO80211 services from this alone (HakiosWLANStart is
 * called by hakios_net_attach), asks it for the channels and for a scan, and shows the list even
 * when no network is joined.  The link can be down: the interface is there, frames are refused. */
static struct hakios_net_link net_if_link;
static bool net_if_attached;

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

/* ---- checksums --------------------------------------------------------------------------------- */

static uint32_t
sum16(const uint8_t *p, uint32_t len, uint32_t sum)
{
	while (len > 1) {
		sum += (uint32_t)p[0] << 8 | p[1];
		p += 2;
		len -= 2;
	}
	if (len != 0) {
		sum += (uint32_t)p[0] << 8;
	}
	return sum;
}

static uint16_t
fold(uint32_t sum)
{
	while ((sum >> 16) != 0) {
		sum = (sum & 0xffffU) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

/* ---- sending ----------------------------------------------------------------------------------- */

/* 0 sent, -1 an error, -2 no room in the radio's TX pool (the frame may be queued) */
static int
net_send_eth(const uint8_t *frame, uint32_t len)
{
	uint8_t f[1600];
	uint32_t flen;

	if (!net.started || net.tx80211 == NULL || len < ETH_HLEN || len - ETH_HLEN + 32 > sizeof(f)) {
		return -1;
	}
	/* Ethernet -> native wifi: 24-byte data header, to DS, LLC/SNAP, then the payload */
	memset(f, 0, 24);
	f[0] = 0x08;
	f[1] = net.protected ? 0x41 : 0x01;     /* to DS, + protected with the pairwise key (an open network: not) */
	memcpy(f + 4, net.bssid, 6);            /* addr1: the AP */
	memcpy(f + 10, net.mac, 6);             /* addr2: us */
	memcpy(f + 16, frame, 6);               /* addr3: the destination */
	f[24] = 0xaa;
	f[25] = 0xaa;
	f[26] = 0x03;
	f[27] = 0x00;
	f[28] = 0x00;
	f[29] = 0x00;
	f[30] = frame[12];
	f[31] = frame[13];
	memcpy(f + 32, frame + ETH_HLEN, len - ETH_HLEN);
	flen = len - ETH_HLEN + 32;
	{
		int rc = net.tx80211(f, flen, !net.protected);

		if (rc != 0) {
			if (rc != -2) {
				net.tx_drop++;
			}
			return rc;
		}
	}
	net.tx_frames++;
	net.tx_bytes += len;
	return 0;
}

/* ---- DHCP -------------------------------------------------------------------------------------- */

static uint8_t *
dhcp_options(uint8_t *p, uint8_t code, uint8_t len, const uint8_t *data)
{
	*p++ = code;
	*p++ = len;
	if (data != NULL) {
		memcpy(p, data, len);
	} else {
		memset(p, 0, len);
	}
	return p + len;
}

static bool
dhcp_send(uint8_t type)
{
	static uint8_t e[300 + 40], *b, *p;
	uint32_t total;
	uint16_t udp_len;
	uint8_t *ip;

	memset(e, 0, sizeof(e));
	memset(e, 0xff, 6);                     /* broadcast */
	memcpy(e + 6, net.mac, 6);
	e[12] = 0x08;
	e[13] = 0x00;
	ip = e + ETH_HLEN;
	ip[0] = 0x45;
	ip[8] = 64;                             /* ttl */
	ip[9] = (uint8_t)IP_PROTO_UDP;
	/* 0.0.0.0 -> 255.255.255.255 */
	memset(ip + 16, 0xff, 4);
	b = ip + 20 + 8;                        /* BOOTP */
	b[0] = 1;                               /* BOOTREQUEST */
	b[1] = 1;                               /* Ethernet */
	b[2] = 6;
	b[4] = (uint8_t)(net.xid >> 24);
	b[5] = (uint8_t)(net.xid >> 16);
	b[6] = (uint8_t)(net.xid >> 8);
	b[7] = (uint8_t)net.xid;
	b[10] = 0x80;                           /* broadcast flag */
	memcpy(b + 28, net.mac, 6);
	p = b + 236;
	*p++ = 0x63;
	*p++ = 0x82;
	*p++ = 0x53;
	*p++ = 0x63;
	p = dhcp_options(p, 53, 1, &type);
	if (type == 3) {                        /* REQUEST */
		p = dhcp_options(p, 50, 4, net.offered_ip);
		p = dhcp_options(p, 54, 4, net.server_ip);
	}
	static const uint8_t want[4] = { 1, 3, 6, 15 };
	p = dhcp_options(p, 55, sizeof(want), want);
	*p++ = 255;
	total = (uint32_t)(p - ip);             /* IP total length */
	ip[2] = (uint8_t)(total >> 8);
	ip[3] = (uint8_t)total;
	{
		uint16_t sum = fold(sum16(ip, 20, 0));

		ip[10] = (uint8_t)(sum >> 8);
		ip[11] = (uint8_t)sum;
	}
	udp_len = (uint16_t)(total - 20);
	ip[20] = 0;
	ip[21] = (uint8_t)DHCP_CLIENT_PORT;
	ip[22] = 0;
	ip[23] = (uint8_t)DHCP_SERVER_PORT;
	ip[24] = (uint8_t)(udp_len >> 8);
	ip[25] = (uint8_t)udp_len;
	return net_send_eth(e, ETH_HLEN + total) == 0;
}


/* ---- W25o: give the lease to en0 (the kernel's fallback when iOS's configd never got one) ------ */

/* The same bytes as net/if.h's ifaliasreq, which in_control() casts SIOCAIFADDR to (vayu_usbnet_ecm.c). */
struct in_aliasreq {
	char ifra_name[IFNAMSIZ];
	struct sockaddr_in ifra_addr;
	struct sockaddr_in ifra_broadaddr;
	struct sockaddr_in ifra_mask;
};

static uint32_t
ip4_host(const uint8_t a[4])
{
	return (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
}

static void
net_assign_address(void)
{
	struct in_aliasreq ifra;
	struct sockaddr_in dst, rtmask, gateway;
	struct ifreq ifr;
	struct sockaddr_in *sin;
	socket_t so = NULL;
	uint32_t ip = ip4_host(net.lease_ip), mask = ip4_host(net.mask);
	errno_t error;

	if (ip == 0) {
		return;
	}
	if (mask == 0) {
		mask = 0xffffff00U;
	}
	error = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	if (error != 0) {
		net.log("vayu-wifi: W25 S5 dhcp: ERROR no socket to give en0 its address: %d\n", error);
		return;
	}
	memset(&ifr, 0, sizeof(ifr));
	strlcpy(ifr.ifr_name, "en0", sizeof(ifr.ifr_name));
	(void)sock_ioctl(so, SIOCPROTOATTACH, &ifr);

	memset(&ifra, 0, sizeof(ifra));
	strlcpy(ifra.ifra_name, "en0", sizeof(ifra.ifra_name));
	sin = &ifra.ifra_addr;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(ip);
	sin = &ifra.ifra_mask;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(mask);
	sin = &ifra.ifra_broadaddr;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(ip | ~mask);
	error = sock_ioctl(so, SIOCAIFADDR, &ifra);
	net.log("vayu-wifi: W25 S5 dhcp: %s en0 %u.%u.%u.%u/%u.%u.%u.%u: %d\n",
	    error == 0 ? "OK address" : "ERROR address", IP4(net.lease_ip), IP4(net.mask), error);

	memset(&ifr, 0, sizeof(ifr));
	strlcpy(ifr.ifr_name, "en0", sizeof(ifr.ifr_name));
	if (sock_ioctl(so, SIOCGIFFLAGS, &ifr) == 0) {
		ifr.ifr_flags |= IFF_UP;
		(void)sock_ioctl(so, SIOCSIFFLAGS, &ifr);
	}
	sock_close(so);

	if (ip4_host(net.router) != 0) {
		memset(&dst, 0, sizeof(dst));
		dst.sin_len = sizeof(dst);
		dst.sin_family = AF_INET;
		memset(&rtmask, 0, sizeof(rtmask));
		rtmask.sin_len = sizeof(rtmask);
		rtmask.sin_family = AF_INET;
		memset(&gateway, 0, sizeof(gateway));
		gateway.sin_len = sizeof(gateway);
		gateway.sin_family = AF_INET;
		gateway.sin_addr.s_addr = htonl(ip4_host(net.router));
		error = rtrequest(RTM_ADD, (struct sockaddr *)(void *)&dst, (struct sockaddr *)(void *)&gateway,
		    (struct sockaddr *)(void *)&rtmask, RTF_UP | RTF_GATEWAY | RTF_STATIC, NULL);
		net.log("vayu-wifi: W25 S5 dhcp: %s default route via %u.%u.%u.%u: %d\n",
		    error == 0 ? "OK" : "ERROR", IP4(net.router), error);
	}
}

/* a DHCP message for our xid, from the server's port to ours */
static void
dhcp_rx(const uint8_t *e, uint32_t len)
{
	const uint8_t *ip = e + ETH_HLEN, *udp, *b, *p, *end;
	uint32_t ihl, xid;
	uint8_t type = 0;

	if (len < ETH_HLEN + 20 + 8 + 240 || e[12] != 0x08 || e[13] != 0x00) {
		return;
	}
	ihl = (uint32_t)(ip[0] & 0x0f) * 4;
	if (ip[0] >> 4 != 4 || ihl < 20 || ip[9] != IP_PROTO_UDP) {
		return;
	}
	udp = ip + ihl;
	if (((udp[0] << 8 | udp[1]) != DHCP_SERVER_PORT) || ((udp[2] << 8 | udp[3]) != DHCP_CLIENT_PORT)) {
		return;
	}
	b = udp + 8;
	if (len < (uint32_t)(b - e) + 240 || b[0] != 2) {
		return;
	}
	xid = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
	if (net.dhcp_seen < 8) {
		net.dhcp_seen++;
		net.log("vayu-wifi: W25 S5 dhcp: frame from %u.%u.%u.%u:%u to :%u xid %s\n",
		    ip[12], ip[13], ip[14], ip[15], (uint32_t)udp[0] << 8 | udp[1],
		    (uint32_t)udp[2] << 8 | udp[3], xid == net.xid ? "ours" : "other");
	}
	if (xid != net.xid) {
		return;
	}
	p = b + 236;                            /* magic cookie */
	if (p[0] != 0x63 || p[1] != 0x82 || p[2] != 0x53 || p[3] != 0x63) {
		return;
	}
	p = b + 240;
	end = e + len;                         /* every option has to lie inside the frame */
	for (; p + 2 <= end && *p != 255 && p + 2 + p[1] <= end; p += 2 + p[1]) {
		if (p[0] == 53 && p[1] >= 1) {
			type = p[2];
		} else if (p[0] == 1 && p[1] == 4) {
			memcpy(net.mask, p + 2, 4);
		} else if (p[0] == 3 && p[1] >= 4) {
			memcpy(net.router, p + 2, 4);
		} else if (p[0] == 6 && p[1] >= 4) {
			memcpy(net.dns, p + 2, 4);
		}
	}
	if (type == 2 && net.dhcp_state == DHCP_SELECTING) {     /* OFFER */
		memcpy(net.offered_ip, b + 16, 4);
		memset(net.server_ip, 0, 4);                    /* server id is an option */
		for (p = b + 240; p + 2 <= end && *p != 255 && p + 2 + p[1] <= end; p += 2 + p[1]) {
			if (p[0] == 54 && p[1] >= 4) {
				memcpy(net.server_ip, p + 2, 4);
			}
		}
		net.dhcp_state = DHCP_REQUESTING;
		net.dhcp_tries = 0;
		net.next_send_ms = now_ms();
		net.log("vayu-wifi: W25 S5 dhcp: OK offer %u.%u.%u.%u from %u.%u.%u.%u\n",
		    IP4(net.offered_ip), IP4(net.server_ip));
	} else if (type == 5 && (net.dhcp_state == DHCP_REQUESTING || net.dhcp_state == DHCP_SELECTING)) {  /* ACK */
		memcpy(net.lease_ip, b + 16, 4);
		net.dhcp_state = DHCP_BOUND;
		net.probe_stage = 1;
		net.arp_tries = 0;
		net.next_send_ms = now_ms();
		net.log("vayu-wifi: W25 S5 dhcp: OK bound %u.%u.%u.%u mask %u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u%s\n",
		    IP4(net.lease_ip), IP4(net.mask), IP4(net.router), IP4(net.dns),
		    net.fallback_bound ? " (fallback)" : "");
		if (net.fallback_bound || net.dhcp_mode == 1) {
			net_assign_address();
		}
	} else if (type == 6) {                 /* NAK */
		net.dhcp_state = DHCP_FAILED;
		net.log("vayu-wifi: W25 S5 dhcp: ERROR nak from the server\n");
	}
}

/* ---- ARP and ICMP to the router ---------------------------------------------------------------- */

static bool
send_arp(void)
{
	uint8_t e[42];

	memset(e, 0xff, 6);
	memcpy(e + 6, net.mac, 6);
	e[12] = 0x08;
	e[13] = 0x06;
	e[14] = 0x00;
	e[15] = 0x01;                           /* Ethernet */
	e[16] = 0x08;
	e[17] = 0x00;                           /* IPv4 */
	e[18] = 6;
	e[19] = 4;
	e[20] = 0x00;
	e[21] = 0x01;                           /* request */
	memcpy(e + 22, net.mac, 6);
	memcpy(e + 28, net.lease_ip, 4);
	memset(e + 32, 0, 6);
	memcpy(e + 38, net.router, 4);
	return net_send_eth(e, sizeof(e)) == 0;
}

static void
arp_rx(const uint8_t *e, uint32_t len)
{
	if (len < 42 || e[20] != 0 || e[21] != 2) {
		return;
	}
	if (memcmp(e + 38, net.lease_ip, 4) == 0 && net.probe_stage == 1) {
		memcpy(net.router_mac, e + 22, 6);
		net.probe_stage = 2;
		net.icmp_tries = 0;
		net.next_send_ms = now_ms();
		net.log("vayu-wifi: W25 S6 probe: OK arp reply from the router %u.%u.%u.%u\n", IP4(net.router));
	}
}

static bool
send_icmp(void)
{
	uint8_t e[14 + 20 + 8 + 32];
	uint8_t *ip = e + ETH_HLEN, *icmp = ip + 20;
	uint16_t sum;
	uint32_t total = 20 + 8 + 32;

	memset(e, 0, sizeof(e));
	/* the router's MAC from its ARP reply; if that never came, the AP's address (a home router is
	 * usually the access point here) */
	memcpy(e, net.probe_stage >= 2 ? net.router_mac : net.bssid, 6);
	memcpy(e + 6, net.mac, 6);
	e[12] = 0x08;
	e[13] = 0x00;
	ip[0] = 0x45;
	ip[2] = (uint8_t)(total >> 8);
	ip[3] = (uint8_t)total;
	ip[8] = 64;
	ip[9] = (uint8_t)IP_PROTO_ICMP;
	memcpy(ip + 12, net.lease_ip, 4);
	memcpy(ip + 16, net.router, 4);
	{
		uint16_t sum = fold(sum16(ip, 20, 0));

		ip[10] = (uint8_t)(sum >> 8);
		ip[11] = (uint8_t)sum;
	}
	icmp[0] = 8;
	icmp[4] = 0x25;
	icmp[5] = 0x25;
	icmp[6] = 0;
	icmp[7] = 1;
	for (uint32_t i = 0; i < 32; i++) {
		icmp[8 + i] = (uint8_t)i;
	}
	sum = fold(sum16(icmp, 8 + 32, 0));
	icmp[2] = (uint8_t)(sum >> 8);
	icmp[3] = (uint8_t)sum;
	return net_send_eth(e, sizeof(e)) == 0;
}

static void
icmp_rx(const uint8_t *e, uint32_t len)
{
	const uint8_t *ip = e + ETH_HLEN, *icmp;
	uint32_t ihl;

	if (len < ETH_HLEN + 20 + 8 || e[12] != 0x08 || e[13] != 0x00 || ip[9] != IP_PROTO_ICMP) {
		return;
	}
	ihl = (uint32_t)(ip[0] & 0x0f) * 4;
	icmp = ip + ihl;
	if (icmp[0] == 0 && net.probe_stage == 2) {      /* echo reply */
		net.probe_stage = 3;
		net.log("vayu-wifi: W25 S6 probe: OK icmp echo reply from the router\n");
	}
}

/* ---- RX from the HTT ring ---------------------------------------------------------------------- */

void
vayu_net_rx_80211(const uint8_t *f, uint32_t len, uint32_t decap, uint32_t hdr)
{
	static uint8_t e[1600];
	const uint8_t *da, *sa, *llc;
	uint32_t elen;

	if (!net.started || len < 16) {
		net.rx_drop++;
		return;
	}
	if (decap == 2 || decap == 3) {         /* the firmware already gave us Ethernet */
		if (len > sizeof(e)) {
			net.rx_drop++;
			return;
		}
		memcpy(e, f, len);
		elen = len;
	} else {
		if (hdr < 24 || len < hdr + 8 || (f[0] & 0x0c) != 0x08) {
			return;                 /* not a data frame (management, control) */
		}
		da = f + 4;
		sa = (f[1] & 0x02) != 0 ? f + 16 : f + 10;      /* from DS: addr3 is the source */
		llc = f + hdr;
		if (llc[0] != 0xaa || llc[1] != 0xaa || llc[2] != 0x03 || len - hdr - 8 > sizeof(e) - ETH_HLEN) {
			net.rx_drop++;
			return;
		}
		memcpy(e, da, 6);
		memcpy(e + 6, sa, 6);
		e[12] = llc[6];
		e[13] = llc[7];
		memcpy(e + ETH_HLEN, llc + 8, len - hdr - 8);
		elen = len - hdr - 8 + ETH_HLEN;
	}
	net.rx_frames++;
	net.rx_bytes += elen;
	if (elen >= ETH_HLEN && e[12] == 0x88 && e[13] == 0x8e) {
		return;                         /* EAPOL goes to the handshake, not to the stack */
	}
	hakios_net_input(e, elen);
	if (e[12] == 0x08 && e[13] == 0x00) {
		dhcp_rx(e, elen);
		icmp_rx(e, elen);
	} else if (e[12] == 0x08 && e[13] == 0x06) {
		arp_rx(e, elen);
	}
}

/* ---- W25p: a short queue for when the radio's TX pool is full -------------------------------- */

#define NET_TX_QUEUE    32
#define NET_TX_MAX      1600

/* i27-12-port-wifi-softap: ap_send_eth() is at the end of this file, and the queue now says which vdev a
 * frame is for (0 = the station's en0, VAYU_AP_VDEV = the SoftAP's ap1). */
static int ap_send_eth(const uint8_t *eth, uint32_t len);

static struct net_tx_q {
	uint32_t len;
	uint32_t vdev;
	uint8_t data[NET_TX_MAX];
} *tx_q;
static LCK_GRP_DECLARE(txq_lck_grp, "vayu-wifi-txq");
static LCK_MTX_DECLARE(txq_lock, &txq_lck_grp);
static LCK_GRP_DECLARE(txq_kick_lck_grp, "vayu-wifi-txq-kick");
static LCK_MTX_DECLARE(txq_kick_lock, &txq_kick_lck_grp);
static uint32_t tx_q_head, tx_q_count, tx_q_drop, tx_q_queued, tx_q_sent;

static bool
net_tx_enqueue(const uint8_t *frame, uint32_t len, uint32_t vdev)
{
	bool ok = false;

	if (len == 0 || len > NET_TX_MAX) {
		return false;
	}
	lck_mtx_lock(&txq_lock);
	if (tx_q == NULL) {
		tx_q = kalloc_data(sizeof(*tx_q) * NET_TX_QUEUE, Z_WAITOK | Z_ZERO);
	}
	if (tx_q != NULL && tx_q_count < NET_TX_QUEUE) {
		struct net_tx_q *e = &tx_q[(tx_q_head + tx_q_count) % NET_TX_QUEUE];

		e->len = len;
		e->vdev = vdev;
		memcpy(e->data, frame, len);
		tx_q_count++;
		tx_q_queued++;
		ok = true;
	}
	if (!ok) {
		tx_q_drop++;
	}
	lck_mtx_unlock(&txq_lock);
	return ok;
}

uint32_t
vayu_net_tx_queue_depth(void)
{
	return tx_q_count;
}

/* Called by the HTT completion path (bsd/dev/vayu_wifi_scan.c) as slots come free, and from the
 * station loop: send what the pool had no room for, oldest first. */
void
vayu_net_tx_kick(void)
{
	uint8_t frame[NET_TX_MAX];
	uint32_t len, vdev;

	lck_mtx_lock(&txq_kick_lock);
	lck_mtx_lock(&txq_lock);
	if (tx_q == NULL || tx_q_count == 0) {
		lck_mtx_unlock(&txq_lock);
		lck_mtx_unlock(&txq_kick_lock);
		return;
	}
	len = tx_q[tx_q_head].len;
	vdev = tx_q[tx_q_head].vdev;
	memcpy(frame, tx_q[tx_q_head].data, len);
	lck_mtx_unlock(&txq_lock);

	if ((vdev == 0 ? net_send_eth(frame, len) : ap_send_eth(frame, len)) != 0) {
		lck_mtx_unlock(&txq_kick_lock);
		return;
	}
	lck_mtx_lock(&txq_lock);
	tx_q_head = (tx_q_head + 1) % NET_TX_QUEUE;
	tx_q_count--;
	tx_q_sent++;
	lck_mtx_unlock(&txq_lock);
	lck_mtx_unlock(&txq_kick_lock);
}

/* ---- the interface's transmit callback --------------------------------------------------------- */

static bool
net_transmit(mbuf_t packet, size_t length)
{
	static uint8_t e[1600];
	int rc;

	if (length < ETH_HLEN || length > sizeof(e)) {
		return false;
	}
	if (mbuf_copydata(packet, 0, length, e) != 0) {
		return false;
	}
	rc = net_send_eth(e, (uint32_t)length);
	if (rc == 0) {
		return true;
	}
	if (rc == -2 && net_tx_enqueue(e, (uint32_t)length, 0)) {
		return true;                    /* accepted: the completion path sends it */
	}
	return false;
}

/* ---- the station boundary (what wifid's Apple80211 requests are answered from) ------------------ */

static int
sta_power(bool on)
{
	if (net.f45_wifi_linkloss && !on && net.linked && vayu_sta_serving()) {
		/* F45-09: power 0 leaves active link cleanly so en0 drops carrier outdoors */
		net.log("vayu-wifi: W25 sta: power 0 -> leaving active link (vayu_wifi_linkloss=1)\n");
		(void)vayu_sta_ask_leave();
		return 0;
	}
	net.log("vayu-wifi: W25 sta: power %u (taken; the radio is up)\n", on ? 1 : 0);
	return 0;
}

static int
sta_scan(const struct hakios_sta_scan *what)
{
	unsigned count;
	int error;

	if (vayu_scan_mode == 0) {
		return EOPNOTSUPP;              /* (no radio, or the scan is off: wifid is told so) */
	}
	/* W25r: the station's loop owns the WMI/HTT path, so a scan is asked of it.  It is a new scan
	 * when there is no link (the radio is free) and the last one's results when there is one. */
	if (vayu_sta_serving()) {
		error = vayu_sta_ask_scan(what);
		return error;
	}
	count = vayu_scan_bss_count();
	net.log("vayu-wifi: W25r scan: %u network(s) from the scan at boot, given to Apple80211\n", count);
	return 0;
}

static void
sta_heard(void (*each)(const struct hakios_sta_bss *bss, void *context), void *context)
{
	static struct hakios_sta_bss bss;
	static uint8_t elements[HAKIOS_STA_ELEMENTS_MOST];
	struct vayu_scan_bss found;
	unsigned i, n;

	if (each == NULL) {
		return;
	}
	n = vayu_scan_bss_count();
	for (i = 0; i < n; i++) {
		if (!vayu_scan_bss_get(i, &found, elements, sizeof(elements))) {
			continue;
		}
		memset(&bss, 0, sizeof(bss));
		memcpy(bss.bssid, found.bssid, sizeof(bss.bssid));
		bss.ssid_length = found.ssid_length;
		memcpy(bss.ssid, found.ssid, found.ssid_length <= sizeof(bss.ssid) ? found.ssid_length : sizeof(bss.ssid));
		bss.frequency = found.frequency;
		bss.rssi = found.rssi;
		bss.beacon_interval = found.beacon_interval;
		bss.capability = found.capability;
		bss.age_ms = found.age_ms;
		bss.elements_length = found.elements_length;
		memcpy(bss.elements, elements, found.elements_length);
		each(&bss, context);
	}
}

static int
sta_join(const struct hakios_sta_join *what)
{
	if (what == NULL || what->ssid_length == 0 || what->ssid_length > 32) {
		return EINVAL;
	}
	if (!vayu_sta_serving()) {
		net.log("vayu-wifi: W25r join: ERROR the station's loop is not running\n");
		return ENODEV;
	}
	/* (the station's loop joins: the address, the access point and the key stay there; the log
	 * gets lengths only) */
	net.log("vayu-wifi: W25r join: a name of %u bytes, security %d, a passphrase of %u bytes, asked for by iOS\n",
	    what->ssid_length, what->security, what->passphrase_length);
	return vayu_sta_ask_join(what);
}

static int
sta_leave(void)
{
	return vayu_sta_serving() ? vayu_sta_ask_leave() : 0;
}

static void
sta_state(struct hakios_sta_state *state)
{
	if (state == NULL) {
		return;
	}
	memset(state, 0, sizeof(*state));
	state->phase = net.linked ? HAKIOS_STA_JOINED :
	    (net.sta_attached || net.started ? HAKIOS_STA_IDLE : HAKIOS_STA_OFF);
	memcpy(state->bss.bssid, net.bssid, 6);
	memcpy(state->bss.ssid, net.ssid, net.ssid_len);
	state->bss.ssid_length = (uint8_t)net.ssid_len;
	state->bss.frequency = (uint16_t)(net.chan <= 13 ? 2407 + net.chan * 5 :
	    net.chan == 14 ? 2484 : 5000 + net.chan * 5);
	state->bss.rssi = (int16_t)net.rssi;
}

static unsigned
sta_channels(struct hakios_sta_channel *channels, unsigned most)
{
	uint16_t frequencies[96];
	unsigned i, n, count;

	if (channels == NULL) {
		return 0;
	}
	/* W25r: the channels the kernel's scan is made on, so that Apple80211's channel list (254, 207)
	 * is answered instead of ENXIO -- wifid asks that before it will scan at all.  All of them are
	 * listen-only: the scan never transmits (vayu_wifi_scan.c, SCAN_PASSIVE). */
	n = vayu_scan_channels(frequencies, sizeof(frequencies) / sizeof(frequencies[0]));
	count = n < most ? n : most;
	for (i = 0; i < count; i++) {
		channels[i].frequency = frequencies[i];
		channels[i].flags = HAKIOS_STA_CHANNEL_PASSIVE;
		if (frequencies[i] >= 5260 && frequencies[i] <= 5720) {
			channels[i].flags |= HAKIOS_STA_CHANNEL_RADAR;  /* DFS: a radar may be there */
		}
	}
	return count;
}

/* version of the station ops: the address is a copy, filled at attach */
static struct hakios_sta_ops net_sta_ops;

/* ---- start / stop ------------------------------------------------------------------------------- */

/* W25q: 0 = attach at S4, no events (the 150920 behaviour: iOS ran DHCP).  W25r: 1 = join-done and
 * link events, 2 = the link's events only -- the kernel joined the network itself, so a join-done
 * would tell iOS a join it never asked for is over; the link's event is the one its status bar and
 * Settings need (sb-wifi's _linkDidChange). */
static uint32_t wifi_a80211;

void
vayu_net_reset(int (*log)(const char *format, ...) __printflike(1, 2))
{
	uint32_t v = 0;

	memset(&net, 0, sizeof(net));
	net.log = log != NULL ? log : printf;
	PE_parse_boot_argn("vayu_wifi_dhcp", &v, sizeof(v));
	net.dhcp_mode = v <= 2 ? v : 2;         /* (an unknown value behaves as the fallback) */
	net.dhcp_on = net.dhcp_mode != 0;
	v = 0;
	PE_parse_boot_argn("vayu_wifi_keep", &v, sizeof(v));
	net.keep = v != 0;
	/* vayu_wifi_keep_secs: how long the keep stays joined; absent = the old hard 180 s */
	net.keep_secs = KEEP_SECS_DEFAULT;
	v = 0;
	if (PE_parse_boot_argn("vayu_wifi_keep_secs", &v, sizeof(v))) {
		net.keep_secs = v;
	}
	if (net.keep) {
		net.log("vayu-wifi: keep: %u s (0 = until the run ends)\n", net.keep_secs);
	}
	{
		uint32_t ll = 0;
		(void)PE_parse_boot_argn("vayu_wifi_linkloss", &ll, sizeof(ll));
		net.f45_wifi_linkloss = (ll != 0);
	}
	PE_parse_boot_argn("vayu_wifi_a80211", &wifi_a80211, sizeof(wifi_a80211));
	if (wifi_a80211 != 0) {
		net.log("vayu-wifi: W25r a80211=%u: %s\n", wifi_a80211, wifi_a80211 == 2 ?
		    "link events only, no join-done" : "join-done and link events");
	}
}

bool
vayu_net_keep(void)
{
	return net.keep;
}

/* the hold time of vayu_wifi_keep=1 in seconds; 0 = until the run ends */
uint32_t
vayu_net_keep_secs(void)
{
	return net.keep_secs;
}

void
vayu_net_set_tx(int (*tx80211)(const uint8_t *frame, uint32_t len, bool clear),
    int (*log)(const char *format, ...) __printflike(1, 2))
{
	net.tx80211 = tx80211;
	if (log != NULL) {
		net.log = log;
	}
}

/* W25o: the radio is there as soon as the MAC is known (before the scan and the join), so
 * wifid finds a powered station instead of an interface with nothing behind it.  W25r: and en0
 * itself, with the IO80211 services, is made here -- not when a join comes through -- so the
 * network list exists even when the boot join found nothing. */
static void sta_attach_now(void);

static bool
net_if_make(void)
{
	if (net_if_attached) {
		return true;
	}
	if (net.mac[0] == 0) {
		return false;
	}
	memset(&net_if_link, 0, sizeof(net_if_link));
	net_if_link.name = "vayu-wifi";
	net_if_link.unit = 0;
	memcpy(net_if_link.address, net.mac, 6);
	net_if_link.wireless = true;
	net_if_link.up = false;                 /* (the link comes up with vayu_net_start) */
	net_if_link.transmit = net_transmit;
	if (!hakios_net_attach(&net_if_link)) {
		net.log("vayu-wifi: W25r en0: ERROR the interface was not attached\n");
		return false;
	}
	net_if_attached = true;
	net.log("vayu-wifi: W25r en0: attached on the radio's address, link down (iOS can ask for the "
	    "channels and a scan now)\n");
	return true;
}

void
vayu_net_sta_attach(const uint8_t *mac)
{
	if (mac != NULL && net.mac[0] == 0) {
		memcpy(net.mac, mac, 6);
	}
	(void)net_if_make();
	if (!net.sta_attached) {
		sta_attach_now();               /* (hakios_sta_attach posts the POWER event itself) */
	}
}

static void
sta_attach_now(void)
{
	memset(&net_sta_ops, 0, sizeof(net_sta_ops));
	net_sta_ops.power = sta_power;
	net_sta_ops.scan = sta_scan;
	net_sta_ops.heard = sta_heard;
	net_sta_ops.join = sta_join;
	net_sta_ops.leave = sta_leave;
	net_sta_ops.state = sta_state;
	net_sta_ops.channels = sta_channels;
	memcpy(net_sta_ops.address, net.mac, 6);
	hakios_sta_attach(&net_sta_ops);
	net.sta_attached = true;
}

/* Called after the keys are in: the link comes up and the data path is open.  The interface has
 * been there since the MAC was known; a second join only fills the link's details in again. */
int
vayu_net_start(const uint8_t *mac, const uint8_t *bssid, const uint8_t *ssid, uint32_t ssid_len,
    uint32_t chan, int32_t rssi)
{
	if (mac != NULL) {
		memcpy(net.mac, mac, 6);
	}
	memcpy(net.bssid, bssid, 6);
	net.ssid_len = ssid_len > sizeof(net.ssid) ? (uint32_t)sizeof(net.ssid) : ssid_len;
	memcpy(net.ssid, ssid, net.ssid_len);
	net.chan = chan;
	net.rssi = rssi;

	if (!net_if_make()) {
		net.log("vayu-wifi: W25 S4 link: ERROR en0 not attached\n");
		return -1;
	}
	if (!net.sta_attached) {
		sta_attach_now();
	}
	net.started = true;
	net.protected = vayu_rsn_keyed();
	net.linked = true;
	hakios_net_link_state(true);
	net.log("vayu-wifi: W25 S4 link: OK en0 up, MAC xx:xx:xx:xx:%02x:%02x, 802.11 to xx:xx:xx:xx:%02x:%02x\n",
	    net.mac[4], net.mac[5], net.bssid[4], net.bssid[5]);
	/* (the join and link events are the caller's: a join the kernel made for itself is mode 1/2,
	 * one iOS asked for is answered by bsd/dev/hakios.sta.c) */
	net.link_ms = now_ms();
	net.dhcp_seen = 0;
	net.probe_stage = 0;
	net.fallback_bound = false;
	net.dhcp_state = DHCP_OFF;
	if (net.dhcp_mode == 1) {
		net.dhcp_state = DHCP_INIT;
		net.dhcp_tries = 0;
		read_random(&net.xid, sizeof(net.xid));
		net.next_send_ms = now_ms();
		net.log("vayu-wifi: W25 S5 dhcp: OK client on (xid %#x)\n", net.xid);
	} else if (net.dhcp_mode == 2) {
		net.fallback_armed = true;
		net.log("vayu-wifi: W25 S5 dhcp: OK fallback armed: iOS has 30 s, then the kernel asks\n");
	}
	return 0;
}

void
vayu_net_lease_drop(void)
{
	struct sockaddr_in dst, rtmask, gateway;
	struct ifreq ifr;
	socket_t so = NULL;
	uint32_t ip = ip4_host(net.lease_ip), gw = ip4_host(net.router);

	if ((net.fallback_bound || net.dhcp_mode == 1) && ip != 0) {
		if (gw != 0) {
			memset(&dst, 0, sizeof(dst));
			dst.sin_len = sizeof(dst);
			dst.sin_family = AF_INET;
			memset(&rtmask, 0, sizeof(rtmask));
			rtmask.sin_len = sizeof(rtmask);
			rtmask.sin_family = AF_INET;
			memset(&gateway, 0, sizeof(gateway));
			gateway.sin_len = sizeof(gateway);
			gateway.sin_family = AF_INET;
			gateway.sin_addr.s_addr = htonl(gw);
			(void)rtrequest(RTM_DELETE, (struct sockaddr *)(void *)&dst,
			    (struct sockaddr *)(void *)&gateway,
			    (struct sockaddr *)(void *)&rtmask, RTF_UP | RTF_GATEWAY | RTF_STATIC, NULL);
		}
		if (sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so) == 0) {
			struct sockaddr_in *sin;
			memset(&ifr, 0, sizeof(ifr));
			strlcpy(ifr.ifr_name, "en0", sizeof(ifr.ifr_name));
			sin = (struct sockaddr_in *)(void *)&ifr.ifr_addr;
			sin->sin_len = sizeof(*sin);
			sin->sin_family = AF_INET;
			sin->sin_addr.s_addr = htonl(ip);
			(void)sock_ioctl(so, SIOCDIFADDR, &ifr);
			sock_close(so);
			so = NULL;
		}
		memset(net.lease_ip, 0, sizeof(net.lease_ip));
		memset(net.router, 0, sizeof(net.router));
		net.log("vayu-wifi: f45_linkloss: dropped kernel lease on en0\n");
	}
	if (!net.f45_wifi_linkloss) {
		return;
	}
	/* F45-09: flush configd en0 default route & IPv4 even under vayu_wifi_dhcp=2 */
	{
		struct sockaddr_in d0, m0;
		struct rtentry *rt;
		memset(&d0, 0, sizeof(d0));
		d0.sin_len = sizeof(d0);
		d0.sin_family = AF_INET;
		memset(&m0, 0, sizeof(m0));
		m0.sin_len = sizeof(m0);
		m0.sin_family = AF_INET;
		rt = rtalloc1((struct sockaddr *)(void *)&d0, 0, 0);
		if (rt != NULL) {
			bool is_en0 = (rt->rt_ifp != NULL &&
			    strcmp(ifnet_name(rt->rt_ifp), "en") == 0 &&
			    ifnet_unit(rt->rt_ifp) == 0);
			rtfree(rt);
			if (is_en0) {
				(void)rtrequest(RTM_DELETE, (struct sockaddr *)(void *)&d0,
				    NULL, (struct sockaddr *)(void *)&m0, 0, NULL);
				net.log("vayu-wifi: f45_linkloss: flushed stale configd default route on en0\n");
			}
		}
	}
	if (sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so) == 0) {
		uint32_t flushed = 0;
		for (uint32_t pass = 0; pass < 8; pass++) {
			memset(&ifr, 0, sizeof(ifr));
			strlcpy(ifr.ifr_name, "en0", sizeof(ifr.ifr_name));
			if (sock_ioctl(so, SIOCGIFADDR, &ifr) != 0) {
				break;
			}
			if (sock_ioctl(so, SIOCDIFADDR, &ifr) != 0) {
				break;
			}
			flushed++;
		}
		if (flushed > 0) {
			net.log("vayu-wifi: f45_linkloss: flushed %u stale IPv4 addr(s) on en0\n", flushed);
		}
		sock_close(so);
	}
}

void
vayu_net_stop(void)
{
	if (net.linked) {
		net.linked = false;
		hakios_net_link_state(false);
		/* W25r: the link is gone (the access point showed us the door, another network is being
		 * joined, or the run is ending): iOS's Wi-Fi side is told, so that the status bar's Wi-Fi
		 * icon leaves "connected" when the link does. */
		if (wifi_a80211 != 0 && net.sta_attached) {
			hakios_apple80211_event(HAKIOS_STA_LINK, 0);
		}
	}
	/* a later join starts the lease afresh */
	net.dhcp_state = DHCP_OFF;
	net.dhcp_tries = 0;
	net.fallback_armed = false;
	net.fallback_said = false;
	net.fallback_bound = false;
	net.probe_stage = 0;
}

bool
vayu_net_a80211_join_done(void)
{
	return wifi_a80211 == 1;
}

bool
vayu_net_a80211_link(void)
{
	return wifi_a80211 != 0;
}

bool
vayu_net_linked(void)
{
	return net.linked;
}

/* ---- the 100 ms tick of the station loop -------------------------------------------------------- */

/*
 * The 8796 line asked hakios_net_has_ipv4(0) (bsd/dev/hakios.net.c); this tree's sys/hakios.net.h is Scion's and has
 * no such call, so the same question is asked of the interface KPI: en0's IPv4 addresses, not 0.0.0.0 and not
 * 169.254/16 (a link-local one is what a machine without DHCP ends up with, and would keep the fallback away).
 */
static bool
net_en0_has_ipv4(void)
{
	ifnet_t interface = NULL;
	ifaddr_t *addresses = NULL;
	struct sockaddr_in sin;
	uint32_t host;
	bool found = false;

	if (ifnet_find_by_name("en0", &interface) != 0) {
		return false;
	}
	if (ifnet_get_address_list_family(interface, &addresses, AF_INET) == 0 && addresses != NULL) {
		for (unsigned i = 0; addresses[i] != NULL && !found; i++) {
			if (ifaddr_address(addresses[i], (struct sockaddr *)(void *)&sin, sizeof(sin)) != 0 ||
			    sin.sin_family != AF_INET) {
				continue;
			}
			host = ntohl(sin.sin_addr.s_addr);
			found = host != 0 && (host & 0xffff0000U) != 0xa9fe0000U;
		}
		(void)ifnet_free_address_list(addresses);
	}
	(void)ifnet_release(interface);
	return found;
}

int
vayu_net_poll(void)
{
	uint64_t now = now_ms();

	vayu_net_tx_kick();                     /* W25p: in case completions are the slow side */

	/* W25o: the fallback (vayu_wifi_dhcp=2): give iOS's configd 30 s, then ask ourselves --
	 * but only if en0 really has no IPv4 address by then. */
	if (net.dhcp_mode == 2 && net.dhcp_state == DHCP_OFF && net.fallback_armed &&
	    now - net.link_ms >= 30000) {
		net.fallback_armed = false;
		if (net_en0_has_ipv4()) {
			if (!net.fallback_said) {
				net.fallback_said = true;
				net.log("vayu-wifi: W25 S5 dhcp: OK iOS has an IPv4 address on en0, no fallback\n");
			}
		} else {
			net.fallback_said = true;
			net.fallback_bound = true;
			net.dhcp_state = DHCP_INIT;
			net.dhcp_tries = 0;
			read_random(&net.xid, sizeof(net.xid));
			net.next_send_ms = now;
			net.log("vayu-wifi: W25 S5 dhcp: ERROR no IPv4 on en0 after 30 s, fallback client on (xid %#x)\n",
			    net.xid);
		}
	}
	if (!net.dhcp_on || net.dhcp_state == DHCP_OFF || net.dhcp_state == DHCP_FAILED) {
		return net.dhcp_state == DHCP_BOUND ? 0 : (net.dhcp_state == DHCP_FAILED ? -1 : 1);
	}
	now = now_ms();
	if (net.dhcp_state == DHCP_BOUND) {
		if (net.probe_stage < 3 && now >= net.next_send_ms) {
			if (net.probe_stage == 1) {
				if (net.arp_tries++ < 3) {
					(void)send_arp();
				} else {
					net.log("vayu-wifi: W25 S6 probe: ERROR no arp reply from the router\n");
				}
				net.next_send_ms = now + 1000;
			} else if (net.probe_stage == 2) {
				if (net.icmp_tries++ < 3) {
					(void)send_icmp();
				} else {
					net.log("vayu-wifi: W25 S6 probe: ERROR no icmp reply from the router\n");
				}
				net.next_send_ms = now + 1000;
			}
		}
		return net.probe_stage >= 3 ? 0 : 1;
	}
	if (now < net.next_send_ms) {
		return 1;
	}
	if (net.dhcp_state == DHCP_INIT) {
		if (net.dhcp_tries++ >= 5) {
			net.dhcp_state = DHCP_FAILED;
			net.log("vayu-wifi: W25 S5 dhcp: ERROR no offer in %u tries\n", net.dhcp_tries);
			return -1;
		}
		(void)dhcp_send(1);             /* DISCOVER */
		net.dhcp_state = DHCP_SELECTING;
		net.next_send_ms = now + 2000;
		return 1;
	}
	if (net.dhcp_state == DHCP_SELECTING) {
		if (net.dhcp_tries++ >= 5) {
			net.dhcp_state = DHCP_FAILED;
			net.log("vayu-wifi: W25 S5 dhcp: ERROR no offer in %u tries\n", net.dhcp_tries);
			return -1;
		}
		(void)dhcp_send(1);
		net.next_send_ms = now + 2000;
		return 1;
	}
	if (net.dhcp_state == DHCP_REQUESTING) {
		if (net.dhcp_tries++ >= 5) {
			net.dhcp_state = DHCP_FAILED;
			net.log("vayu-wifi: W25 S5 dhcp: ERROR no ack in %u tries\n", net.dhcp_tries);
			return -1;
		}
		(void)dhcp_send(3);             /* REQUEST */
		net.next_send_ms = now + 2000;
		return 1;
	}
	return 1;
}

static struct {
	bool attached, up;
	ifnet_t ifp;
	uint8_t lladdr[6];
	uint64_t tx_frames, tx_bytes, tx_drop, tx_full;
	uint64_t rx_frames, rx_bytes, rx_drop;
} apnet;

void
vayu_net_summary(void)
{
	net.log("vayu-wifi: W25 data: frames tx %u (%u bytes, %u dropped), rx %u (%u bytes, %u dropped); "
	    "queue %u queued/%u sent/%u dropped (depth %u); dhcp %s, probe %s\n", net.tx_frames,
	    net.tx_bytes, net.tx_drop, net.rx_frames, net.rx_bytes, net.rx_drop, tx_q_queued, tx_q_sent,
	    tx_q_drop, tx_q_count, net.dhcp_state == DHCP_BOUND ? "bound" : (net.dhcp_on ? "no lease" : "off"),
	    net.probe_stage >= 3 ? "ok" : "no");
	if (apnet.attached) {
		net.log("vayu-wifi: ap1: frames tx %llu (%llu bytes, %llu dropped), rx %llu (%llu bytes, %llu dropped)\n",
		    (unsigned long long)apnet.tx_frames, (unsigned long long)apnet.tx_bytes,
		    (unsigned long long)apnet.tx_drop, (unsigned long long)apnet.rx_frames,
		    (unsigned long long)apnet.rx_bytes, (unsigned long long)apnet.rx_drop);
	}
}

/* ================================================================================================
 * i27-12-port-wifi-softap: ap1, the SoftAP's interface (vdev 1).
 *
 * The same interface KPI en0 uses (bsd/dev/hakios.net.c), with three differences a hotspot needs and a
 * station does not: the interface is named ap1 (unit 1 of the "ap" family), its family is
 * IFNET_FAMILY_ETHERNET / IFNET_SUBFAMILY_WIFI *unconditionally* (configd and IO80211.framework both
 * ask), and its ioctl answers the Apple80211 requests of an ap1 interface -- the AP's own state, and
 * everything else through bsd/dev/hakios.apple80211.c.
 *
 * Nothing here is made until vayu_wifi_ap=1 (vayu_ap_reset() -> ap.on) has started the vdev.  The only
 * callers are vayu_net_ap_attach()/up()/down()/detach() from bsd/dev/vayu_wifi_ap.c, and
 * vayu_net_ap_rx_eth() from vayu_ap_rx_data(); with the argument off none of those runs and this whole
 * section is one static struct of zeros.
 * ============================================================================================== */

static LCK_GRP_DECLARE(apnet_lck_grp, "vayu-wifi-apnet");
static LCK_MTX_DECLARE(apnet_tx_lock, &apnet_lck_grp);

/* The same event en0's link raises (bsd/dev/hakios.net.c's net_link_event), for ap1. */
static void
ap_link_event(ifnet_t ifp, uint32_t code)
{
	_Alignas(struct kern_event_msg) char msg[sizeof(struct kern_event_msg) + sizeof(struct net_event_data)] = { 0 };
	struct kern_event_msg *hdr = (struct kern_event_msg *)msg;
	struct net_event_data *about = (struct net_event_data *)(hdr + 1);

	hdr->total_size = sizeof(msg);
	hdr->vendor_code = KEV_VENDOR_APPLE;
	hdr->kev_class = KEV_NETWORK_CLASS;
	hdr->kev_subclass = KEV_DL_SUBCLASS;
	hdr->event_code = code;
	about->if_family = ifnet_family(ifp);
	about->if_unit = ifnet_unit(ifp);
	strlcpy(about->if_name, ifnet_name(ifp), IFNAMSIZ);
	ifnet_event(ifp, hdr);
}

/* One Ethernet frame of the AP's, to the radio on vdev 1 (bsd/dev/vayu_wifi_ap.c's vayu_ap_tx_eth). */
static int
ap_send_eth(const uint8_t *eth, uint32_t len)
{
	if (!apnet.up || !vayu_ap_is_up()) {
		return -1;
	}
	return vayu_ap_tx_eth(eth, len);
}

static errno_t
ap_ifnet_output(ifnet_t ifp, mbuf_t m)
{
	static uint8_t eth[NET_TX_MAX];
	size_t len = mbuf_pkthdr_len(m);
	int rc = -1;

	if (len >= ETH_HLEN && len <= sizeof(eth) && apnet.up) {
		bpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);
		lck_mtx_lock(&apnet_tx_lock);
		if (mbuf_copydata(m, 0, len, eth) == 0) {
			rc = ap_send_eth(eth, (uint32_t)len);
			if (rc == -2 && net_tx_enqueue(eth, (uint32_t)len, VAYU_AP_VDEV)) {
				rc = 0;
				apnet.tx_full++;
			}
		}
		lck_mtx_unlock(&apnet_tx_lock);
	}
	if (rc == 0) {
		apnet.tx_frames++;
		apnet.tx_bytes += len;
		ifnet_stat_increment_out(ifp, 1, (uint32_t)len, 0);
	} else {
		apnet.tx_drop++;
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	mbuf_freem(m);
	return 0;
}

static errno_t
ap_ifnet_ioctl(ifnet_t ifp, u_long cmd, void *data)
{
	const int media[] = { IFM_IEEE80211 | IFM_AUTO };
	struct ifreq *ifr = data;
	struct ifmediareq *mr = data;
	user_addr_t list;
	errno_t error = 0;

	switch (cmd) {
	case SIOCSIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		break;
	case SIOCSIFFLAGS:
		ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
		break;
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64:
		list = cmd == SIOCGIFMEDIA64 ? ((struct ifmediareq64 *)mr)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)mr)->ifmu_ulist);
		mr->ifm_active = mr->ifm_current = media[0];
		mr->ifm_mask = 0;
		mr->ifm_status = IFM_AVALID | (apnet.up ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && mr->ifm_count > 0) {
			error = copyout(media, list, sizeof(media));
		}
		mr->ifm_count = 1;
		break;
	case SIOCGIFDEVMTU:
		ifr->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);
		ifr->ifr_devmtu.ifdm_max = ETHERMTU;
		ifr->ifr_devmtu.ifdm_min = IF_MINMTU;
		break;
	case SIOCSIFMTU:
		error = ifr->ifr_mtu > ETHERMTU || ifr->ifr_mtu < IF_MINMTU ? EINVAL : ifnet_set_mtu(ifp, ifr->ifr_mtu);
		break;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		break;                          /* the radio hands us everything anyway */
	default:
		/* what iOS's Wi-Fi side asks of ap1: bsd/dev/hakios.apple80211.c, on the same socket */
		error = hakios_apple80211_ioctl(cmd, data);
		break;
	}
	return error;
}

/* One Ethernet frame from the radio on vdev 1, to the stack (and to pf / bridge100). */
void
vayu_net_ap_rx_eth(const uint8_t *eth, uint32_t len, const uint8_t *sa, bool to_stack)
{
	struct ifnet_stat_increment_param stats = { .packets_in = 1, .bytes_in = (u_int32_t)len };
	unsigned int chunks = 1;
	mbuf_t m = NULL;
	char *header;

	(void)sa;
	if (!apnet.attached || !apnet.up || apnet.ifp == NULL || !to_stack || eth == NULL ||
	    len < ETHER_HDR_LEN || len > NET_TX_MAX) {
		apnet.rx_drop++;
		return;
	}
	if (mbuf_allocpacket(MBUF_DONTWAIT, len, &chunks, &m) != 0) {
		apnet.rx_drop++;
		return;
	}
	if (mbuf_copyback(m, 0, len, eth, MBUF_DONTWAIT) != 0) {
		mbuf_freem(m);
		apnet.rx_drop++;
		return;
	}
	header = mbuf_data(m);
	mbuf_pkthdr_setrcvif(m, apnet.ifp);
	mbuf_pkthdr_setheader(m, header);
	mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
	mbuf_setdata(m, header + ETHER_HDR_LEN, len - ETHER_HDR_LEN);
	bpf_tap_in(apnet.ifp, DLT_EN10MB, m, header, ETHER_HDR_LEN);
	apnet.rx_frames++;
	apnet.rx_bytes += len;
	(void)ifnet_input(apnet.ifp, m, &stats);
}

/* Made once, by vayu_ap_peers_up() (bsd/dev/vayu_wifi_ap.c:1802) after VDEV_UP was accepted. */
bool
vayu_net_ap_attach(const struct vayu_ap_cfg *cfg)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "hakios-ap1",
		.uniqueid_len = 10,
		.name = "ap",
		.unit = 1,
		.softc = &apnet,
		.family = IFNET_FAMILY_ETHERNET,
		.subfamily = IFNET_SUBFAMILY_WIFI,
		.type = IFT_ETHER,
		.output = ap_ifnet_output,
		.demux = ether_demux,
		.add_proto = ether_add_proto,
		.del_proto = ether_del_proto,
		.check_multi = ether_check_multi,
		.framer_extended = ether_frameout_extended,
		.ioctl = ap_ifnet_ioctl,
		.broadcast_addr = etherbroadcastaddr,
		.broadcast_len = ETHER_ADDR_LEN,
	};
	ifnet_t ifp = NULL;
	errno_t err;

	if (apnet.attached) {
		if (cfg != NULL && cfg->bssid != NULL) {
			memcpy(apnet.lladdr, cfg->bssid, 6);
			(void)ifnet_set_lladdr(apnet.ifp, apnet.lladdr, ETHER_ADDR_LEN);
		}
		return true;
	}
	if (cfg == NULL || cfg->bssid == NULL) {
		return false;
	}
	err = ifnet_allocate_extended(&init, &ifp);
	if (err != 0) {
		net.log("vayu-wifi: ap1: ERROR ifnet_allocate_extended %d\n", err);
		return false;
	}
	ifnet_set_capabilities_enabled(ifp, 0, -1);
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_baudrate(ifp, 100 * 1000 * 1000);
	ifnet_set_mtu(ifp, ETHERMTU);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_offload(ifp, 0);
	memcpy(apnet.lladdr, cfg->bssid, 6);
	ifnet_set_lladdr(ifp, apnet.lladdr, ETHER_ADDR_LEN);
	err = ifnet_attach(ifp, NULL);
	if (err != 0) {
		net.log("vayu-wifi: ap1: ERROR ifnet_attach %d\n", err);
		ifnet_release(ifp);
		return false;
	}
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	apnet.ifp = ifp;
	apnet.attached = true;
	net.log("vayu-wifi: ap1: attached (IFNET_SUBFAMILY_WIFI, BSSID xx:xx:xx:xx:%02x:%02x)\n",
	    apnet.lladdr[4], apnet.lladdr[5]);
	return true;
}

bool
vayu_net_ap_up(void)
{
	if (!apnet.attached || apnet.ifp == NULL) {
		return false;
	}
	ifnet_set_flags(apnet.ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	if (!apnet.up) {
		apnet.up = true;
		ap_link_event(apnet.ifp, KEV_DL_LINK_ON);
		net.log("vayu-wifi: ap1: link up\n");
	}
	return true;
}

void
vayu_net_ap_down(void)
{
	if (!apnet.attached || !apnet.up || apnet.ifp == NULL) {
		return;
	}
	apnet.up = false;
	ifnet_set_flags(apnet.ifp, 0, IFF_RUNNING);
	ap_link_event(apnet.ifp, KEV_DL_LINK_OFF);
	net.log("vayu-wifi: ap1: link down (tx %llu/%llu drop %llu; rx %llu/%llu drop %llu)\n",
	    (unsigned long long)apnet.tx_frames, (unsigned long long)apnet.tx_bytes,
	    (unsigned long long)apnet.tx_drop, (unsigned long long)apnet.rx_frames,
	    (unsigned long long)apnet.rx_bytes, (unsigned long long)apnet.rx_drop);
}

void
vayu_net_ap_detach(void)
{
	if (!apnet.attached) {
		return;
	}
	vayu_net_ap_down();
	if (apnet.ifp != NULL) {
		(void)ifnet_detach(apnet.ifp);
		ifnet_release(apnet.ifp);
		apnet.ifp = NULL;
	}
	apnet.attached = false;
}

/*
 * Diagnostic write-only passphrase and start/stop control (kern.ap_psk, kern.ap_ctl): what a run without
 * userland uses to bring the hotspot up.  Neither ever prints a secret -- ap_ctl's read side reports the
 * SSID's length and the last two octets of the BSSID only, as the rest of the Wi-Fi lines do.
 */
static char ap_ctl_psk[64];
static uint32_t ap_ctl_psk_len;

static int
ap_psk_sysctl SYSCTL_HANDLER_ARGS
{
	char buf[sizeof(ap_ctl_psk)];
	int err;

	(void)oidp;
	(void)arg1;
	(void)arg2;
	if (req->newptr == USER_ADDR_NULL) {
		return EPERM;
	}
	if (req->newlen == 0 || req->newlen >= sizeof(buf)) {
		return EINVAL;
	}
	err = SYSCTL_IN(req, buf, req->newlen);
	if (err != 0) {
		return err;
	}
	buf[req->newlen] = 0;
	ap_ctl_psk_len = (uint32_t)strlen(buf);
	memcpy(ap_ctl_psk, buf, ap_ctl_psk_len);
	memset_s(buf, sizeof(buf), 0, sizeof(buf));
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, ap_psk, CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_LOCKED,
    NULL, 0, ap_psk_sysctl, "A", "write-only SoftAP diagnostic passphrase");

static int
ap_ctl_sysctl SYSCTL_HANDLER_ARGS
{
	char buf[96];
	struct vayu_ap_status st;
	int err;

	(void)oidp;
	(void)arg1;
	(void)arg2;
	if (req->newptr == USER_ADDR_NULL) {
		vayu_ap_get_status(&st);
		snprintf(buf, sizeof(buf), "on=%u up=%u ch=%u clients=%u bssid=..%02x:%02x",
		    st.enabled ? 1 : 0, st.up ? 1 : 0, st.chan, st.client_count,
		    st.bssid[4], st.bssid[5]);
		return SYSCTL_OUT(req, buf, strlen(buf) + 1);
	}
	if (!vayu_ap_enabled() || req->newlen == 0 || req->newlen >= sizeof(buf)) {
		return EINVAL;
	}
	err = SYSCTL_IN(req, buf, req->newlen);
	if (err != 0) {
		return err;
	}
	buf[req->newlen] = 0;
	if (strncmp(buf, "stop", 4) == 0) {
		return vayu_ap_request_stop();
	}
	if (strncmp(buf, "start ", 6) == 0) {
		struct vayu_ap_start_req r;
		char *s = buf + 6, *sp = strchr(s, ' ');
		uint32_t slen, ch = 6;

		memset(&r, 0, sizeof(r));
		if (sp != NULL) {
			slen = (uint32_t)(sp - s);
			for (sp++; *sp >= '0' && *sp <= '9'; sp++) {
				ch = ch == 6 && sp == strchr(buf + 6, ' ') + 1 ? (uint32_t)(*sp - '0') : ch * 10 + (uint32_t)(*sp - '0');
			}
		} else {
			slen = (uint32_t)strlen(s);
		}
		if (slen == 0 || slen > VAYU_AP_SSID_MAX) {
			return EINVAL;
		}
		memcpy(r.ssid, s, slen);
		r.ssid_len = slen;
		r.channel = (ch >= 1 && ch <= 14) ? ch : 6;
		if (ap_ctl_psk_len >= 8 && ap_ctl_psk_len <= 63) {
			r.wpa2 = true;
			memcpy(r.passphrase, ap_ctl_psk, ap_ctl_psk_len);
			r.passphrase_len = ap_ctl_psk_len;
		}
		err = vayu_ap_request_start(&r);
		memset_s(&r, sizeof(r), 0, sizeof(r));
		return err;
	}
	return EINVAL;
}
SYSCTL_PROC(_kern, OID_AUTO, ap_ctl, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, ap_ctl_sysctl, "A", "SoftAP status and start/stop control");
