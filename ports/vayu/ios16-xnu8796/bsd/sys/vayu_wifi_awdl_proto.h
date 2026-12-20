/*
 * vayu_wifi_awdl_proto.h -- Pure-C Apple AWDL protocol engine (Action Frames, Election,
 * Peer Table, and IPv6 LLC/SNAP data encap/decap) for HakiOS vayu (WCN3990).
 *
 * Wire formats cross-checked against Apple 802.11 AWDL & seemoo-lab/owl:
 *  - Action Frame (PSF subtype 0x00 / MIF subtype 0x03):
 *      24B 802.11 Action hdr (fc=0x00d0, DA=ff:.., SA=awdl_mac, BSSID=00:25:00:ff:94:73)
 *    +  4B Vendor Action hdr (0x7f, 00:17:f2)
 *    + 12B AWDL Fixed Header (type=0x08, ver=0x10, subtype, rsvd=0, phy_tx, target_tx)
 *    + TLVs:
 *        0x04 Synchronization Parameters (71B: 33B header incl. ap_alignment + 6B chanseq + 16x2B)
 *        0x05 Election Parameters v1 (21B)
 *        0x17 Election Parameters v2 (32B: iOS 16+ master/sync/counters/metrics)
 *        0x07 Channel Sequence (38B: 6B header + 16x2B OPCLASS slots)
 *        0x0c Data Path State (16B)
 *        0x10 Synchronization Tree (6B master / 12B slave)
 *        0x15 Version (2B: 0x10 v1.0, 0x02 iOS)
 *  - Data Frame (IPv6 fe80:: / ff02::fb mDNS over AWDL):
 *      24B 802.11 Data hdr (fc=0x0008, ToDS=0/FromDS=0, A1=DA, A2=SA, A3=00:25:00:ff:94:73)
 *    +  8B Apple AWDL LLC/SNAP (aa:aa:03:00:17:f2:08:00)
 *    +  8B AWDL Data hdr (03 04 <seq LE16> 00 00 <ethertype BE16>)
 *    +  Payload (<= 1484B MTU)
 *
 * Supports WCN3990 RX decap modes: DECAP_RAW (0), DECAP_NATIVE_WIFI (1), and DECAP_8023 (3).
 * Zero kernel-only dependencies; compiled directly in both XNU and host C11 unit tests.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_WIFI_AWDL_PROTO_H_
#define _SYS_VAYU_WIFI_AWDL_PROTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define AWDL_PROTO_MAX_PEERS            16U
#define AWDL_PROTO_MTU                  1484U
#define AWDL_PROTO_ETHER_HDR_LEN        14U
#define AWDL_PROTO_PEER_EXPIRE_MS       6000U

/* 802.11 / Apple AWDL wire constants */
#define AWDL_PROTO_ACTION_VENDOR        0x7fU
#define AWDL_PROTO_TYPE                 0x08U
#define AWDL_PROTO_VERSION_1_0          0x10U
#define AWDL_PROTO_SUBTYPE_PSF          0x00U
#define AWDL_PROTO_SUBTYPE_MIF          0x03U

#define AWDL_PROTO_TLV_SYNC_PARAMS      0x04U
#define AWDL_PROTO_TLV_ELECTION_V1      0x05U
#define AWDL_PROTO_TLV_CHANSEQ          0x07U
#define AWDL_PROTO_TLV_DATAPATH         0x0cU
#define AWDL_PROTO_TLV_SYNCTREE         0x10U
#define AWDL_PROTO_TLV_ARPA             0x14U
#define AWDL_PROTO_TLV_VERSION          0x15U
#define AWDL_PROTO_TLV_ELECTION_V2      0x17U

#define AWDL_PROTO_CHAN_ENC_LEGACY      0x00U
#define AWDL_PROTO_CHAN_ENC_OPCLASS     0x01U

/* WCN3990 HTT RX decap modes (vayu_wifi_scan.c) */
#define AWDL_PROTO_DECAP_RAW            0U
#define AWDL_PROTO_DECAP_NATIVE_WIFI    1U
#define AWDL_PROTO_DECAP_ETH2           2U
#define AWDL_PROTO_DECAP_8023           3U

static const uint8_t awdl_proto_bssid[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
static const uint8_t awdl_proto_oui[3]   = { 0x00, 0x17, 0xf2 };
static const uint8_t awdl_proto_bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const uint8_t awdl_proto_snap[8]  = { 0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00 };

struct awdl_proto_peer {
	bool     used;
	uint8_t  mac[6];
	uint8_t  master_addr[6];
	uint8_t  sync_addr[6];
	uint32_t master_metric;
	uint32_t self_metric;
	uint32_t master_counter;
	uint32_t distance;
	int16_t  rssi;
	uint8_t  channel;
	uint8_t  version;
	uint8_t  device_class;
	uint16_t aw_seq;
	uint64_t last_ms;
};

struct awdl_proto_state {
	uint8_t  mac[6];
	uint8_t  master_addr[6];
	uint8_t  sync_addr[6];
	uint8_t  chan;
	uint16_t freq;
	bool     is_master;
	uint32_t self_metric;
	uint32_t master_metric;
	uint32_t self_counter;
	uint32_t master_counter;
	uint32_t distance;
	uint32_t election_id;
	uint16_t aw_seq;
	uint16_t data_seq;
	struct awdl_proto_peer peers[AWDL_PROTO_MAX_PEERS];
};

struct awdl_proto_parsed_af {
	uint8_t  subtype;
	uint8_t  version;
	uint8_t  sa[6];
	uint8_t  bssid[6];
	uint32_t phy_tx_time;
	uint32_t target_tx_time;
	uint8_t  master_addr[6];
	uint8_t  sync_addr[6];
	uint32_t master_metric;
	uint32_t self_metric;
	uint32_t master_counter;
	uint32_t distance;
	uint16_t election_id;
	uint16_t aw_seq;
	uint8_t  channel;
	uint8_t  peer_version;
	uint8_t  device_class;
	bool     has_sync;
	bool     has_elec_v1;
	bool     has_elec_v2;
	bool     has_chanseq;
	bool     has_datapath;
	bool     has_version;
};

static inline uint16_t
awdl_proto_rd16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
awdl_proto_rd32(const uint8_t *p)
{
	return (uint32_t)awdl_proto_rd16(p) | ((uint32_t)awdl_proto_rd16(p + 2) << 16);
}

static inline uint8_t *
awdl_proto_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)(v >> 8);
	return p + 2;
}

static inline uint8_t *
awdl_proto_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)((v >> 8) & 0xffU);
	p[2] = (uint8_t)((v >> 16) & 0xffU);
	p[3] = (uint8_t)(v >> 24);
	return p + 4;
}

static inline uint16_t
awdl_proto_chan_to_freq(uint8_t ch)
{
	if (ch >= 1U && ch <= 13U) return (uint16_t)(2407U + (uint16_t)ch * 5U);
	if (ch == 14U) return 2484U;
	if (ch >= 36U && ch <= 165U) return (uint16_t)(5000U + (uint16_t)ch * 5U);
	return 2437U;
}

static inline uint8_t
awdl_proto_freq_to_chan(uint32_t freq)
{
	if (freq >= 2412U && freq <= 2472U) return (uint8_t)((freq - 2407U) / 5U);
	if (freq == 2484U) return 14U;
	if (freq >= 5180U && freq <= 5825U) return (uint8_t)((freq - 5000U) / 5U);
	return 0U;
}

/* OPCLASS channel encoding (2 bytes: [chan, opclass]), used by iOS 13..16+ AWDL. */
static inline uint16_t
awdl_proto_chan_encode_opclass(uint8_t ch)
{
	uint8_t opclass = 81U;  /* 2.4 GHz 20 MHz (ch 1..13) */
	if (ch >= 36U && ch <= 48U) {
		opclass = 115U; /* 5 GHz UNII-1 20 MHz */
	} else if (ch >= 149U && ch <= 165U) {
		opclass = 124U; /* 5 GHz UNII-3 20 MHz */
	} else if (ch > 14U) {
		opclass = 118U; /* 5 GHz mid-band */
	}
	return (uint16_t)((uint16_t)ch | ((uint16_t)opclass << 8));
}

static inline uint8_t
awdl_proto_chan_decode(uint16_t slot, uint8_t enc)
{
	if (slot == 0U) {
		return 0U;
	}
	if (enc == AWDL_PROTO_CHAN_ENC_OPCLASS) {
		return (uint8_t)(slot & 0xffU);
	}
	/* Legacy encoding: low byte flags (0x10/0x20), high byte channel */
	return (uint8_t)(slot >> 8);
}

static inline void
awdl_proto_state_init(struct awdl_proto_state *st, const uint8_t mac[6], uint8_t social_chan)
{
	memset(st, 0, sizeof(*st));
	if (mac != NULL) {
		memcpy(st->mac, mac, 6);
	}
	memcpy(st->master_addr, st->mac, 6);
	memcpy(st->sync_addr, st->mac, 6);
	st->chan = (social_chan == 6U || social_chan == 44U || social_chan == 149U) ? social_chan : 6U;
	st->freq = awdl_proto_chan_to_freq(st->chan);
	st->is_master = true;
	st->self_metric = 60U;
	st->master_metric = 60U;
}

static inline uint8_t *
awdl_proto_put_tlv(uint8_t *p, uint8_t *end, uint8_t type, const void *val, uint16_t len)
{
	if (p == NULL || (size_t)(end - p) < (size_t)len + 3U) {
		return NULL;
	}
	p[0] = type;
	p[1] = (uint8_t)(len & 0xffU);
	p[2] = (uint8_t)(len >> 8);
	if (len != 0U && val != NULL) {
		memcpy(p + 3, val, len);
	}
	return p + 3 + len;
}

/*
 * Build a spec-compliant Apple AWDL Vendor Action Frame (PSF=0x00 or MIF=0x03).
 * Returns total 802.11 frame length in bytes, or 0 on insufficient buffer capacity.
 */
static inline uint32_t
awdl_proto_build_af(struct awdl_proto_state *st, uint8_t *buf, uint32_t cap,
    uint8_t subtype, uint32_t now_tu)
{
	uint8_t *p = buf, *end = buf + cap;
	uint16_t ch_enc, aw_seq;

	if (st == NULL || buf == NULL || cap < 280U) {
		return 0U;
	}
	memset(buf, 0, cap);
	aw_seq = ++st->aw_seq;
	ch_enc = awdl_proto_chan_encode_opclass(st->chan);

	/* 24B 802.11 Mgmt Action header */
	p[0] = 0xd0U;
	p[1] = 0x00U;
	memcpy(p + 4, awdl_proto_bcast, 6);     /* addr1 = broadcast */
	memcpy(p + 10, st->mac, 6);             /* addr2 = our awdl0 MAC */
	memcpy(p + 16, awdl_proto_bssid, 6);    /* addr3 = 00:25:00:ff:94:73 */
	p += 24;

	/* 4B Vendor Action OUI + 12B AWDL Fixed Header */
	*p++ = AWDL_PROTO_ACTION_VENDOR;
	memcpy(p, awdl_proto_oui, 3);
	p += 3;
	*p++ = AWDL_PROTO_TYPE;
	*p++ = AWDL_PROTO_VERSION_1_0;
	*p++ = subtype;
	*p++ = 0x00U;
	p = awdl_proto_put32(p, now_tu);        /* phy_tx_time */
	p = awdl_proto_put32(p, now_tu);        /* target_tx_time */

	/* TLV 0x04: Synchronization Parameters (71 bytes: exact seemoo-lab/owl wire.h layout) */
	{
		uint8_t sync[71];
		memset(sync, 0, sizeof(sync));
		sync[0] = st->chan;                     /* next_aw_channel */
		sync[1] = 16U; sync[2] = 0U;            /* tx_down_counter = 16 TU */
		sync[3] = st->chan;                     /* master_channel */
		sync[4] = 0U;                           /* guard_time */
		sync[5] = 16U; sync[6] = 0U;            /* aw_period = 16 TU */
		sync[7] = 110U; sync[8] = 0U;           /* af_period = 110 TU */
		sync[9] = 0x00U; sync[10] = 0x18U;      /* awdl_flags */
		sync[11] = 16U; sync[12] = 0U;          /* aw_ext_len */
		sync[13] = 16U; sync[14] = 0U;          /* aw_com_len */
		sync[15] = 16U; sync[16] = 0U;          /* remaining_aw_len */
		sync[17] = 3U; sync[18] = 3U; sync[19] = 3U; sync[20] = 3U;
		memcpy(sync + 21, st->master_addr, 6);  /* master_addr */
		sync[27] = 4U;                          /* presence_mode = 4 */
		sync[28] = 0U;                          /* reserved */
		sync[29] = (uint8_t)(aw_seq & 0xffU);
		sync[30] = (uint8_t)(aw_seq >> 8);
		sync[31] = 0U; sync[32] = 0U;           /* ap_alignment (LE16) */
		/* Embedded 6-byte chanseq header at offset 33..38 */
		sync[33] = 15U;                         /* count - 1 = 15 (16 slots) */
		sync[34] = AWDL_PROTO_CHAN_ENC_OPCLASS; /* OPCLASS encoding */
		sync[35] = 0U;                          /* duplicate count */
		sync[36] = 3U;                          /* step count */
		sync[37] = 0xffU; sync[38] = 0xffU;     /* fill channel = repeat */
		/* 16 x 2B OPCLASS channel slots at offset 39..70 */
		for (unsigned s = 0; s < 16U; s++) {
			uint16_t sv = (s < 4U || (s >= 8U && s < 12U)) ? ch_enc : 0U;
			sync[39 + s * 2U] = (uint8_t)(sv & 0xffU);
			sync[39 + s * 2U + 1U] = (uint8_t)(sv >> 8);
		}
		p = awdl_proto_put_tlv(p, end, AWDL_PROTO_TLV_SYNC_PARAMS, sync, sizeof(sync));
	}

	/* TLV 0x05: Election Parameters v1 (21 bytes) */
	{
		uint8_t e1[21];
		uint8_t *q = e1;
		memset(e1, 0, sizeof(e1));
		*q++ = 0U;                              /* flags */
		q = awdl_proto_put16(q, (uint16_t)st->election_id);
		*q++ = (uint8_t)st->distance;
		*q++ = 0U;                              /* unknown */
		memcpy(q, st->master_addr, 6); q += 6;
		q = awdl_proto_put32(q, st->master_metric);
		q = awdl_proto_put32(q, st->self_metric);
		(void)awdl_proto_put16(q, 0U);          /* pad */
		p = awdl_proto_put_tlv(p, end, AWDL_PROTO_TLV_ELECTION_V1, e1, sizeof(e1));
	}

	/* TLV 0x17: Election Parameters v2 (32 bytes, modern iOS 16+) */
	{
		uint8_t e2[32];
		uint8_t *q = e2;
		memset(e2, 0, sizeof(e2));
		memcpy(q, st->master_addr, 6); q += 6;  /* top_master_addr */
		memcpy(q, st->sync_addr, 6); q += 6;    /* sync_addr */
		q = awdl_proto_put32(q, st->master_counter);
		q = awdl_proto_put32(q, st->distance);
		q = awdl_proto_put32(q, st->master_metric);
		q = awdl_proto_put32(q, st->self_metric);
		q = awdl_proto_put32(q, st->self_counter);
		p = awdl_proto_put_tlv(p, end, AWDL_PROTO_TLV_ELECTION_V2, e2, sizeof(e2));
	}

	/* TLV 0x07: Channel Sequence (38 bytes: 6B header + 16x2B OPCLASS slots) */
	{
		uint8_t cseq[38];
		memset(cseq, 0, sizeof(cseq));
		cseq[0] = 15U;
		cseq[1] = AWDL_PROTO_CHAN_ENC_OPCLASS;
		cseq[2] = 0U;
		cseq[3] = 3U;
		cseq[4] = 0xffU; cseq[5] = 0xffU;
		for (unsigned s = 0; s < 16U; s++) {
			uint16_t sv = (s < 4U || (s >= 8U && s < 12U)) ? ch_enc : 0U;
			cseq[6 + s * 2U] = (uint8_t)(sv & 0xffU);
			cseq[6 + s * 2U + 1U] = (uint8_t)(sv >> 8);
		}
		p = awdl_proto_put_tlv(p, end, AWDL_PROTO_TLV_CHANSEQ, cseq, sizeof(cseq));
	}

	/* TLV 0x0c: Data Path State (16 bytes) */
	{
		uint8_t dp[16];
		memset(dp, 0, sizeof(dp));
		dp[0] = 0x03U; dp[1] = 0x80U;
		dp[2] = 'U'; dp[3] = 'S'; dp[4] = 0x04U;
		dp[5] = (st->chan == 6U) ? 0x01U : (st->chan == 44U ? 0x02U : 0x04U);
		memcpy(dp + 8, st->mac, 6);
		p = awdl_proto_put_tlv(p, end, AWDL_PROTO_TLV_DATAPATH, dp, sizeof(dp));
	}

	/* TLV 0x10: Synchronization Tree (6B when master, 12B when slave) */
	if (st->is_master) {
		p = awdl_proto_put_tlv(p, end, AWDL_PROTO_TLV_SYNCTREE, st->master_addr, 6U);
	} else {
		uint8_t tree[12];
		memcpy(tree, st->master_addr, 6);
		memcpy(tree + 6, st->mac, 6);
		p = awdl_proto_put_tlv(p, end, AWDL_PROTO_TLV_SYNCTREE, tree, 12U);
	}

	/* TLV 0x15: Version (2 bytes: v1.0, device_class=iOS 0x02) */
	{
		uint8_t ver[2] = { AWDL_PROTO_VERSION_1_0, 0x02U };
		p = awdl_proto_put_tlv(p, end, AWDL_PROTO_TLV_VERSION, ver, sizeof(ver));
	}

	return p != NULL ? (uint32_t)(p - buf) : 0U;
}

/* Parse an incoming 802.11 Apple AWDL Action Frame (starting at 802.11 MAC header). */
static inline bool
awdl_proto_parse_af(const uint8_t *f, uint32_t flen, uint8_t rx_chan_hint,
    struct awdl_proto_parsed_af *out)
{
	const uint8_t *body, *end;

	if (f == NULL || out == NULL || flen < 40U) {
		return false;
	}
	if ((f[0] & 0xfcU) != 0xd0U) {          /* Mgmt Action */
		return false;
	}
	if (f[24] != AWDL_PROTO_ACTION_VENDOR) {
		return false;
	}
	if (memcmp(f + 25, awdl_proto_oui, 3) != 0) {
		return false;
	}
	if (f[28] != AWDL_PROTO_TYPE) {
		return false;
	}
	uint8_t subtype = f[30];
	if (subtype != AWDL_PROTO_SUBTYPE_PSF && subtype != AWDL_PROTO_SUBTYPE_MIF) {
		return false;
	}

	memset(out, 0, sizeof(*out));
	out->version = f[29];
	out->subtype = subtype;
	memcpy(out->sa, f + 10, 6);
	memcpy(out->bssid, f + 16, 6);
	memcpy(out->master_addr, out->sa, 6);
	memcpy(out->sync_addr, out->sa, 6);
	out->phy_tx_time = awdl_proto_rd32(f + 32);
	out->target_tx_time = awdl_proto_rd32(f + 36);
	out->channel = rx_chan_hint != 0U ? rx_chan_hint : 6U;

	body = f + 40;
	end = f + flen;
	while (body + 3 <= end) {
		uint8_t t = body[0];
		uint16_t l = awdl_proto_rd16(body + 1);
		body += 3;
		if (body + l > end) {
			break;
		}
		if (t == AWDL_PROTO_TLV_SYNC_PARAMS && l >= 27U) {
			out->has_sync = true;
			if (body[3] != 0U) out->channel = body[3];
			else if (body[0] != 0U) out->channel = body[0];
			if (!out->has_elec_v2) {
				memcpy(out->master_addr, body + 21, 6);
			}
			if (l >= 31U) {
				out->aw_seq = awdl_proto_rd16(body + 29);
			}
		} else if (t == AWDL_PROTO_TLV_ELECTION_V1 && l >= 19U) {
			out->has_elec_v1 = true;
			out->election_id = awdl_proto_rd16(body + 1);
			if (!out->has_elec_v2) {
				out->distance = body[3];
				memcpy(out->master_addr, body + 5, 6);
				out->master_metric = awdl_proto_rd32(body + 11);
				out->self_metric = awdl_proto_rd32(body + 15);
			}
		} else if (t == AWDL_PROTO_TLV_ELECTION_V2 && l >= 28U) {
			/* Modern iOS 16 Election v2 takes precedence over v1 */
			out->has_elec_v2 = true;
			memcpy(out->master_addr, body, 6);
			memcpy(out->sync_addr, body + 6, 6);
			out->master_counter = awdl_proto_rd32(body + 12);
			out->distance = awdl_proto_rd32(body + 16);
			out->master_metric = awdl_proto_rd32(body + 20);
			out->self_metric = awdl_proto_rd32(body + 24);
		} else if (t == AWDL_PROTO_TLV_CHANSEQ && l >= 8U) {
			out->has_chanseq = true;
			uint8_t enc = body[1];
			uint8_t ch = awdl_proto_chan_decode(awdl_proto_rd16(body + 6), enc);
			if (ch != 0U && !out->has_sync) {
				out->channel = ch;
			}
		} else if (t == AWDL_PROTO_TLV_DATAPATH && l >= 14U) {
			out->has_datapath = true;
		} else if (t == AWDL_PROTO_TLV_VERSION && l >= 2U) {
			out->has_version = true;
			out->peer_version = body[0];
			out->device_class = body[1];
		}
		body += l;
	}
	return true;
}

/* Run Apple AWDL master election across active peers (expires stale peers > 6000ms). */
static inline uint32_t
awdl_proto_run_election(struct awdl_proto_state *st, uint64_t now_ms)
{
	uint8_t best_addr[6];
	uint8_t best_sync[6];
	uint32_t best_metric = st->self_metric;
	uint32_t best_counter = st->self_counter;
	uint32_t best_dist = 0U;
	bool self_wins = true;
	uint32_t active = 0U;

	memcpy(best_addr, st->mac, 6);
	memcpy(best_sync, st->mac, 6);
	for (unsigned i = 0; i < AWDL_PROTO_MAX_PEERS; i++) {
		struct awdl_proto_peer *pr = &st->peers[i];
		if (!pr->used) {
			continue;
		}
		if (now_ms >= pr->last_ms && now_ms - pr->last_ms > AWDL_PROTO_PEER_EXPIRE_MS) {
			pr->used = false;
			continue;
		}
		active++;
		if (pr->master_metric > best_metric ||
		    (pr->master_metric == best_metric && memcmp(pr->master_addr, best_addr, 6) > 0)) {
			best_metric = pr->master_metric;
			best_counter = pr->master_counter;
			memcpy(best_addr, pr->master_addr, 6);
			memcpy(best_sync, pr->mac, 6);
			best_dist = pr->distance + 1U;
			self_wins = false;
		}
	}
	memcpy(st->master_addr, best_addr, 6);
	memcpy(st->sync_addr, self_wins ? st->mac : best_sync, 6);
	st->master_metric = best_metric;
	st->master_counter = best_counter;
	st->distance = self_wins ? 0U : best_dist;
	st->is_master = self_wins;
	return active;
}

/* Insert or update a peer from a parsed Action Frame; returns true if peer is newly discovered. */
static inline bool
awdl_proto_peer_update(struct awdl_proto_state *st, const struct awdl_proto_parsed_af *af,
    int16_t rssi, uint64_t now_ms, uint32_t *active_out)
{
	int slot = -1;
	int oldest_slot = 0;
	uint64_t oldest_ms = UINT64_MAX;
	bool is_new = false;

	if (memcmp(af->sa, st->mac, 6) == 0) {
		uint32_t active = awdl_proto_run_election(st, now_ms);
		if (active_out != NULL) *active_out = active;
		return false;
	}
	for (unsigned i = 0; i < AWDL_PROTO_MAX_PEERS; i++) {
		if (st->peers[i].used && memcmp(st->peers[i].mac, af->sa, 6) == 0) {
			slot = (int)i;
			break;
		}
		if (!st->peers[i].used && slot < 0) {
			slot = (int)i;
		}
		if (st->peers[i].used && st->peers[i].last_ms < oldest_ms) {
			oldest_ms = st->peers[i].last_ms;
			oldest_slot = (int)i;
		}
	}
	if (slot < 0) {
		/* Table full: evict least-recently-heard peer */
		slot = oldest_slot;
		st->peers[slot].used = false;
	}
	is_new = !st->peers[slot].used;
	st->peers[slot].used = true;
	memcpy(st->peers[slot].mac, af->sa, 6);
	memcpy(st->peers[slot].master_addr, af->master_addr, 6);
	memcpy(st->peers[slot].sync_addr, af->sync_addr, 6);
	st->peers[slot].master_metric = af->master_metric != 0U ? af->master_metric : 60U;
	st->peers[slot].self_metric = af->self_metric != 0U ? af->self_metric : 60U;
	st->peers[slot].master_counter = af->master_counter;
	st->peers[slot].distance = af->distance;
	st->peers[slot].rssi = rssi;
	st->peers[slot].channel = af->channel != 0U ? af->channel : 6U;
	st->peers[slot].version = af->peer_version;
	st->peers[slot].device_class = af->device_class;
	st->peers[slot].aw_seq = af->aw_seq;
	st->peers[slot].last_ms = now_ms;

	uint32_t active = awdl_proto_run_election(st, now_ms);
	if (active_out != NULL) *active_out = active;
	return is_new;
}

/*
 * Encapsulate an Ethernet frame (e.g. IPv6 0x86dd) into an 802.11 Apple AWDL Data frame:
 *   24B 802.11 Data (ToDS=0/FromDS=0) + 8B Apple LLC/SNAP + 8B AWDL Data hdr + payload.
 * Returns total 802.11 frame length, or 0 on error.
 */
static inline uint32_t
awdl_proto_encap_eth(struct awdl_proto_state *st, const uint8_t *eth, uint32_t eth_len,
    uint8_t *out80211, uint32_t out_cap)
{
	uint32_t payload_len;
	uint16_t etype, dseq;
	uint8_t *p;

	if (st == NULL || eth == NULL || out80211 == NULL ||
	    eth_len <= AWDL_PROTO_ETHER_HDR_LEN ||
	    eth_len > AWDL_PROTO_ETHER_HDR_LEN + AWDL_PROTO_MTU) {
		return 0U;
	}
	payload_len = eth_len - AWDL_PROTO_ETHER_HDR_LEN;
	if (40U + payload_len > out_cap) {
		return 0U;
	}
	etype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);
	dseq = ++st->data_seq;

	memset(out80211, 0, 40U);
	out80211[0] = 0x08U; out80211[1] = 0x00U;       /* Data, IBSS/P2P */
	memcpy(out80211 + 4, eth, 6);                   /* A1 = DA */
	memcpy(out80211 + 10, st->mac, 6);              /* A2 = SA (awdl0 MAC) */
	memcpy(out80211 + 16, awdl_proto_bssid, 6);     /* A3 = 00:25:00:ff:94:73 */
	p = out80211 + 24;
	memcpy(p, awdl_proto_snap, 8);
	p += 8;
	p[0] = 0x03U; p[1] = 0x04U;                     /* AWDL Data magic/version */
	p[2] = (uint8_t)(dseq & 0xffU);
	p[3] = (uint8_t)(dseq >> 8);
	p[4] = 0x00U; p[5] = 0x00U;
	p[6] = (uint8_t)(etype >> 8);                   /* EtherType BE16 (0x86dd) */
	p[7] = (uint8_t)(etype & 0xffU);
	p += 8;
	memcpy(p, eth + AWDL_PROTO_ETHER_HDR_LEN, payload_len);
	return 40U + payload_len;
}

/*
 * Decapsulate an incoming WCN3990 frame (DECAP_RAW=0, DECAP_NATIVE_WIFI=1, or DECAP_8023=3)
 * carrying Apple AWDL LLC/SNAP (aa:aa:03:00:17:f2:08:00) into an Ethernet frame.
 * Returns total Ethernet length (>14) if matched and decapsulated, or 0 if not an AWDL frame
 * (so non-AWDL en0 frames pass through untouched!).
 */
static inline uint32_t
awdl_proto_decap_80211(const uint8_t *f, uint32_t len, uint32_t decap, uint32_t hdr,
    uint8_t *eth_out, uint32_t eth_cap, uint16_t *etype_out, uint16_t *dseq_out)
{
	const uint8_t *da, *sa, *snap, *body;
	uint32_t blen;
	uint16_t etype, dseq;

	if (f == NULL || eth_out == NULL) {
		return 0U;
	}
	if (decap == AWDL_PROTO_DECAP_RAW || decap == AWDL_PROTO_DECAP_NATIVE_WIFI) {
		if (hdr < 24U || len < hdr + 16U || (f[0] & 0x0cU) != 0x08U) {
			return 0U;
		}
		snap = f + hdr;
		if (memcmp(snap, awdl_proto_snap, 8) != 0) {
			return 0U;
		}
		da = f + 4;
		sa = f + 10;
	} else if (decap == AWDL_PROTO_DECAP_8023) {
		if (hdr != 14U || len < 14U + 16U) {
			return 0U;
		}
		snap = f + 14;
		if (memcmp(snap, awdl_proto_snap, 8) != 0) {
			return 0U;
		}
		da = f;
		sa = f + 6;
	} else {
		return 0U;
	}

	/* Verify AWDL Data header: 8B after LLC/SNAP; magic bytes 03 04 or version 03 xx */
	if (snap[8] != 0x03U) {
		return 0U;
	}
	dseq = awdl_proto_rd16(snap + 10);
	etype = (uint16_t)(((uint16_t)snap[14] << 8) | snap[15]);
	body = snap + 16;
	blen = len - (uint32_t)(body - f);
	if (blen == 0U || blen > AWDL_PROTO_MTU || AWDL_PROTO_ETHER_HDR_LEN + blen > eth_cap) {
		return 0U;
	}

	memcpy(eth_out, da, 6);
	memcpy(eth_out + 6, sa, 6);
	eth_out[12] = (uint8_t)(etype >> 8);
	eth_out[13] = (uint8_t)(etype & 0xffU);
	memcpy(eth_out + AWDL_PROTO_ETHER_HDR_LEN, body, blen);
	if (etype_out != NULL) *etype_out = etype;
	if (dseq_out != NULL) *dseq_out = dseq;
	return AWDL_PROTO_ETHER_HDR_LEN + blen;
}

#endif /* _SYS_VAYU_WIFI_AWDL_PROTO_H_ */
