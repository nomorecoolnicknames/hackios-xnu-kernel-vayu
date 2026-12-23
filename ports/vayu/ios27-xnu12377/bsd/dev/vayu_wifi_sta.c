/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * Origin: rb-k33 wt/daily5-tree bsd/dev/vayu_wifi_sta.c (the 8796 line, iOS 16.5). Ported to xnu-12377:
 *  - kmem_alloc_contig() comes from <sys/vayu_dma_compat.h> (vm/vm_kern.h on 8796), same 8 arguments;
 *  - this tree's sys/hakios.sta.h is Scion's, a superset of the 8796 one (struct hakios_sta_quality,
 *    hakios_sta_console_scan(), the link_quality op); the station side fills its ops from a zeroed structure, so the new
 *    member is NULL and nothing else changes. The journal is set up only with vayu_wifi27=1 and vayu_wifi_join=.
 */
/*
 * W23a: open-system AUTH + ASSOC to the test AP (vayu_wifi_ssid) after the W22 scan
 * (boot-arg vayu_wifi_join=1, only with vayu_wifi_scan=1).  Ported from ios-flame
 * phone/wifi/radio.c (commit 745c4341): w_channel, w_vdev_start, w_vdev_simple,
 * w_peer, w_ps_off, w_mgmt_tx, w_ap_rates, w_mgmt_hdr, w_send_auth,
 * w_build_assoc_req, sta_mgmt_rx, sta_wmi_event, sta_poll (lines 1180-1884); MGMT_TX
 * and its completion event as Linux ath10k wmi-tlv.c / wmi-tlv.h
 * (wmi_tlv_mgmt_tx_cmd, WMI_TLV_MGMT_TX_COMPLETION_EVENTID 0x7006,
 * WMI_TLV_VDEV_STOPPED_EVENTID 0x5002).
 * Changes: synchronous and bounded; only a 5 GHz beacon with the SSID of vayu_wifi_ssid (and, with
 * vayu_wifi_bssid_tail=XX:XX, a BSSID ending in those two bytes) is a target (nothing is sent otherwise);
 * no PEER_ASSOC / VDEV_UP / EAPOL / keys: after "assoc status 0" the RX is counted
 * for 3 s, then DEAUTH (reason 3), PEER_DELETE, VDEV_STOP.  BSSIDs masked in the log.
 *
 * i16-06, boot-arg vayu_wifi_band24=1 (default 0: 5 GHz only, as the base): a network the kernel joins
 * may be on 2.4 GHz as well -- channels 1..13 of the scan's own table, and 14 where a beacon carries it
 * -- not only on 36..177.  The VDEV_START of such a join is 20 MHz on the 11G mode the channel field
 * already asked for.  At 0 a 2.4 GHz beacon of the target's name is refused exactly as before.
 * i16-06, boot-arg vayu_wifi_ht=1 (default 0: legacy rates, as the base): 802.11n/ac.  The association
 * request says what the radio can do -- an HT Capabilities element, and a VHT Capabilities element on
 * 5 GHz -- built from the access point's own elements, so a 20 MHz-only AP is asked for 20 MHz and the
 * MCS the AP has; PEER_ASSOC then carries the same capabilities, the HT MCS set and a VHT rate set
 * instead of the base's empty ones, and the vdev's channel is the width the AP's HT/VHT Operation
 * element describes (20, 40, or 80 MHz with its centre).  vayu_wifi_nss=1|2 says how many spatial
 * streams are declared (default 1: what the base declares; the WCN3990 has two chains).
 * i16-06, boot-arg vayu_wifi_roam_fix=1 (default 0: the base behaviour): roaming to another access
 * point of the same network.  A scan for the boot join keeps the strongest of the name instead of the
 * first heard; a join of the same name while linked keeps the cached PMK (it is per name) and sends
 * its PMKID in the association request; EAPOL-Key frames of another access point are not taken
 * (bsd/dev/vayu_wifi_rsn.c).  At 0 every one of these is as the base.
 * MIT License
 *
 * Copyright (c) 2026 dipa-studio (ios-flame)
 * Copyright (c) 2026 The Redwood Project (W23a adaptation)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <stddef.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <vm/memory_types.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_dma_compat.h>
#include <sys/vayu_wifi27.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/hakios.sta.h>
#include <sys/vayu_wifi_ap.h>
#include <sys/vayu_wifi_awdl.h>
#include <sys/vayu_wifi_htc_connect.h>
#include <sys/vayu_cell_net.h>
#include <sys/vayu_wifi_net.h>
#include <sys/vayu_wifi_rsn.h>
#include <sys/vayu_wifi_scan.h>
#include <sys/vayu_wifi_sta.h>
#include <sys/vayu_wifi_smmu.h>
#include <sys/vayu_display_power.h>
#include <sys/vayu_i27_outdoor_f45_logic.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
/* bsd/dev/vayu_wifi_net.c: vayu_wifi_keep_secs, the hold time of vayu_wifi_keep=1 (0 = no limit) */
extern uint32_t vayu_net_keep_secs(void);

#define EV_VDEV_START_RESP      0x5001U
#define EV_VDEV_STOPPED         0x5002U
#define EV_PEER_STA_KICKOUT     0x6001U
#define EV_MGMT_RX              0x7001U
#define EV_MGMT_TX_COMPL        0x7006U
#define EV_ROAM                 0xb001U
#define CMD_VDEV_START          0x5003U
#define CMD_VDEV_STOP           0x5006U
#define CMD_VDEV_UP             0x5005U
#define CMD_VDEV_DOWN           0x5007U
#define CMD_PEER_CREATE         0x6001U
#define CMD_PEER_SET_PARAM      0x6004U
#define CMD_PEER_ASSOC          0x6005U
#define CMD_PEER_DELETE         0x6002U
#define CMD_MGMT_TX_SEND        0x7008U
#define CMD_STA_PS_MODE         0x9001U
#define TAG_ARRAY_BYTE          0x11U
#define TAG_ARRAY_STRUCT        0x12U
/* W25f: the firmware's own numbering (ath10k wmi-tlv.h enum wmi_tlv_tag): ARRAY_UINT32=0x11,
 * ARRAY_BYTE=0x12, ARRAY_STRUCT=0x13.  The old 0x10/0x11/0x12 triples are what the scan and
 * mgmt paths already send (the firmware accepted them); the peer assoc below uses the real ones. */
#define TAG_ARRAY_BYTE_W25      0x11U   /* W25g: ath10k enum wmi_tlv_tag: ARRAY_UINT32 16, ARRAY_BYTE 17, ARRAY_STRUCT 18 (the scan path uses these) */
#define TAG_MGMT_RX_HDR         0x2cU
#define TAG_CHANNEL             0x50U
#define TAG_VDEV_START          0x58U
#define TAG_VDEV_UP             0x5cU
#define TAG_VDEV_STOP           0x5dU
#define TAG_VDEV_DOWN           0x5eU
#define TAG_PEER_SET_PARAM      0x64U
#define TAG_PEER_ASSOC          0x65U
#define TAG_VHT_RATE_SET        0x66U
#define TAG_PEER_CREATE         0x61U
#define TAG_PEER_DELETE         0x62U
#define TAG_STA_PS_MODE         0x6cU
#define TAG_MGMT_TX             0x1a6U
#define FC_ASSOC_REQ            0x00U
#define FC_ASSOC_RESP           0x10U
#define FC_REASSOC_RESP         0x30U
#define FC_BEACON               0x80U
#define FC_DISASSOC             0xa0U
#define FC_AUTH                 0xb0U
#define FC_DEAUTH               0xc0U
#define MGMT_TX_FRAME_MAX       64U     /* ath10k WMI_TLV_MGMT_TX_FRAME_MAX_LEN */
#define MGMT_SLOT               512U
#define MGMT_SLOTS              8U
#define MGMT_POOL_LIMIT         ((uint64_t)32 << 30)
#define CREDIT_WAIT_MS          1000U
#define START_WAIT_MS           1500U
#define REPLY_WAIT_MS           400U
#define TRIES                   4U
#define WINDOW_MS               3000U
#define PEER_FLAG_AUTH          0x1U
#define PEER_FLAG_NEED_PTK_4WAY 0x4U
#define RSN_WAIT_MS             8000U   /* the AP's 1/4 retries are ~1 s apart (W24) */
#define NET_WINDOW_MS           20000U  /* the link stays up this long for iOS/configd */
#define TX_LOG_MAX              16U
#define RX_LOG_MAX              8U
#define IE_MAX                  768U
/* The only AP the boot join may talk to: its SSID (vayu_wifi_ssid=; none, no boot join) and, if
 * vayu_wifi_bssid_tail=XX:XX is given, the last two bytes of its BSSID.  A network's name and its
 * router are the owner's, not the code's, so neither has a default. */
static char target_ssid[33];
static uint32_t target_ssid_len;
static uint8_t target_tail[2];
static bool target_tail_set;

/* ---- i16-06: the boot arguments of what may be joined and at what rate (each read in vayu_sta_reset) */
static bool roam_fix;                   /* vayu_wifi_roam_fix=1: another BSSID of the same network */
static bool wifi_linkloss_f45;          /* F45-09 (vayu_wifi_linkloss=1): strict BMISS/disconnect & flush */
static bool wifi_ps_f45;                /* F45-09 (vayu_wifi_ps=1 / vayu_i27_power_save=1): keep STA PS */
static uint64_t sta_last_heard_ms;
static bool sta_link_proven;
static bool band24;                     /* vayu_wifi_band24=1: 2.4 GHz channels 1..14 as well */
static bool ht_on;                      /* vayu_wifi_ht=1: 802.11n/ac elements, rates, channel width */
static uint32_t ht_nss = 1;             /* vayu_wifi_nss=1|2: the spatial streams declared */
#define NSS_MOST                2U
#define CHAN_24_LOW             1U
#define CHAN_24_HIGH            14U
#define CHAN_5_LOW              36U     /* what the base accepts: UNII-1 .. 5.9 GHz */
#define CHAN_5_HIGH             177U
#define IE_HT_CAP               45U     /* IEEE 802.11-2016 9.4.2.56 */
#define IE_HT_OPER              61U
#define IE_VHT_CAP              191U    /* IEEE 802.11-2016 9.4.2.158 */
#define IE_VHT_OPER             192U
#define HT_CAP_LEN              26U     /* cap info, A-MPDU, MCS set (16), ext caps, tx BF (4) */
#define VHT_CAP_LEN             12U     /* cap info, rx MCS map, tx MCS map */

enum { ST_IDLE, ST_START, ST_AUTH, ST_ASSOC, ST_WINDOW, ST_DONE };

uint32_t vayu_sta_mode;

static int (*tlog)(const char *format, ...) __printflike(1, 2);
/* W25r: the station's side of the boundary is up (the scan may use the WMI path): WMI events are
 * parsed even when the boot join is off, because iOS may ask for a scan or a join at any time. */
static bool sta_active;

/* ---- W25r: what iOS asks for, done by the thread that owns the WMI/HTT path -------------------
 *
 * The station boundary (bsd/dev/hakios.sta.c) calls the ops of bsd/dev/vayu_wifi_net.c from its
 * own thread; the WMI and HTT rings, however, may only be touched by the thread that is polling
 * them (the one in vayu_htcc_run()).  So a request is left here and this thread picks it up in
 * its loop, does it, and wakes the asker with the outcome.
 */
enum { STA_REQ_NONE, STA_REQ_SCAN, STA_REQ_JOIN, STA_REQ_LEAVE };

static LCK_GRP_DECLARE(sta_req_lck_grp, "vayu-wifi-sta-req");
static LCK_MTX_DECLARE(sta_req_lock, &sta_req_lck_grp);
static struct {
	bool service;                   /* the loop below is running */
	bool pending;                   /* a request is waiting for it */
	bool done;                      /* ... and this one has been answered */
	int kind;
	struct hakios_sta_scan scan;
	struct hakios_sta_join join;
	int result;
} req;
static struct {
	/* the beacon */
	bool have;
	uint8_t bssid[6];
	uint8_t ssid[32];               /* W25r: the name asked for (a boot target, or iOS's) */
	uint32_t ssid_len;
	uint32_t chan, beacons, mismatch;
	uint32_t width, center1;        /* i16-06: the channel the vdev is started on (MHz), when ht_on */
	int32_t rssi;
	uint16_t bintval, capab;
	uint32_t ie_len;
	uint8_t ie[IE_MAX];
	/* run */
	uint32_t state;
	const uint8_t *mac;
	bool start_resp, stopped, auth_reply, assoc_reply, ap_left;
	int32_t start_status;
	uint32_t auth_status, assoc_status, aid, assoc_cap, ap_reason, ap_fc;
	uint32_t desc, tx_compl, tx_logged, rx_logged;
	uint64_t mgmt_pa;
	vm_offset_t mgmt_va;
	/* window */
	uint32_t w_mgmt, w_beacons, w_other, w_htt_msgs, w_htt_msdus, w_kickout;
	uint8_t rsn_ie[40];             /* i16-06: 22 of the base, plus room for a PMKID (2 + 16) */
	bool rsn;
} st;

static uint32_t
rd16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t
rd32(const uint8_t *p)
{
	return rd16(p) | rd16(p + 2) << 16;
}

static uint8_t *
put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	return p + 2;
}

static uint8_t *
put32(uint8_t *p, uint32_t v)
{
	return put16(put16(p, v), v >> 16);
}

static uint8_t *
put64(uint8_t *p, uint64_t v)
{
	return put32(put32(p, (uint32_t)v), (uint32_t)(v >> 32));
}

static uint8_t *
put_tlv(uint8_t *p, uint32_t tag, uint32_t len)
{
	return put16(put16(p, len), tag);
}

static uint8_t *
put_mac(uint8_t *p, const uint8_t *mac)
{
	uint32_t i;

	for (i = 0; i < 8; i++) {
		p[i] = i < 6 ? mac[i] : 0;
	}
	return p + 8;
}

static void
zero(void *b, uint32_t n)
{
	uint8_t *p = b;

	while (n-- != 0) {
		*p++ = 0;
	}
}

static bool
same6(const uint8_t *a, const uint8_t *b)
{
	uint32_t i;

	for (i = 0; i < 6; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static const uint8_t *
find_ie(const uint8_t *ies, uint32_t len, uint8_t id)
{
	uint32_t o;

	for (o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2 + ies[o + 1]) {
		if (ies[o] == id) {
			return ies + o;
		}
	}
	return NULL;
}

/* "XX:XX" (hex, either case) -> two bytes */
static bool
parse_tail(const char *text, uint8_t out[2])
{
	uint32_t i, v[4];

	if (strlen(text) != 5 || text[2] != ':') {
		return false;
	}
	for (i = 0; i < 4; i++) {
		char c = text[i < 2 ? i : i + 1];

		v[i] = (c >= '0' && c <= '9') ? (uint32_t)(c - '0') :
		    ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') ? (uint32_t)((c | 0x20) - 'a' + 10) : 0xffU;
		if (v[i] == 0xffU) {
			return false;
		}
	}
	out[0] = (uint8_t)(v[0] << 4 | v[1]);
	out[1] = (uint8_t)(v[2] << 4 | v[3]);
	return true;
}

static uint64_t
sta_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

void
vayu_sta_note_tx_ok(void)
{
	if (wifi_linkloss_f45 && sta_active && st.state == ST_WINDOW) {
		sta_last_heard_ms = sta_now_ms();
		sta_link_proven = true;
	}
}

void
vayu_sta_note_rx_ok(void)
{
	if (wifi_linkloss_f45 && sta_active && st.state == ST_WINDOW) {
		sta_last_heard_ms = sta_now_ms();
		sta_link_proven = true;
	}
}

void
vayu_sta_reset(int (*log)(const char *format, ...))
{
	uint32_t mode = 0;
	char ssid[sizeof(target_ssid) + 1];
	char tail[8];

	target_ssid[0] = 0;
	target_ssid_len = 0;
	target_tail_set = false;
	zero(&st, (uint32_t)sizeof(st));
	tlog = log;
	vayu_sta_mode = 0;
	sta_active = tlog != NULL;
	if (tlog == NULL) {
		return;
	}
	/* (the data path's and the handshake's state is read even when the boot join is off: iOS may
	 * ask for a join, and en0 and the station must exist for it to ask) */
	vayu_rsn_reset(log);
	vayu_net_reset(log);
	/* i16-06: what may be joined and at what rate, each behind its own argument (all default 0) */
	{
		uint32_t ll = 0, pwr = 0, ps = 0;
		(void)PE_parse_boot_argn("vayu_wifi_linkloss", &ll, sizeof(ll));
		wifi_linkloss_f45 = (ll != 0);
		mode = wifi_linkloss_f45 ? 1U : 0U;
		PE_parse_boot_argn("vayu_wifi_roam_fix", &mode, sizeof(mode));
		roam_fix = mode != 0;
		(void)PE_parse_boot_argn("vayu_i27_power_save", &pwr, sizeof(pwr));
		ps = (pwr != 0) ? 1U : 0U;
		PE_parse_boot_argn("vayu_wifi_ps", &ps, sizeof(ps));
		wifi_ps_f45 = (ps != 0);
		sta_last_heard_ms = 0;
		sta_link_proven = false;
		if (wifi_linkloss_f45) {
			tlog("vayu-wifi: F45-09 vayu_wifi_linkloss=1: unicast TX liveness, BMISS 10/25, "
			    "WMI disconnect filter, IFF_RUNNING sync, en0 flush\n");
		}
		if (wifi_ps_f45) {
			tlog("vayu-wifi: F45-09 vayu_wifi_ps=1: keeping STA power-save enabled on join\n");
		}
	}
	if (roam_fix) {
		tlog("vayu-wifi: W25r roam_fix=1: a scan keeps the strongest BSSID of the name, a join of "
		    "the same name keeps the cached PMK and sends its PMKID, and only the new AP's EAPOL "
		    "is taken\n");
	}
	mode = 0;
	PE_parse_boot_argn("vayu_wifi_band24", &mode, sizeof(mode));
	band24 = mode != 0;
	if (band24) {
		tlog("vayu-wifi: W25r band24=1: a join may be on 2.4 GHz channels %u..%u as well, not only "
		    "%u..%u\n", CHAN_24_LOW, CHAN_24_HIGH, CHAN_5_LOW, CHAN_5_HIGH);
	}
	mode = 0;
	PE_parse_boot_argn("vayu_wifi_ht", &mode, sizeof(mode));
	ht_on = mode != 0;
	mode = ht_nss;
	if (PE_parse_boot_argn("vayu_wifi_nss", &mode, sizeof(mode))) {
		ht_nss = mode >= 1 && mode <= NSS_MOST ? mode : 1;
		if (ht_nss != mode) {
			tlog("vayu-wifi: W25r ht: vayu_wifi_nss=%u is not 1..%u; 1 stream\n", mode, NSS_MOST);
		}
	}
	if (ht_on) {
		tlog("vayu-wifi: W25r ht=1: 802.11n/ac: the association and PEER_ASSOC carry the AP's own HT/"
		    "VHT capabilities, %u spatial stream(s), and the vdev is as wide as the AP's operation "
		    "element says\n", ht_nss);
	}
	if (PE_parse_boot_arg_str("vayu_wifi_ssid", ssid, sizeof(ssid))) {
		uint32_t len = (uint32_t)strlen(ssid);

		if (len != 0 && len < sizeof(target_ssid)) {
			strlcpy(target_ssid, ssid, sizeof(target_ssid));
			target_ssid_len = len;
			tlog("vayu-wifi: w23: vayu_wifi_ssid='%s' (%u bytes) from the boot arguments\n",
			    target_ssid, target_ssid_len);
		} else {
			tlog("vayu-wifi: w23: vayu_wifi_ssid of %u bytes is not 1..%u; no SSID\n",
			    len, (uint32_t)sizeof(target_ssid) - 1);
		}
	}
	if (PE_parse_boot_arg_str("vayu_wifi_bssid_tail", tail, sizeof(tail))) {
		if (parse_tail(tail, target_tail)) {
			target_tail_set = true;
			tlog("vayu-wifi: w23: vayu_wifi_bssid_tail: only a BSSID ending in ..%02x:%02x\n",
			    target_tail[0], target_tail[1]);
		} else {
			tlog("vayu-wifi: w23: vayu_wifi_bssid_tail='%s' is not XX:XX; any BSSID of the SSID\n", tail);
		}
	}
	PE_parse_boot_argn("vayu_wifi_join", &mode, sizeof(mode));
	if (mode == 0) {
		return;
	}
	if (target_ssid_len == 0) {
		tlog("vayu-wifi: w23: vayu_wifi_join=%u without vayu_wifi_ssid: no boot join; joins iOS asks for "
		    "are served\n", mode);
		return;
	}
	vayu_sta_mode = (mode == 1 && vayu_scan_mode != 0) ? 1 : 0;
	tlog("vayu-wifi: w23: vayu_wifi_join=%u%s: auth + assoc to '%s' after the scan; with iOS asking, "
	    "any network it names\n", mode, vayu_sta_mode != 0 ? "" : " (unknown, off)", target_ssid);
}

/* ------------------------------------------------------------ RX */

/* The channel of a beacon that may be joined: the base's 5 GHz window, and with vayu_wifi_band24=1 the
 * 2.4 GHz channels the scan is made on as well (14 wherever a beacon carries it). */
static bool
chan_joinable(uint32_t chan)
{
	if (chan >= CHAN_5_LOW && chan <= CHAN_5_HIGH) {
		return true;
	}
	return band24 && chan >= CHAN_24_LOW && chan <= CHAN_24_HIGH;
}

/* beacon / probe response during the scan: keep the target's elements */
static void
capture(const uint8_t *f, uint32_t flen, uint32_t chan, int32_t rssi)
{
	const uint8_t *s, *ht;
	uint32_t i, n;

	if (flen < 36 || target_ssid_len == 0) {
		return;
	}
	s = find_ie(f + 36, flen - 36, 0);
	if (s == NULL || s[1] != target_ssid_len) {
		return;
	}
	for (i = 0; i < target_ssid_len; i++) {
		if (s[2 + i] != (uint8_t)target_ssid[i]) {
			return;
		}
	}
	ht = find_ie(f + 36, flen - 36, 61);
	if (ht != NULL && ht[1] >= 1) {
		chan = ht[2];           /* HT operation: primary channel */
	}
	if ((target_tail_set && (f[20] != target_tail[0] || f[21] != target_tail[1])) || !chan_joinable(chan)) {
		if (st.mismatch++ < 2) {
			tlog("vayu-wifi: w23: '%s' heard on ch %u bssid xx:xx:xx:xx:%02x:%02x: not the target "
			    "(want %s%s); ignored\n", target_ssid, chan, f[20], f[21],
			    band24 ? "2.4 GHz 1-14 or 5 GHz" : "5 GHz",
			    target_tail_set ? ", vayu_wifi_bssid_tail" : "");
		}
		return;
	}
	if (st.have && !same6(st.bssid, f + 16)) {
		/* the base takes the first matching BSSID only; vayu_wifi_roam_fix=1 takes the strongest of
		 * the name -- a roam is another BSSID of the same SSID, and the first heard is not always
		 * the one to be on */
		if (!roam_fix || rssi <= st.rssi) {
			return;
		}
		tlog("vayu-wifi: w23: another access point of the name is stronger (%d > %d); bssid "
		    "xx:xx:xx:xx:%02x:%02x is taken instead (roam_fix)\n", rssi, st.rssi, f[20], f[21]);
	}
	st.beacons++;
	if (st.have && rssi <= st.rssi) {
		return;
	}
	for (i = 0; i < 6; i++) {
		st.bssid[i] = f[16 + i];
	}
	st.chan = chan;
	st.ssid_len = target_ssid_len;
	for (i = 0; i < target_ssid_len; i++) {
		st.ssid[i] = (uint8_t)target_ssid[i];
	}
	st.rssi = rssi;
	st.bintval = (uint16_t)rd16(f + 32);
	st.capab = (uint16_t)rd16(f + 34);
	n = flen - 36 < IE_MAX ? flen - 36 : IE_MAX;
	for (i = 0; i < n; i++) {
		st.ie[i] = f[36 + i];
	}
	st.ie_len = n;
	st.have = true;
}

static void
frame_rx(const uint8_t *f, uint32_t flen)
{
	uint32_t fc = f[0] & 0xfcU;

	if (st.state == ST_WINDOW) {
		st.w_mgmt++;
		if (fc == FC_BEACON) {
			st.w_beacons++;
		} else {
			st.w_other++;
		}
	}
	if (fc != FC_BEACON && st.rx_logged < RX_LOG_MAX) {
		st.rx_logged++;
		tlog("vayu-wifi: w23: rx mgmt fc %#x len %u from the AP (state %u)\n", f[0], flen, st.state);
	}
	if (flen < 26 || (fc != FC_DEAUTH && fc != FC_DISASSOC && !same6(f + 4, st.mac))) {
		return;
	}
	if (fc == FC_AUTH && st.state == ST_AUTH && flen >= 30 && rd16(f + 26) == 2) {
		st.auth_status = rd16(f + 28);
		st.auth_reply = true;
		tlog("vayu-wifi: w23: auth status %u (alg %u seq 2)\n", st.auth_status, rd16(f + 24));
	} else if ((fc == FC_ASSOC_RESP || fc == FC_REASSOC_RESP) && st.state == ST_ASSOC && flen >= 30) {
		st.assoc_cap = rd16(f + 24);
		st.assoc_status = rd16(f + 26);
		st.aid = rd16(f + 28) & 0x3fffU;
		st.assoc_reply = true;
		tlog("vayu-wifi: w23: assoc status %u aid %u (cap %#x, %u bytes)\n", st.assoc_status, st.aid,
		    st.assoc_cap, flen);
	} else if ((fc == FC_DEAUTH || fc == FC_DISASSOC) && st.state != ST_IDLE) {
		st.ap_left = true;
		st.ap_fc = fc;
		st.ap_reason = rd16(f + 24);
		tlog("vayu-wifi: w23: the AP sent %s reason %u (state %u)\n",
		    fc == FC_DEAUTH ? "DEAUTH" : "DISASSOC", st.ap_reason, st.state);
	}
}

static void
mgmt_rx(const uint8_t *t, uint32_t len)
{
	const uint8_t *hdr = NULL, *f = NULL;
	uint32_t o, l, tag, flen = 0;

	for (o = 0; o + 4 <= len; o += 4 + l) {
		l = rd16(t + o);
		tag = rd16(t + o + 2);
		if (o + 4 + l > len) {
			break;
		}
		if (tag == TAG_MGMT_RX_HDR && l >= 24 && hdr == NULL) {
			hdr = t + o + 4;
		} else if (tag == TAG_ARRAY_BYTE && f == NULL) {
			f = t + o + 4;
			flen = l;
		}
	}
	if (hdr == NULL || f == NULL) {
		return;
	}
	if (rd32(hdr + 16) < flen) {
		flen = rd32(hdr + 16);
	}
	if (flen < 24 || (f[0] & 0x0cU) != 0) {
		return;
	}
	if (st.state == ST_IDLE) {
		if ((f[0] & 0xf0U) == 0x80U || (f[0] & 0xf0U) == 0x50U) {
			capture(f, flen, rd32(hdr), (int32_t)rd32(hdr + 4) - 95);
		}
		return;
	}
	if (st.have && same6(f + 10, st.bssid)) {
		frame_rx(f, flen);
	}
}

static uint32_t
first_tlv(const uint8_t *p, uint32_t len, uint32_t *v, uint32_t n)
{
	uint32_t l, i;

	if (len < 4) {
		return 0;
	}
	l = rd16(p);
	if (len < 4 + l) {
		return 0;
	}
	for (i = 0; i < n; i++) {
		v[i] = 4 * i + 4 <= l ? rd32(p + 4 + 4 * i) : 0;
	}
	return l;
}

void
vayu_sta_wmi_rx(uint32_t id, const uint8_t *p, uint32_t len)
{
	uint32_t v[5], l;

	if (!sta_active || tlog == NULL) {
		return;
	}
	switch (id) {
	case EV_MGMT_RX:
		mgmt_rx(p, len);
		break;
	case EV_VDEV_START_RESP:      /* {vdev, req, type, status} */
		l = first_tlv(p, len, v, 4);
		if (l >= 16 && st.state == ST_START) {
			st.start_status = (int32_t)v[3];
			st.start_resp = true;
		}
		tlog("vayu-wifi: w23: VDEV_START_RESP vdev %u req %u type %u status %d\n", v[0], v[1], v[2],
		    (int32_t)v[3]);
		break;
	case EV_VDEV_STOPPED:
		(void)first_tlv(p, len, v, 1);
		if (!wifi_linkloss_f45 || v[0] == 0U) {
			st.stopped = true;
		}
		if (wifi_linkloss_f45 && st.state == ST_WINDOW) {
			uint32_t dreason = 0;
			if (vayu_f45_wmi_event_is_sta_disconnect(EV_VDEV_STOPPED, v[0], 0, NULL, st.bssid, &dreason)) {
				st.ap_left = true;
				st.ap_reason = dreason;
			}
		}
		tlog("vayu-wifi: w23: VDEV_STOPPED vdev %u (state %u)\n", v[0], st.state);
		break;
	case EV_MGMT_TX_COMPL:        /* {desc_id, status, pdev_id, ppdu_id, ack_rssi} */
		(void)first_tlv(p, len, v, 5);
		st.tx_compl++;
		if (st.tx_logged < TX_LOG_MAX) {
			st.tx_logged++;
			tlog("vayu-wifi: w23: mgmt tx completion desc %u status %u (0 ok, 1 discard, 2 inspect, "
			    "3 no ack) ack_rssi %u\n", v[0], v[1], v[4]);
		}
		break;
	case 0x5003U: {               /* VDEV_INSTALL_KEY_COMPLETE: {vdev, key_idx, key_flags, status[, mac]} */
		uint32_t n = first_tlv(p, len, v, 4);

		if (n >= 16) {
			tlog("vayu-wifi: W25 wmi: install-key-complete v0 %u v1 %u v2 %u v3 %u (vdev, key idx, "
			    "flags, status as far as the layout is known)\n", v[0], v[1], v[2], v[3]);
		}
		break;
	}
	case EV_PEER_STA_KICKOUT: {
		const uint8_t *pmac = (len >= 10U && rd16(p) >= 6U) ? (p + 4) : NULL;
		uint32_t dreason = 0;
		st.w_kickout++;
		if (wifi_linkloss_f45 && st.state == ST_WINDOW &&
		    vayu_f45_wmi_event_is_sta_disconnect(EV_PEER_STA_KICKOUT, 0, 0, pmac, st.bssid, &dreason)) {
			st.ap_left = true;
			st.ap_reason = dreason;
		}
		tlog("vayu-wifi: w23: PEER_STA_KICKOUT (state %u%s)\n", st.state,
		    st.ap_left ? ", link lost" : "");
		break;
	}
	case EV_ROAM:
		l = first_tlv(p, len, v, 2);
		if (l >= 8) {
			uint32_t dreason = 0;
			tlog("vayu-wifi: w23: ROAM_EVENT vdev %u reason %u (state %u)\n", v[0], v[1], st.state);
			if (wifi_linkloss_f45 && st.state == ST_WINDOW &&
			    vayu_f45_wmi_event_is_sta_disconnect(EV_ROAM, v[0], v[1], NULL, st.bssid, &dreason)) {
				st.ap_left = true;
				st.ap_reason = dreason;
			}
		}
		break;
	default:
		break;
	}
}

void
vayu_sta_htt_rx(const uint8_t *p, uint32_t len)
{
	if (!sta_active || st.state != ST_WINDOW || len == 0) {
		return;
	}
	st.w_htt_msgs++;
	vayu_scan_note_htt(p, len);
	if (p[0] == 0x12U && len >= 8) {        /* RX_IN_ORD_PADDR_IND: msdu count at +6 */
		st.w_htt_msdus += rd16(p + 6);
	}
}

/* ------------------------------------------------------------ TX */

static int
wmi_cmd(const struct vayu_scan_ops *o, uint8_t *m, uint32_t cmd, uint32_t len)
{
	(void)put32(m, cmd);
	return o->wmi_send(m, len, CREDIT_WAIT_MS);
}

/* one page below 32 GiB, identity-mapped in the WLAN SMMU context (as the W22b HTT pool) */
static bool
mgmt_pool(const struct vayu_scan_ops *o)
{
	vm_offset_t kva = 0;
	kern_return_t kr;
	uint64_t pa;

	if (st.mgmt_va != 0) {
		return true;            /* W25r: the page outlives a join; a second one would only leak */
	}
	kr = kmem_alloc_contig(kernel_map, &kva, PAGE_SIZE, PAGE_MASK,
	    (ppnum_t)((MGMT_POOL_LIMIT >> PAGE_SHIFT) - 1), 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS || kva == 0) {
		o->log("vayu-wifi: w23: mgmt pool: no page below 32 GiB (%d)\n", kr);
		return false;
	}
	FlushPoC_DcacheRegion(kva, PAGE_SIZE);
	__asm__ volatile("dsb sy" ::: "memory");
	pa = kvtophys(kva) & ~((uint64_t)PAGE_MASK);
	if (pa == 0 || pa + PAGE_SIZE > MGMT_POOL_LIMIT ||
	    !vayu_wifi_smmu_map_dma(pa, PAGE_SIZE, "w23 mgmt") ||
	    !vayu_wifi_smmu_check_range(pa, PAGE_SIZE, "w23 mgmt")) {
		o->log("vayu-wifi: w23: mgmt pool PA %#llx unusable; kept, not used\n", (unsigned long long)pa);
		return false;
	}
	st.mgmt_va = ml_io_map_unmappable((vm_offset_t)pa, PAGE_SIZE, VM_WIMG_WCOMB);
	if (st.mgmt_va == 0) {
		o->log("vayu-wifi: w23: mgmt pool PA %#llx: cannot map non-cacheable\n", (unsigned long long)pa);
		return false;
	}
	st.mgmt_pa = pa;
	o->log("vayu-wifi: w23: mgmt pool PA %#llx (%u slots x %u bytes)\n", (unsigned long long)pa,
	    MGMT_SLOTS, MGMT_SLOT);
	return true;
}

/* flame w_mgmt_tx: frame in DMA memory, first 64 bytes inline, WMI MGMT_TX_SEND on vdev 0 */
static int
mgmt_tx(const struct vayu_scan_ops *o, const uint8_t *f, uint32_t len, const char *what)
{
	static uint8_t m[4 + 4 + 28 + 4 + MGMT_TX_FRAME_MAX];
	uint32_t buf = ((len < MGMT_TX_FRAME_MAX ? len : MGMT_TX_FRAME_MAX) + 3) & ~3U, i, slot;
	volatile uint8_t *d;
	uint8_t *p;
	int rc;

	if (st.mgmt_va == 0 || len < 24 || len > MGMT_SLOT - 4 || !same6(f + 4, st.bssid)) {
		/* W26: say why, not just -1: a silent refusal here looked exactly like "the AP did not
		 * answer the auth" in the log (d12b: "ERROR auth none status 0"). */
		o->log("vayu-wifi: w23: mgmt tx %s NOT sent: %s (%u bytes)\n", what,
		    st.mgmt_va == 0 ? "no mgmt pool" : !same6(f + 4, st.bssid) ? "addr1 is not the AP" :
		    "length", len);
		return -1;
	}
	st.desc++;
	slot = st.desc % MGMT_SLOTS;
	d = (volatile uint8_t *)(st.mgmt_va + slot * MGMT_SLOT);
	for (i = 0; i < MGMT_SLOT; i++) {
		d[i] = i < len ? f[i] : 0;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	zero(m, sizeof(m));
	p = put_tlv(m + 4, TAG_MGMT_TX, 28);
	p = put32(p, 0);                /* vdev */
	p = put32(p, st.desc);
	p = put32(p, 0);                /* chanfreq: the vdev's */
	p = put64(p, st.mgmt_pa + slot * MGMT_SLOT);
	p = put32(p, len);
	p = put32(p, buf);
	p = put_tlv(p, TAG_ARRAY_BYTE, buf);
	for (i = 0; i < buf; i++) {
		p[i] = i < len ? f[i] : 0;
	}
	rc = wmi_cmd(o, m, CMD_MGMT_TX_SEND, 4 + 4 + 28 + 4 + buf);
	o->log("vayu-wifi: w23: mgmt tx %s desc %u %u bytes to xx:xx:xx:xx:%02x:%02x: %s\n", what, st.desc,
	    len, st.bssid[4], st.bssid[5], rc != 0 ? "FAILED" : "queued");
	return rc;
}

static uint8_t *
mgmt_hdr(uint8_t *f, uint8_t fc)
{
	uint32_t i;

	zero(f, 24);
	f[0] = fc;
	for (i = 0; i < 6; i++) {
		f[4 + i] = st.bssid[i];
		f[10 + i] = st.mac[i];
		f[16 + i] = st.bssid[i];
	}
	return f + 24;
}

static int
send_auth(const struct vayu_scan_ops *o)
{
	uint8_t f[30], *b = mgmt_hdr(f, FC_AUTH);

	zero(b, 6);
	b[2] = 1;                       /* open system, transaction 1 */
	return mgmt_tx(o, f, sizeof(f), "AUTH");
}

static int
send_deauth(const struct vayu_scan_ops *o)
{
	uint8_t f[26], *b = mgmt_hdr(f, FC_DEAUTH);

	(void)put16(b, 3);              /* reason 3: deauthenticated because sending STA is leaving */
	return mgmt_tx(o, f, sizeof(f), "DEAUTH reason 3");
}

static uint32_t
ap_rates(uint8_t *out)
{
	static const uint8_t ids[2] = { 1, 50 };
	uint32_t n = 0, k, i;

	for (k = 0; k < 2; k++) {
		const uint8_t *ie = find_ie(st.ie, st.ie_len, ids[k]);

		for (i = 0; ie != NULL && i < ie[1] && n < 16; i++) {
			out[n++] = ie[2 + i];
		}
	}
	return n;
}

/*
 * i16-06 (vayu_wifi_ht=1): 802.11n/ac, from the access point's own elements.
 *
 * The AP is the one that knows which channels its block covers and which MCS it runs, so every value
 * here is read from the beacon the join is made on: the HT Capabilities element says whether LDPC, a
 * short GI and a 40 MHz channel are there, the HT Operation element where the 40 MHz block sits, and
 * the VHT Operation element where the 80 MHz one does.  Nothing is assumed about the AP.
 */

/* The channel of a frequency, the way the rest of the file counts them. */
static uint32_t
chan_of_freq(uint32_t freq)
{
	if (freq < 2484U) {
		return (freq - 2407U) / 5U;
	}
	return freq == 2484U ? 14U : (freq - 5000U) / 5U;
}

/* The frequency of a channel (the scan's and the beacon's numbering). */
static uint32_t
chan_freq(uint32_t chan)
{
	if (chan <= 13U) {
		return 2407U + chan * 5U;
	}
	return chan == 14U ? 2484U : 5000U + chan * 5U;
}

/*
 * The channel to start the vdev on: the AP's, as wide as its HT/VHT Operation element says it runs,
 * with the centre of a 40 MHz block (the primary +- 10 MHz) or an 80 MHz one (the element's own seg0).
 * 2.4 GHz stays at 20 MHz: an HT40 block there covers three of the thirteen channels the scan is made
 * on, and the regulatory rules of the country are not this file's to overrule.  st.width and
 * st.center1 are the answer, and both the association request and PEER_ASSOC read them.
 */
static void
chan_plan(void)
{
	const uint8_t *hto = find_ie(st.ie, st.ie_len, IE_HT_OPER);
	const uint8_t *vhto = find_ie(st.ie, st.ie_len, IE_VHT_OPER);
	uint32_t freq = chan_freq(st.chan), sec = 0, wide40 = 0;

	st.width = freq < 4000U ? 20U : 40U;    /* the base's widths, and the answer without the flag */
	st.center1 = freq;
	if (!ht_on) {
		return;
	}
	st.width = 20U;
	if (hto != NULL && hto[1] >= 6) {
		/* element 61: the primary channel at +2, then the HT Operation Information, whose bits 0-1
		 * are the secondary channel offset (1 above, 3 below) and bit 2 the STA channel width */
		sec = hto[3] & 0x03U;
		wide40 = (hto[3] >> 2) & 0x01U;
	}
	if (freq >= 4000U && vhto != NULL && vhto[1] >= 5 && vhto[2] == 1U && vhto[3] != 0) {
		uint32_t center = 5000U + vhto[3] * 5U;

		if (center >= 5000U && center <= 5900U && chan_joinable(chan_of_freq(center))) {
			st.width = 80U;
			st.center1 = center;
			return;
		}
	}
	if (freq >= 4000U && wide40 != 0 && (sec == 1U || sec == 3U)) {
		uint32_t center = sec == 1U ? freq + 10U : freq - 10U;

		if (center >= 5000U && center <= 5900U && chan_joinable(chan_of_freq(center))) {
			st.width = 40U;
			st.center1 = center;
		}
	}
}

/* The HT Capabilities Info the association request and PEER_ASSOC carry: what the AP has, and a power
 * save of "disabled" (the station's own PS mode is off, see ps_off()). */
static uint32_t
ht_cap_info(void)
{
	const uint8_t *ie = find_ie(st.ie, st.ie_len, IE_HT_CAP);
	uint32_t ap, info = 0x000cU;            /* SM power save: disabled (bits 2-3) */

	if (ie == NULL || ie[1] < HT_CAP_LEN) {
		return 0;
	}
	ap = rd16(ie + 2);
	if ((ap & 0x0001U) != 0) {              /* LDPC coding */
		info |= 0x0001U;
	}
	if ((ap & 0x0002U) != 0 && st.width >= 40U) {   /* 20/40 MHz: only when the vdev is that wide */
		info |= 0x0002U;
	}
	if ((ap & 0x0020U) != 0) {              /* short GI for 20 MHz */
		info |= 0x0020U;
	}
	if ((ap & 0x0040U) != 0 && st.width >= 40U) {   /* short GI for 40 MHz */
		info |= 0x0040U;
	}
	return info;
}

/* The AP's A-MPDU Parameters byte: its exponent and the minimum MPDU start spacing it asks of us. */
static uint32_t
ht_ampdu(const uint8_t **ie_out)
{
	const uint8_t *ie = find_ie(st.ie, st.ie_len, IE_HT_CAP);

	if (ie == NULL || ie[1] < HT_CAP_LEN) {
		return 0;
	}
	if (ie_out != NULL) {
		*ie_out = ie;
	}
	return ie[4];
}

/* The VHT-MCS map, IEEE 802.11-2016 9.4.2.158.3: two bits a spatial stream, 2 = MCS 0-9, 3 = none. */
static uint16_t
vht_mcs_map(void)
{
	uint16_t map = 0;
	uint32_t s;

	for (s = 0; s < 8; s++) {
		map = (uint16_t)(map | (uint16_t)((s < ht_nss ? 2U : 3U) << (2 * s)));
	}
	return map;
}

/* The VHT Capabilities Info: the AP's maximum A-MPDU length, LDPC and short GI for 80 MHz, and nothing
 * of beamforming (which this station does not do). */
static uint32_t
vht_cap_info(void)
{
	const uint8_t *ie = find_ie(st.ie, st.ie_len, IE_VHT_CAP);
	uint32_t ap, info;

	if (ie == NULL || ie[1] < VHT_CAP_LEN) {
		return 0;
	}
	ap = rd32(ie + 2);
	info = ap & 0x00000003U;                        /* maximum MPDU length */
	if ((ap & 0x00000010U) != 0) {                  /* Rx LDPC */
		info |= 0x00000010U;
	}
	if ((ap & 0x00000020U) != 0 && st.width >= 80U) {       /* short GI for 80 MHz */
		info |= 0x00000020U;
	}
	info |= ((ap >> 23) & 0x07U) << 23;             /* maximum A-MPDU length exponent */
	return info;
}

/* The HT Capabilities element of the association request (26 bytes), or the same pointer when the AP
 * has none -- a station does not ask for an HT association with an AP that does not run HT. */
static uint8_t *
ht_cap_ie(uint8_t *p)
{
	const uint8_t *ap_ie = NULL;
	uint32_t ampdu, i;

	if (!ht_on) {
		return p;
	}
	ampdu = ht_ampdu(&ap_ie);
	if (ap_ie == NULL) {
		return p;
	}
	*p++ = IE_HT_CAP;
	*p++ = HT_CAP_LEN;
	p = put16(p, ht_cap_info());
	*p++ = (uint8_t)ampdu;
	*p++ = 0xff;                            /* Rx MCS 0-7 */
	*p++ = ht_nss >= 2 ? 0xff : 0x00;       /* Rx MCS 8-15, one byte a stream */
	for (i = 0; i < 14; i++) {
		*p++ = 0;                       /* the rest of the 16: MCS 16-76, highest rate, no unequal Tx */
	}
	for (i = 0; i < 7; i++) {
		*p++ = 0;                       /* ext caps (2), tx beamforming (4), ASEL (1): none of them */
	}
	return p;
}

/* The VHT Capabilities element of the association request (12 bytes) on 5 GHz, or the pointer. */
static uint8_t *
vht_cap_ie(uint8_t *p)
{
	const uint8_t *ie = find_ie(st.ie, st.ie_len, IE_VHT_CAP);
	uint16_t map;

	if (!ht_on || st.chan < CHAN_5_LOW || st.chan > CHAN_5_HIGH || ie == NULL || ie[1] < VHT_CAP_LEN) {
		return p;
	}
	map = vht_mcs_map();
	*p++ = IE_VHT_CAP;
	*p++ = VHT_CAP_LEN;
	p = put32(p, vht_cap_info());
	p = put16(p, map);                      /* Rx MCS map */
	p = put16(p, 0);                        /* Rx highest supported long GI rate: not restricted */
	p = put16(p, map);                      /* Tx MCS map */
	p = put16(p, 0);                        /* Tx highest supported long GI rate */
	return p;
}

static uint32_t
build_assoc(uint8_t *f)
{
	uint8_t *p = mgmt_hdr(f, FC_ASSOC_REQ), rates[16];
	uint32_t n = ap_rates(rates), cap = 0x0001U | 0x0020U | 0x0400U, k;

	if (st.rsn) {
		cap |= 0x0010U;
	}
	p = put16(p, cap);
	p = put16(p, 10);               /* listen interval */
	*p++ = 0;
	*p++ = (uint8_t)st.ssid_len;
	for (k = 0; k < st.ssid_len; k++) {
		*p++ = st.ssid[k];
	}
	*p++ = 1;
	*p++ = (uint8_t)(n < 8 ? n : 8);
	for (k = 0; k < n && k < 8; k++) {
		*p++ = rates[k];
	}
	if (n > 8) {
		*p++ = 50;
		*p++ = (uint8_t)(n - 8);
		for (k = 8; k < n; k++) {
			*p++ = rates[k];
		}
	}
	if (st.rsn) {
		/* the IE's own length byte says how much of st.rsn_ie is real (i16-06: a PMKID may extend
		 * it past the base's 20); at vayu_wifi_roam_fix=0 that is the whole 22 as before */
		uint32_t rn = 2U + st.rsn_ie[1];

		if (rn > sizeof(st.rsn_ie)) {
			rn = sizeof(st.rsn_ie);
		}
		for (k = 0; k < rn; k++) {
			*p++ = st.rsn_ie[k];
		}
	}
	p = ht_cap_ie(p);               /* i16-06: nothing of this at vayu_wifi_ht=0 */
	p = vht_cap_ie(p);
	return (uint32_t)(p - f);
}

/* ------------------------------------------------------------ RSN */

static void
cat(char *b, uint32_t cap, const char *s)
{
	uint32_t n = 0;

	while (n < cap - 1 && b[n] != 0) {
		n++;
	}
	if (n != 0 && n < cap - 1) {
		b[n++] = ',';
	}
	while (n < cap - 1 && *s != 0) {
		b[n++] = *s++;
	}
	b[n] = 0;
}

static const char *
cipher_name(const uint8_t *s)
{
	static const char *const n[] = { "USE-GROUP", "WEP40", "TKIP", "RSV3", "CCMP", "WEP104", "BIP-CMAC",
		                         "NO-GROUP", "GCMP", "GCMP256", "CCMP256", "BIP-GMAC", "BIP-GMAC256",
		                         "BIP-CMAC256" };

	if (s[0] != 0x00 || s[1] != 0x0f || s[2] != 0xac) {
		return "vendor";
	}
	return s[3] < sizeof(n) / sizeof(n[0]) ? n[s[3]] : "other";
}

static const char *
akm_name(const uint8_t *s)
{
	if (s[0] != 0x00 || s[1] != 0x0f || s[2] != 0xac) {
		return "vendor";
	}
	switch (s[3]) {
	case 1: return "8021X";
	case 2: return "PSK";
	case 3: return "FT-8021X";
	case 4: return "FT-PSK";
	case 5: return "8021X-SHA256";
	case 6: return "PSK-SHA256";
	case 8: return "SAE";
	case 9: return "FT-SAE";
	case 18: return "OWE";
	case 24: return "SAE-EXT";
	default: return "other";
	}
}

/* 0 = go (PSK + CCMP or open), -1 = stop */
static int
rsn_parse(const struct vayu_scan_ops *o)
{
	const uint8_t *ie = find_ie(st.ie, st.ie_len, 48), *b, *e;
	char akm[64], pw[48];
	uint32_t i, np, na, caps = 0, our_caps;
	bool psk = false, sae = false, ccmp = false;
	uint8_t group = 4, *q;

	if (ie == NULL) {
		if ((st.capab & 0x10U) != 0) {
			o->log("vayu-wifi: w23: privacy without a supported RSN IE (WEP or WPA1): stop\n");
			return -1;
		}
		o->log("vayu-wifi: w23: rsn none (privacy %u): open system, no RSN IE in the assoc request\n",
		    (st.capab & 0x10U) != 0 ? 1 : 0);
		st.rsn = false;
		return 0;
	}
	b = ie + 2;
	e = b + ie[1];
	akm[0] = pw[0] = 0;
	if (b + 2 + 4 + 2 > e || rd16(b) != 1) {
		o->log("vayu-wifi: w23: rsn ie len %u version %u: malformed, stop\n", ie[1],
		    b + 2 <= e ? rd16(b) : 0);
		return -1;
	}
	group = b[5];
	b += 2 + 4;
	np = rd16(b);
	b += 2;
	for (i = 0; i < np && b + 4 <= e; i++, b += 4) {
		cat(pw, sizeof(pw), cipher_name(b));
		if (b[0] == 0x00 && b[1] == 0x0f && b[2] == 0xac && b[3] == 4) {
			ccmp = true;
		}
	}
	na = b + 2 <= e ? rd16(b) : 0;
	b += 2;
	for (i = 0; i < na && b + 4 <= e; i++, b += 4) {
		cat(akm, sizeof(akm), akm_name(b));
		if (b[0] == 0x00 && b[1] == 0x0f && b[2] == 0xac) {
			psk |= b[3] == 2;
			sae |= b[3] == 8 || b[3] == 9 || b[3] == 24;
		}
	}
	if (b + 2 <= e) {
		caps = rd16(b);
	}
	o->log("vayu-wifi: w23: rsn akm %s pairwise %s group %s caps %#06x (mfpc %u mfpr %u)\n",
	    akm[0] != 0 ? akm : "-", pw[0] != 0 ? pw : "-", cipher_name(ie + 2 + 2), caps,
	    (caps >> 7) & 1U, (caps >> 6) & 1U);
	if (!psk && sae) {
		o->log("vayu-wifi: w23: WPA3-only, stop\n");
		return -1;
	}
	if (!psk || !ccmp) {
		o->log("vayu-wifi: w23: no WPA2-PSK/CCMP (psk %u ccmp %u), stop\n", psk ? 1 : 0, ccmp ? 1 : 0);
		return -1;
	}
	/* flame w_join_begin: RSN v1, the AP's group cipher, pairwise CCMP, AKM PSK; MFP only if required */
	our_caps = (caps & 0x40U) != 0 ? 0xc0U : 0;
	q = st.rsn_ie;
	*q++ = 48;
	*q++ = 20;
	q = put16(q, 1);
	*q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = group;
	q = put16(q, 1);
	*q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = 4;
	q = put16(q, 1);
	*q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = 2;
	(void)put16(q, our_caps);
	q += 2;
	{
		uint8_t pmkid[16];

		/* i16-06 (vayu_wifi_roam_fix=1): the PMKID of the cached PMK for this access point goes
		 * after the capabilities (IEEE 802.11i RSN IE order); it names the PMK the AP may have
		 * cached from an earlier association.  Without the flag the IE stays 20 bytes, as base. */
		if (vayu_rsn_pmkid(st.bssid, st.mac, pmkid)) {
			q = put16(q, 1);
			memcpy(q, pmkid, sizeof(pmkid));
			q += sizeof(pmkid);
			memset(pmkid, 0, sizeof(pmkid));
			st.rsn_ie[1] = (uint8_t)(q - st.rsn_ie - 2U);
		}
	}
	st.rsn = true;
	o->log("vayu-wifi: w23: assoc rsn: group %s pairwise CCMP akm PSK caps %#06x%s\n",
	    cipher_name(st.rsn_ie + 4), our_caps, st.rsn_ie[1] > 20U ? " pmkid sent (roam_fix)" : "");
	return 0;
}

/* ------------------------------------------------------------ the join */

static bool
start_done(void)
{
	return st.start_resp;
}

static bool
auth_done(void)
{
	return st.auth_reply || st.ap_left;
}

static bool
assoc_done(void)
{
	return st.assoc_reply || st.ap_left;
}

static bool
stop_done(void)
{
	return st.stopped;
}

static uint32_t
join_freq(void)
{
	return chan_freq(st.chan);
}

static int
vdev_start(const struct vayu_scan_ops *o)
{
	static uint8_t m[4 + 4 + 72 + 4 + 24 + 4];
	const uint8_t *tim = find_ie(st.ie, st.ie_len, 5);
	uint32_t bcn = st.bintval != 0 ? st.bintval : 100, dtim = 1;
	uint32_t freq = join_freq(), mode = freq < 4000U ? 1U : 0U;
	uint32_t width = ht_on && st.width != 0 ? st.width : (freq < 4000U ? 20U : 40U);
	uint32_t center1 = ht_on && st.width != 0 ? st.center1 : freq;
	uint8_t *p, *c;

	if (tim != NULL && tim[1] >= 2 && tim[3] != 0) {
		dtim = tim[3];
	}
	zero(m, sizeof(m));
	p = put_tlv(m + 4, TAG_VDEV_START, 72);
	p = put32(p, 0);                /* vdev */
	p = put32(p, 0);                /* requestor */
	p = put32(p, bcn);
	p = put32(p, dtim);
	p = put32(p, 0);                /* flags */
	p += 36 + 16;                   /* ssid (empty for a station), tx rate/power, noa, hw ack */
	c = put_tlv(p, TAG_CHANNEL, 24);        /* flame w_channel: no passive/DFS flag (STA); 11G on 2.4 GHz */
	c = put32(c, freq);
	c = put32(c, center1);                  /* i16-06: the centre of the 40/80 MHz block */
	c = put32(c, 0);
	c = put32(c, mode);
	c = put32(c, (width << 8) | (width << 16));
	c = put32(c, width << 8);
	p = put_tlv(c, TAG_ARRAY_STRUCT, 0);
	o->log("vayu-wifi: w23: VDEV_START vdev 0 ch %u bcn %u dtim %u, %u MHz%s\n", st.chan, bcn, dtim,
	    width, center1 != freq ? " with a centre channel" : "");
	return wmi_cmd(o, m, CMD_VDEV_START, (uint32_t)(p - m));
}

static int
vdev_simple(const struct vayu_scan_ops *o, uint32_t cmd, uint32_t tag)
{
	uint8_t m[12], *p = put_tlv(m + 4, tag, 4);

	(void)put32(p, 0);
	return wmi_cmd(o, m, cmd, sizeof(m));
}


/* W25: PEER_ASSOC with the RSN IE and the 4-way flag (ath10k wmi-tlv, flame radio.c w_peer_assoc) */
static int
peer_assoc(const struct vayu_scan_ops *o, uint32_t caps)
{
	uint8_t m[240], rates[16], ht_rates[4];
	uint32_t n = ap_rates(rates), rl = ((n < 16 ? n : 16) + 3U) & ~3U, i;
	const uint8_t *ap_ht = find_ie(st.ie, st.ie_len, IE_HT_CAP);
	const uint8_t *ap_vht = find_ie(st.ie, st.ie_len, IE_VHT_CAP);
	bool ht_peer = ht_on && ap_ht != NULL && ap_ht[1] >= HT_CAP_LEN;
	bool vht_peer = ht_on && st.chan >= CHAN_5_LOW && st.chan <= CHAN_5_HIGH && ap_vht != NULL &&
	    ap_vht[1] >= VHT_CAP_LEN;
	uint32_t ampdu = 0, hrl = 0;
	uint8_t *p, *r;

	/* i16-06: what the association request declared, so that the firmware's rate control runs inside
	 * the MCS this peer and this AP share.  Without vayu_wifi_ht the base's empty arrays are sent. */
	if (ht_peer) {
		ampdu = ht_ampdu(NULL);
		hrl = ((ht_nss >= 2 ? 2U : 1U) + 3U) & ~3U;
		ht_rates[0] = 0xff;                     /* MCS 0-7 */
		ht_rates[1] = ht_nss >= 2 ? 0xff : 0x00; /* MCS 8-15 */
		ht_rates[2] = ht_rates[3] = 0;
	}
	zero(m, sizeof(m));
	p = put_tlv(m + 4, TAG_PEER_ASSOC, 76);
	p = put_mac(p, st.bssid);
	p = put32(p, 0);                        /* peer type */
	p = put32(p, 1);                        /* new association */
	p = put32(p, st.aid);
	p = put32(p, PEER_FLAG_AUTH | (st.rsn ? PEER_FLAG_NEED_PTK_4WAY : 0));
	p = put32(p, caps);
	p = put32(p, 10);                       /* listen interval */
	if (ht_peer) {
		p = put32(p, ht_cap_info());    /* the word the association request sent */
		p = put32(p, 0);                /* maximum MPDU: the firmware's own, as the base */
		p = put32(p, (ampdu >> 2) & 0x07U);     /* minimum MPDU start spacing the AP asks for */
		p = put32(p, 0);                /* rate caps */
	} else {
		p += 16;                        /* ht caps, max mpdu, density, rate caps */
	}
	p = put32(p, ht_peer ? ht_nss : 1);     /* spatial streams */
	p = put32(p, vht_peer ? vht_cap_info() : 0);
	/* phymode stays the base's (11G on 2.4 GHz, 11A on 5 GHz): the firmware's own numbering of the
	 * HT/VHT modes is in no source on this tree, and a guessed value would be a different association
	 * than the one whose capabilities and rates are above.  A run with vayu_wifi_ht=1 says whether the
	 * frames then pass at the HT/VHT rate; the field is the one thing left to fit from its log. */
	p = put32(p, join_freq() < 4000U ? 1U : 0U);
	p += 8;
	p = put32(p, n < 16 ? n : 16);
	p = put32(p, 0);
	r = put_tlv(p, TAG_ARRAY_BYTE_W25, rl);
	for (i = 0; i < n && i < 16; i++) {
		uint8_t v = rates[i] & 0x7fU;

		r[i] = (v == 2 || v == 4 || v == 11 || v == 22) ? (uint8_t)(v | 0x80U) : v;
	}
	p = r + rl;
	p = put_tlv(p, TAG_ARRAY_BYTE_W25, hrl);        /* i16-06: the HT MCS set, one byte a stream */
	for (i = 0; i < hrl; i++) {
		p[i] = ht_rates[i];
	}
	p += hrl;
	/* wmi_vht_rate_set is not optional: ath10k always appends it, zeros when VHT is not in use.
	 * W25e sent the TLV header alone (len 16, no data) and the firmware crashed on it.  The two
	 * maximum-rate fields stay 0 -- unconstrained, as the base -- because the unit the firmware reads
	 * them in is in no source here; the MCS maps are the IEEE encoding and are what rate control
	 * runs inside. */
	p = put_tlv(p, TAG_VHT_RATE_SET, 16);
	p = put32(p, 0);                                /* rx_max_rate */
	p = put32(p, vht_peer ? (uint32_t)vht_mcs_map() : 0);   /* rx_mcs_set */
	p = put32(p, 0);                                /* tx_max_rate */
	p = put32(p, vht_peer ? (uint32_t)vht_mcs_map() : 0);   /* tx_mcs_set (W25h: p must move: the length is p - m) */
	o->log("vayu-wifi: W25 S2 peer_assoc: OK %u bytes, %u legacy rates, %u ht rate byte(s), ht caps %#x, "
	    "vht caps %#x, nss %u, vht_rate_set 16 (mcs map %#x), flags %#x caps %#x phymode %u aid %u\n",
	    (uint32_t)(p - m), n < 16 ? n : 16, hrl, ht_peer ? ht_cap_info() : 0,
	    vht_peer ? vht_cap_info() : 0, ht_peer ? ht_nss : 1, vht_peer ? (uint32_t)vht_mcs_map() : 0,
	    PEER_FLAG_AUTH | (st.rsn ? PEER_FLAG_NEED_PTK_4WAY : 0), caps, join_freq() < 4000U ? 1U : 0U,
	    st.aid);
	return wmi_cmd(o, m, CMD_PEER_ASSOC, (uint32_t)(p - m));
}

static int
vdev_up(const struct vayu_scan_ops *o)
{
	uint8_t m[4 + 4 + 16], *p = put_tlv(m + 4, TAG_VDEV_UP, 16);

	p = put32(p, 0);
	p = put32(p, st.aid);
	(void)put_mac(p, st.bssid);
	return wmi_cmd(o, m, CMD_VDEV_UP, sizeof(m));
}

static int
peer(const struct vayu_scan_ops *o, bool create)
{
	uint8_t m[4 + 4 + 16], *p;

	zero(m, sizeof(m));
	p = put_tlv(m + 4, create ? TAG_PEER_CREATE : TAG_PEER_DELETE, create ? 16 : 12);
	p = put32(p, 0);
	p = put_mac(p, st.bssid);
	if (create) {
		(void)put32(p, 0);      /* peer type default */
	}
	return wmi_cmd(o, m, create ? CMD_PEER_CREATE : CMD_PEER_DELETE, create ? 24 : 20);
}

static int
ps_off(const struct vayu_scan_ops *o)
{
	uint8_t m[4 + 12], *p = put_tlv(m + 4, TAG_STA_PS_MODE, 8);

	p = put32(p, 0);
	(void)put32(p, 0);
	return wmi_cmd(o, m, CMD_STA_PS_MODE, sizeof(m));
}

/* ------------------------------------------------------------ W25r: a join for iOS, and the loop that stays */

/* Everything a join decides, cleared; what outlives a join (the address, the management page) stays. */
static void
join_reset(void)
{
	st.have = false;
	st.beacons = st.mismatch = 0;
	st.chan = 0;
	st.rssi = 0;
	st.bintval = 0;
	st.capab = 0;
	st.ie_len = 0;
	st.ssid_len = 0;
	st.start_resp = st.stopped = st.auth_reply = st.assoc_reply = st.ap_left = false;
	st.start_status = 0;
	st.auth_status = st.assoc_status = st.aid = st.assoc_cap = st.ap_reason = st.ap_fc = 0;
	st.state = ST_IDLE;
	st.rsn = false;
	st.width = st.center1 = 0;
	zero(st.rsn_ie, sizeof(st.rsn_ie));
}

/* The access point of that name in what the last scan heard: the one given if one was, else the
 * strongest.  The association and the RSN IE are built from the beacon's own elements. */
static bool
pick_bss(const struct hakios_sta_join *what)
{
	static struct vayu_scan_bss found;
	static uint8_t elements[IE_MAX];
	bool have = false, given = false;
	int32_t best = -1000;
	uint32_t i, n;
	int k;

	for (k = 0; k < 6; k++) {
		given |= what->bssid[k] != 0;
	}
	n = vayu_scan_bss_count();
	for (i = 0; i < n; i++) {
		if (!vayu_scan_bss_get(i, &found, elements, sizeof(elements))) {
			continue;
		}
		if (found.ssid_length != what->ssid_length ||
		    memcmp(found.ssid, what->ssid, what->ssid_length) != 0) {
			continue;
		}
		if (given && memcmp(found.bssid, what->bssid, 6) != 0) {
			continue;
		}
		if (have && found.rssi <= best) {
			continue;
		}
		best = found.rssi;
		have = true;
		memcpy(st.bssid, found.bssid, sizeof(st.bssid));
		st.chan = found.frequency == 2484 ? 14 : found.frequency < 4000 ?
		    (found.frequency - 2407U) / 5U : (found.frequency - 5000U) / 5U;
		st.rssi = found.rssi;
		st.bintval = found.beacon_interval;
		st.capab = found.capability;
		st.ie_len = found.elements_length <= sizeof(st.ie) ? found.elements_length : sizeof(st.ie);
		memcpy(st.ie, elements, st.ie_len);
		st.ssid_len = found.ssid_length;
		memcpy(st.ssid, found.ssid, found.ssid_length);
	}
	st.have = have;
	return have;
}

/* The requests in the loop below, from the station boundary's thread (bsd/dev/hakios.sta.c by way
 * of bsd/dev/vayu_wifi_net.c).  They wait: a scan takes a second, a join several. */
int
vayu_sta_ask_scan(const struct hakios_sta_scan *what)
{
	int result;

	lck_mtx_lock(&sta_req_lock);
	if (!req.service) {
		lck_mtx_unlock(&sta_req_lock);
		return ENODEV;
	}
	req.kind = STA_REQ_SCAN;
	req.scan = *what;
	req.pending = true;
	req.done = false;
	req.result = 0;
	lck_mtx_unlock(&sta_req_lock);
	thread_wakeup((event_t)&req);
	lck_mtx_lock(&sta_req_lock);
	while (!req.done) {
		lck_mtx_sleep(&sta_req_lock, LCK_SLEEP_DEFAULT, (event_t)&req, THREAD_UNINT);
	}
	result = req.result;
	req.done = false;
	req.kind = STA_REQ_NONE;
	lck_mtx_unlock(&sta_req_lock);
	return result;
}

int
vayu_sta_ask_join(const struct hakios_sta_join *what)
{
	int result;

	lck_mtx_lock(&sta_req_lock);
	if (!req.service) {
		lck_mtx_unlock(&sta_req_lock);
		return ENODEV;
	}
	req.kind = STA_REQ_JOIN;
	req.join = *what;
	req.pending = true;
	req.done = false;
	req.result = 0;
	lck_mtx_unlock(&sta_req_lock);
	thread_wakeup((event_t)&req);
	lck_mtx_lock(&sta_req_lock);
	while (!req.done) {
		lck_mtx_sleep(&sta_req_lock, LCK_SLEEP_DEFAULT, (event_t)&req, THREAD_UNINT);
	}
	result = req.result;
	req.done = false;
	req.kind = STA_REQ_NONE;
	zero(&req.join, sizeof(req.join));
	lck_mtx_unlock(&sta_req_lock);
	return result;
}

int
vayu_sta_ask_leave(void)
{
	int result;

	lck_mtx_lock(&sta_req_lock);
	if (!req.service) {
		lck_mtx_unlock(&sta_req_lock);
		return ENODEV;
	}
	req.kind = STA_REQ_LEAVE;
	req.pending = true;
	req.done = false;
	req.result = 0;
	lck_mtx_unlock(&sta_req_lock);
	thread_wakeup((event_t)&req);
	lck_mtx_lock(&sta_req_lock);
	while (!req.done) {
		lck_mtx_sleep(&sta_req_lock, LCK_SLEEP_DEFAULT, (event_t)&req, THREAD_UNINT);
	}
	result = req.result;
	req.done = false;
	req.kind = STA_REQ_NONE;
	lck_mtx_unlock(&sta_req_lock);
	return result;
}

bool
vayu_sta_serving(void)
{
	bool serving;

	lck_mtx_lock(&sta_req_lock);
	serving = req.service;
	lck_mtx_unlock(&sta_req_lock);
	return serving;
}

/* The end of a join that did not come through, or of a network left: the same steps the old
 * W25 S2 path took on its way out. */
static void
join_finish(const struct vayu_scan_ops *o, bool started, bool peered, bool authed, bool associated)
{
	if ((authed || associated) && !st.ap_left) {
		(void)send_deauth(o);
		if (o->wait(NULL, 200) < 0) {
			goto out;
		}
	}
	if (associated) {
		(void)vdev_simple(o, CMD_VDEV_DOWN, TAG_VDEV_DOWN);
		(void)o->wait(NULL, 50);
	}
	if (peered) {
		o->log("vayu-wifi: W25 S2 join: PEER_DELETE %s\n", peer(o, false) == 0 ? "ok" : "FAILED");
	}
	if (started) {
		o->log("vayu-wifi: W25 S2 join: VDEV_STOP %s\n",
		    vdev_simple(o, CMD_VDEV_STOP, TAG_VDEV_STOP) == 0 ? "sent" : "FAILED");
		(void)o->wait(stop_done, 1000);
	}
out:
	vayu_rsn_stop();
	st.state = ST_IDLE;
	st.have = false;
}

/* AUTH + ASSOC + the 4-way, then en0: 0 when frames can pass, -errno otherwise. */
static int
sta_join_do(const struct vayu_scan_ops *o)
{
	static uint8_t assoc[256];
	uint32_t alen, tries, waited;
	bool started = false, peered = false, authed = false, associated = false;
	int w = 0, fail = -EIO;

	if (!st.have || st.ssid_len == 0) {
		return -ENOENT;
	}
	o->log("vayu-wifi: W25 S2 join: OK target of %u bytes bssid xx:xx:xx:xx:%02x:%02x ch %u rssi %d bcn %u "
	    "cap %#x ies %u (%u beacons)\n", st.ssid_len, st.bssid[4], st.bssid[5], st.chan, st.rssi,
	    st.bintval, st.capab, st.ie_len, st.beacons);
	/* W26: the page the AUTH/ASSOC frames are built in.  merge-all took it here (line 951:
	 * "rsn_parse(o) != 0 || !mgmt_pool(o)"); the W25r restructuring split that function into
	 * sta_join_request()/sta_join_do() and the call was lost, so mgmt_tx() refused every frame
	 * (st.mgmt_va == 0, an early return with no log).  Both callers now come through here: a
	 * boot join (vayu_sta_run) and a join iOS asks for (sta_join_request). */
	if (!mgmt_pool(o)) {
		o->log("vayu-wifi: W25 S2 join: ERROR no mgmt pool (a page below 32 GiB for the frames)\n");
		st.state = ST_IDLE;
		return -ENOMEM;
	}
	if (ht_on) {
		chan_plan();            /* i16-06: the width the association request and the vdev agree on */
	}
	alen = build_assoc(assoc);
	if (!wifi_ps_f45) {
		(void)ps_off(o);
	}
	st.state = ST_START;
	if (vdev_start(o) != 0) {
		o->log("vayu-wifi: W25 S2 join: ERROR VDEV_START not sent\n");
		st.state = ST_IDLE;
		return -EIO;
	}
	started = true;
	w = o->wait(start_done, START_WAIT_MS);
	if (w < 0) {
		goto stopped;
	}
	if ((!st.start_resp || st.start_status != 0) && ht_on && st.width > 20U) {
		/* i16-06: the firmware refused the wide channel (a regulatory rule of the country, a DFS
		 * block, a channel its board file does not carry).  The same vdev at 20 MHz, which every
		 * access point runs, is a link; PEER_ASSOC then declares what a 20 MHz channel can do. */
		o->log("vayu-wifi: W25 S2 join: the vdev did not start at %u MHz (status %d); 20 MHz again\n",
		    st.width, st.start_status);
		st.width = 20U;
		st.center1 = join_freq();
		st.start_resp = false;
		st.start_status = 0;
		alen = build_assoc(assoc);      /* (the frame of the first try still declared 40 MHz) */
		if (vdev_start(o) == 0) {
			w = o->wait(start_done, START_WAIT_MS);
			if (w < 0) {
				goto stopped;
			}
		}
	}
	if (!st.start_resp || st.start_status != 0) {
		o->log("vayu-wifi: W25 S2 join: ERROR vdev start %s (status %d)\n",
		    st.start_resp ? "refused" : "no response", st.start_status);
		goto teardown;
	}
	peered = peer(o, true) == 0;
	if (!peered) {
		o->log("vayu-wifi: W25 S2 join: ERROR PEER_CREATE\n");
		goto teardown;
	}
	st.state = ST_AUTH;
	for (tries = 1; tries <= TRIES && !st.auth_reply && !st.ap_left; tries++) {
		(void)send_auth(o);
		w = o->wait(auth_done, REPLY_WAIT_MS);
		if (w < 0) {
			goto stopped;
		}
	}
	if (!st.auth_reply || st.auth_status != 0) {
		o->log("vayu-wifi: W25 S2 join: ERROR auth %s status %u\n", st.auth_reply ? "reply" : "none",
		    st.auth_status);
		goto teardown;
	}
	authed = true;
	st.state = ST_ASSOC;
	for (tries = 1; tries <= TRIES && !st.assoc_reply && !st.ap_left; tries++) {
		(void)mgmt_tx(o, assoc, alen, "ASSOC_REQ");
		w = o->wait(assoc_done, REPLY_WAIT_MS);
		if (w < 0) {
			goto stopped;
		}
	}
	if (!st.assoc_reply || st.assoc_status != 0) {
		o->log("vayu-wifi: W25 S2 join: ERROR assoc %s status %u\n", st.assoc_reply ? "reply" : "none",
		    st.assoc_status);
		goto teardown;
	}
	associated = true;
	o->log("vayu-wifi: W25 S2 join: OK assoc status 0 aid %u (auth 0)\n", st.aid);
	if (peer_assoc(o, st.assoc_cap) != 0) {
		o->log("vayu-wifi: W25 S2 join: ERROR PEER_ASSOC not sent\n");
		goto teardown;
	}
	if (vdev_up(o) != 0) {
		o->log("vayu-wifi: W25 S2 join: ERROR VDEV_UP not sent\n");
		goto teardown;
	}
	if (wifi_linkloss_f45) {
		uint8_t bm[VAYU_F45_WMI_VDEV_SET_PARAM_LEN];
		uint32_t blen;
		blen = vayu_f45_wifi_build_vdev_set_param(bm, sizeof(bm), 0U,
		    VAYU_F45_VDEV_PARAM_BMISS_FIRST_BCNT, VAYU_F45_WIFI_BMISS_FIRST_DEFAULT);
		if (blen != 0U) (void)o->wmi_send(bm, blen, CREDIT_WAIT_MS);
		blen = vayu_f45_wifi_build_vdev_set_param(bm, sizeof(bm), 0U,
		    VAYU_F45_VDEV_PARAM_BMISS_FINAL_BCNT, VAYU_F45_WIFI_BMISS_FINAL_DEFAULT);
		if (blen != 0U) (void)o->wmi_send(bm, blen, CREDIT_WAIT_MS);
	}
	o->log("vayu-wifi: W25 S2 join: OK PEER_ASSOC (%s) + VDEV_UP sent\n", st.rsn ? "rsn, 4way" : "open");

	/* W25 S3: the 4-way handshake, driven by the EAPOL frames the HTT rx path hands to vayu_wifi_rsn.c */
	if (st.rsn) {
		struct vayu_rsn_ops rops;

		if (!vayu_rsn_armed()) {
			o->log("vayu-wifi: W25 S3 4way: ERROR no usable PMK (a file, or one for this join)\n");
			goto teardown;
		}
		zero(&rops, (uint32_t)sizeof(rops));
		rops.log = o->log;
		rops.wmi_send = o->wmi_send;
		rops.tx_data = vayu_scan_tx_frame;
		rops.mac = st.mac;
		rops.bssid = st.bssid;
		rops.rsn_ie = st.rsn_ie;
		rops.rsn_ie_len = 2U + st.rsn_ie[1];   /* i16-06: the IE's own length (a PMKID may extend it) */
		rops.group_cipher = st.rsn_ie[7] == 2 ? 2U : 4U;
		vayu_rsn_start(&rops);
		waited = 0;
		while (waited < RSN_WAIT_MS) {
			int r = vayu_rsn_poll();

			if (r <= 0) {
				break;
			}
			if (o->wait(NULL, 100) < 0) {
				goto stopped;
			}
			waited += 100;
		}
		if (!vayu_rsn_keyed()) {
			o->log("vayu-wifi: W25 S3 4way: ERROR no keys in %u ms\n", RSN_WAIT_MS);
			fail = -EAUTH;          /* (the framework turns this into "invalid PMK": a wrong passphrase) */
			goto teardown;
		}
	} else {
		o->log("vayu-wifi: W25 S3 4way: OK not needed (open network)\n");
	}

	/* W25 S4: en0 over the link */
	if (vayu_net_start(st.mac, st.bssid, st.ssid, st.ssid_len, st.chan, st.rssi) != 0) {
		goto teardown;
	}
	st.state = ST_WINDOW;
	sta_last_heard_ms = sta_now_ms(); /* F45-09 */
	sta_link_proven = false;
	vayu_scan_tx_consec_fail_reset();
	o->log("vayu-wifi: W25 S2 join: OK done (auth %u, assoc %u aid %u, mgmt tx %u completions %u)\n",
	    st.auth_status, st.assoc_status, st.aid, st.desc, st.tx_compl);
	return 0;

teardown:
	join_finish(o, started, peered, authed, associated);
	return fail;
stopped:
	st.state = ST_DONE;
	o->log("vayu-wifi: W25 join: ERROR stopped (CE stage abort)\n");
	return -ECANCELED;
}

/* A join iOS asked for: the network must be in what the last scan heard. */
static int
sta_join_request(const struct vayu_scan_ops *o, const struct hakios_sta_join *what)
{
	bool have_pmk = false;
	int k, err;

	if (vayu_net_linked()) {
		/* another network is joined: leave it first (the old link's events are sent by vayu_net_stop) */
		vayu_net_stop();
		join_finish(o, st.state != ST_IDLE, true, true, true);
		/* i16-06 (vayu_wifi_roam_fix=1): a join of the same name while linked is a roam to another
		 * BSSID -- the PMK is per name and still good, so it is kept (a key in the request overrides
		 * it anyway); another name forgets it, as the base does. */
		if (!roam_fix || what == NULL || what->ssid_length != st.ssid_len ||
		    memcmp(what->ssid, st.ssid, st.ssid_len) != 0) {
			vayu_rsn_forget();
		} else {
			o->log("vayu-wifi: W25r join: the same network again: the cached PMK is kept (roam_fix)\n");
		}
	}
	join_reset();
	if (what == NULL || what->ssid_length == 0 || what->ssid_length > sizeof(st.ssid)) {
		return EINVAL;
	}
	if (!pick_bss(what)) {
		o->log("vayu-wifi: W25r join: ERROR no network of that name in the scan (%u bytes asked for)\n",
		    what->ssid_length);
		return ENOENT;
	}
	for (k = 0; k < 32; k++) {
		have_pmk |= what->pmk[k] != 0;
	}
	if (what->security == HAKIOS_STA_OPEN) {
		st.rsn = false;
		o->log("vayu-wifi: W25r join: an open network of %u bytes, ch %u\n", st.ssid_len, st.chan);
	} else {
		if (what->passphrase_length != 0) {
			if (!vayu_rsn_set_passphrase(what->passphrase, what->passphrase_length, st.ssid, st.ssid_len)) {
				return EINVAL;
			}
		} else if (have_pmk) {
			if (!vayu_rsn_set_pmk(what->pmk, 32)) {
				return EINVAL;
			}
		} else if (!vayu_rsn_armed()) {
			o->log("vayu-wifi: W25r join: ERROR no passphrase and no key came with the request\n");
			return EACCES;
		}
		if (rsn_parse(o) != 0) {
			return EOPNOTSUPP;
		}
	}
	err = sta_join_do(o);
	return err == 0 ? 0 : -err;
}

/* A scan iOS asked for: the radio is only free when this station has no link. */
static int
sta_scan_request(const struct vayu_scan_ops *o)
{
	unsigned n;

	if (vayu_net_linked()) {
		n = vayu_scan_bss_count();
		o->log("vayu-wifi: W25r scan: the link is up: %u network(s) from the last scan, given to Apple80211\n", n);
		return 0;
	}
	if (vayu_scan_again(o) != 0) {
		o->log("vayu-wifi: W25r scan: ERROR the radio did not finish a scan\n");
		return EIO;
	}
	n = vayu_scan_bss_count();
	o->log("vayu-wifi: W25r scan: OK %u network(s) from a new scan, given to Apple80211\n", n);
	return 0;
}

static int
sta_leave_request(const struct vayu_scan_ops *o)
{
	/* F45_09_STA_LEAVE_FLUSH: flush en0 route/IPv4 before link-down when vayu_wifi_linkloss=1 */
	if (vayu_net_linked()) {
		if (wifi_linkloss_f45) {
			vayu_net_lease_drop();
		}
		vayu_net_stop();
	}
	join_finish(o, st.state >= ST_START && st.state != ST_DONE,
	    st.state >= ST_AUTH && st.state != ST_DONE, st.state >= ST_AUTH && st.state != ST_DONE,
	    st.state >= ST_ASSOC && st.state != ST_DONE);
	vayu_rsn_forget();
	vayu_scan_tx_consec_fail_reset();
	/* F43_06_STA_LEAVE_CELL_FAILOVER + F45-09: restore pdp_ip0 default route when Wi-Fi leaves */
	if (vayu_arg_or("vayu_cell_failover", vayu_cell27_data_on()) || wifi_linkloss_f45 ||
	    vayu_arg("vayu_cell27_outdoor")) {
		vayu_cell_net_reassert_default();
	}
	o->log("vayu-wifi: W25r leave: OK the network is left\n");
	return 0;
}

/*
 * After the scan: the kernel's own join (vayu_wifi_join, if it is on and the target was heard) and
 * then the loop that answers iOS -- a scan when there is no link, a join with the passphrase iOS
 * sends, a leave.  It stays until the CE stage is stopped.  The WMI/HTT rings belong to this thread,
 * which is why the requests are done here and not where they arrive.
 */
int
vayu_sta_run(const struct vayu_scan_ops *o)
{
	bool boot_joined = false;

	if (o == NULL) {
		return -1;
	}
	st.mac = o->mac;
	sta_active = true;
	vayu_net_set_tx(vayu_scan_tx_frame, o->log);
	/*
	 * i27-12-port-wifi-softap: the AP's radio ops (log, wmi_send, and vayu_scan_tx_frame_vdev for its
	 * vdev-1 frames) and its BSSID, derived from the MAC WMI READY gave.  With vayu_wifi_ap=0 the ops
	 * are recorded and no AP ever starts, so nothing on this line changed for the station.
	 */
	vayu_ap_set_scan_ops(o);
	vayu_awdl_set_scan_ops(o);
	vayu_net_sta_attach(o->mac);                  /* W25o: Apple80211 sees a powered station early */

	if (vayu_sta_mode != 0) {
		if (!st.have) {
			o->log("vayu-wifi: W25 S2 join: ERROR no beacon from '%s' on %s%s in the scan\n",
			    target_ssid, band24 ? "2.4/5 GHz" : "5 GHz",
			    target_tail_set ? " with that vayu_wifi_bssid_tail" : "");
		} else if (rsn_parse(o) != 0 || !vayu_rsn_armed()) {
			o->log("vayu-wifi: W25 S2 join: ERROR rsn/mgmt pool or no PMK\n");
		} else if (sta_join_do(o) == 0) {
			boot_joined = true;
			/* (the same events the old W25 S4 path sent: mode 1 a join, both modes the link) */
			if (vayu_net_a80211_join_done()) {
				hakios_apple80211_event(HAKIOS_STA_JOIN_DONE, 0);
			}
			if (vayu_net_a80211_link()) {
				hakios_apple80211_event(HAKIOS_STA_LINK, 1);
			}
		}
	}

	lck_mtx_lock(&sta_req_lock);
	req.service = true;
	req.pending = false;
	req.done = false;
	req.kind = STA_REQ_NONE;
	lck_mtx_unlock(&sta_req_lock);
	o->log("vayu-wifi: W25r station: ready: %s; scans and joins from iOS are served\n",
	    boot_joined ? "the boot network is joined" : "no link (the network list is the last scan)");

	for (;;) {
		int kind, result = 0;
		struct hakios_sta_scan scan;
		struct hakios_sta_join join;

		lck_mtx_lock(&sta_req_lock);
		kind = req.pending ? req.kind : STA_REQ_NONE;
		scan = req.scan;
		join = req.join;
		if (kind != STA_REQ_NONE) {
			req.pending = false;
			zero(&req.join, sizeof(req.join));
		}
		lck_mtx_unlock(&sta_req_lock);

		if (kind == STA_REQ_SCAN) {
			result = sta_scan_request(o);
		} else if (kind == STA_REQ_JOIN) {
			result = sta_join_request(o, &join);
			zero(&join, sizeof(join));
		} else if (kind == STA_REQ_LEAVE) {
			result = sta_leave_request(o);
		}
		if (kind != STA_REQ_NONE) {
			lck_mtx_lock(&sta_req_lock);
			req.result = result;
			req.done = true;
			lck_mtx_unlock(&sta_req_lock);
			thread_wakeup((event_t)&req);
		}

		/* W25 S5/S6 + F45-09: link-loss evaluation (AP disconnect, unicast TX-fail, silence) */
		{
			uint64_t lnow = sta_now_ms();
			struct vayu_f45_wifi_link_actions lact = vayu_f45_wifi_link_eval(
			    wifi_linkloss_f45, vayu_net_linked(), st.ap_left,
			    vayu_scan_tx_consec_fail(), lnow, sta_last_heard_ms,
			    st.bintval, sta_link_proven);
			if (lact.drop_link) {
				if (lact.cause == VAYU_F45_WIFI_LOSS_AP_LEFT) {
					o->log("vayu-wifi: W25r station: the AP is gone (reason %u), the link is down\n", st.ap_reason);
				} else if (lact.cause == VAYU_F45_WIFI_LOSS_TX_FAIL) {
					o->log("vayu-wifi: W25r station: %u consecutive unicast HTT TX failures (%llu ms silence) -> link down (f45_linkloss)\n",
					    vayu_scan_tx_consec_fail(), (unsigned long long)(lnow >= sta_last_heard_ms ? lnow - sta_last_heard_ms : 0ULL));
				} else {
					o->log("vayu-wifi: W25r station: AP silent for %llu ms (proven=%u) -> link down (f45_linkloss)\n",
					    (unsigned long long)(lnow >= sta_last_heard_ms ? lnow - sta_last_heard_ms : 0ULL), sta_link_proven ? 1u : 0u);
				}
				if (lact.flush_en0_route_and_ip) {
					vayu_net_lease_drop();
				}
				vayu_net_stop();
				join_finish(o, true, true, true, true);
				st.ap_left = false;
				vayu_scan_tx_consec_fail_reset();
				if (lact.emit_sta_lost) {
					hakios_sta_lost(0);
				}
				/* F43_06_STA_AP_LEFT_CELL_FAILOVER + F45-09 */
				if (lact.reassert_cell_default ||
				    vayu_arg_or("vayu_cell_failover", vayu_cell27_data_on()) ||
				    vayu_arg("vayu_cell27_outdoor")) {
					vayu_cell_net_reassert_default();
				}
			}
		}
		(void)vayu_net_poll();
		vayu_ap_poll(o);                /* i27-12-port-wifi-softap: the AP's retries and timeouts */
		vayu_awdl_poll(o);
		if (o->wait(NULL, 100) < 0) {
			break;
		}
	}

	lck_mtx_lock(&sta_req_lock);
	req.service = false;
	if (req.pending) {
		req.result = ENODEV;
		req.done = true;
		req.pending = false;
	}
	lck_mtx_unlock(&sta_req_lock);
	thread_wakeup((event_t)&req);
	if (vayu_net_linked()) {
		vayu_net_summary();
		vayu_net_stop();
	}
	join_finish(o, st.state >= ST_START && st.state != ST_DONE,
	    st.state >= ST_AUTH && st.state != ST_DONE, st.state >= ST_AUTH && st.state != ST_DONE,
	    st.state >= ST_ASSOC && st.state != ST_DONE);
	vayu_ap_stop(o);                        /* i27-12-port-wifi-softap: peers, keys, vdev, ap1, one line */
	vayu_awdl_stop(o);
	vayu_rsn_stop();
	o->log("vayu-wifi: W25r station: the run is over\n");
	return 0;
}

/* f46-02: read-only kern.vayu_wifi_sta status sysctl (matches i16 state=4 contract, zero secrets). */
static int
sta_status_sysctl_i27 SYSCTL_HANDLER_ARGS
{
	char text[256];
	snprintf(text, sizeof(text),
	    "state=%u active=%u mode=%u have=%u chan=%u band=%s rssi=%d width=%u center1=%u bcn=%u "
	    "ssid_len=%u bssid_tail=%02x:%02x rsn=%u\n",
	    st.state, sta_active ? 1U : 0U, vayu_sta_mode, st.have ? 1U : 0U, st.chan,
	    st.chan < 15 ? "2.4" : "5", st.rssi, st.width, st.center1, st.bintval, st.ssid_len,
	    st.bssid[4], st.bssid[5], st.rsn ? 1U : 0U);
	return sysctl_handle_string(oidp, text, sizeof(text), req);
}
SYSCTL_PROC(_kern, OID_AUTO, vayu_wifi_sta, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sta_status_sysctl_i27, "A", "vayu i27 Wi-Fi station status (state=4 when linked)");
