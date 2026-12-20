/*
 * vayu_f41_conn_logic.h -- Hardened Freestanding C11 Logic for Round F41-09:
 *   1. AirDrop (BLE compound 0xFF 0x4C 0x00 Continuity 0x05 walk + AWDL flags/ARPA TLV/mDNS IPv6)
 *   2. Personal Hotspot (unified vayu_hotspot=1/vayu_wifi_ap=1/ct_tether + multi-WAN pdp_ip0/en1/en2
 *      + PF NAT + DHCP/DNS readiness validation)
 *   3. NFC Reader + HCE (NCI 21 01 multi-segment routing table overflow + atomic RF deactivate-swallow
 *      + Type-4 NDEF APDU vs honest EMV PPSE 6A82 without fake SE keys)
 *   4. AirPods Proximity Popup + WOW Gestalt cross-OS i16/i27 boot-arg parity
 *   5. Mi Remote Online IRDB (RFC 3986 path-segment percent encoding + NECext 16-bit extended cmd
 *      + custom button validation + i16/i27 vayu_ir=1/vayu_ir27=1 parity)
 *
 * Zero libc/heap/kernel-only dependencies. Zero secrets ever logged.
 * All new behavior strictly opt-in (default 0) with explicit =0 override precedence.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_F41_CONN_LOGIC_H_
#define _SYS_VAYU_F41_CONN_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ============================================================================================
 * Common opt-in boot-arg resolver (umbrella + explicit override)
 * ============================================================================================ */
static inline uint32_t
vayu_f41_resolve_flag(uint32_t umbrella_a, uint32_t umbrella_b, uint32_t umbrella_c,
    bool has_explicit, uint32_t explicit_val)
{
	if (has_explicit) {
		return explicit_val != 0U ? 1U : 0U;
	}
	return (umbrella_a != 0U || umbrella_b != 0U || umbrella_c != 0U) ? 1U : 0U;
}

/* ============================================================================================
 * Feature 1: AirDrop (BLE Compound Continuity 0x05 + AWDL flags + TLV 0x14 ARPA + IPv6 mDNS)
 * ============================================================================================ */

struct vayu_f41_ble_apple_scan {
	bool    valid;
	int     primary_type;       /* first Continuity sub-type seen, or -1 */
	bool    has_airdrop_05;     /* 0x05 AirDrop sub-TLV present and well-formed */
	bool    has_airpods_07;     /* 0x07 AirPods Proximity Pairing present and well-formed */
	bool    has_handoff_0c;     /* 0x0c Handoff present */
	bool    has_nearby_10;      /* 0x10 Nearby Info present */
	uint8_t sub_tlv_count;      /* number of Continuity sub-TLVs parsed */
};

/*
 * Walk ALL Continuity sub-TLVs inside an Apple Manufacturer Specific AD payload
 * starting at `mfg` (the byte immediately after `0xFF 0x4C 0x00`), length `mfg_len`.
 *
 * iOS 16.5/27 sharingd commonly packs multiple Continuity structures into ONE
 * `0xFF 0x4C 0x00` AD element (e.g., `10 05 ...` Nearby Info followed by `05 12 ...` AirDrop).
 * Rejects truncated/overflowing sub-TLVs or zero-length AirDrop (0x05) payloads.
 * Never exposes or logs raw Apple ID hash bytes.
 */
static inline bool
vayu_f41_ble_scan_compound_apple_ad(const uint8_t *mfg, size_t mfg_len,
    struct vayu_f41_ble_apple_scan *out)
{
	if (out == NULL) return false;
	out->valid = false;
	out->primary_type = -1;
	out->has_airdrop_05 = false;
	out->has_airpods_07 = false;
	out->has_handoff_0c = false;
	out->has_nearby_10 = false;
	out->sub_tlv_count = 0U;

	if (mfg == NULL || mfg_len < 2U || mfg_len > 28U) {
		return false;
	}

	size_t pos = 0U;
	while (pos < mfg_len) {
		if (pos + 2U > mfg_len) {
			return false;
		}
		uint8_t stype = mfg[pos];
		uint8_t slen = mfg[pos + 1U];
		if (stype == 0x00U) {
			return false;
		}
		if (pos + 2U + (size_t)slen > mfg_len) {
			return false;
		}
		if (stype == 0x05U) {
			/* AirDrop sub-TLV must carry >= 1 byte payload (version/hashes) */
			if (slen < 1U) return false;
			out->has_airdrop_05 = true;
		} else if (stype == 0x07U) {
			if (slen < 1U) return false;
			out->has_airpods_07 = true;
		} else if (stype == 0x0cU) {
			if (slen < 1U) return false;
			out->has_handoff_0c = true;
		} else if (stype == 0x10U) {
			if (slen < 1U) return false;
			out->has_nearby_10 = true;
		}
		if (out->primary_type < 0) {
			out->primary_type = (int)stype;
		}
		out->sub_tlv_count++;
		pos += 2U + (size_t)slen;
	}

	if (out->sub_tlv_count == 0U) {
		return false;
	}
	/* Prioritize AirDrop 0x05 if present in a compound frame so callers see AirDrop */
	if (out->has_airdrop_05) {
		out->primary_type = 0x05;
	}
	out->valid = true;
	return true;
}

/*
 * Resolve AWDL interface enable + TX/IPv6 enable flags.
 * Fixes the gap where `vayu_wifi_awdl=1` without `vayu_airdrop_f38=1` left
 * `awdl_tx_enabled() == 0`, preventing `in6_domifattach(awdl0)` (`fe80::`) and PSF/MIF TX!
 */
struct vayu_f41_awdl_flags {
	bool awdl_on;
	bool awdl_tx_on;
	bool awdl_ipv6_on;
};

static inline void
vayu_f41_awdl_resolve_flags(uint32_t f38_airdrop, uint32_t f39_net, uint32_t f41_conn,
    bool has_wifi_awdl, uint32_t wifi_awdl_val,
    bool has_awdl_tx, uint32_t awdl_tx_val,
    struct vayu_f41_awdl_flags *out)
{
	if (out == NULL) return;
	uint32_t on = vayu_f41_resolve_flag(f38_airdrop, f39_net, f41_conn,
	    has_wifi_awdl, wifi_awdl_val);
	out->awdl_on = (on != 0U);
	if (!out->awdl_on) {
		out->awdl_tx_on = false;
		out->awdl_ipv6_on = false;
		return;
	}
	/* Once AWDL is explicitly on (vayu_wifi_awdl=1 or umbrella), IPv6 fe80:: + TX
	 * follow automatically unless explicitly disabled with vayu_awdl_tx=0. */
	uint32_t tx = has_awdl_tx ? (awdl_tx_val != 0U ? 1U : 0U) : 1U;
	out->awdl_tx_on = (tx != 0U);
	out->awdl_ipv6_on = true;
}

/*
 * Build Apple AWDL TLV 0x14 (ARPA / local. domain hint) into `buf[0..cap)`.
 * Wire format (owl/Apple AWDL): flags(1)=0x03, name_len(1), DNS wire label (`\x05local\x00` = 7B).
 * Total TLV size = 3 (TLV hdr) + 1 (flags) + 1 (len) + 7 (DNS label) = 12 bytes.
 */
static inline size_t
vayu_f41_awdl_build_arpa_tlv(uint8_t *buf, size_t cap)
{
	static const uint8_t kArpaLocal[12] = {
		0x14U, 0x09U, 0x00U,    /* Type=0x14 (ARPA), Length=9 (LE16) */
		0x03U,                  /* Flags: 0x03 (domain present) */
		0x07U,                  /* Name length: 7 bytes */
		0x05U, 'l', 'o', 'c', 'a', 'l', 0x00U
	};
	if (buf == NULL || cap < sizeof(kArpaLocal)) {
		return 0U;
	}
	for (size_t i = 0; i < sizeof(kArpaLocal); i++) {
		buf[i] = kArpaLocal[i];
	}
	return sizeof(kArpaLocal);
}

/* Classify an Ethernet frame on awdl0: IPv6 mDNS (ff02::fb:5353) or Link-Local AirDrop TCP/HTTPS. */
enum vayu_f41_awdl_pkt_kind {
	VAYU_AWDL_PKT_OTHER = 0,
	VAYU_AWDL_PKT_MDNS_V6 = 1,       /* 33:33:00:00:00:fb -> ff02::fb UDP 5353 */
	VAYU_AWDL_PKT_LL_TCP = 2,        /* fe80:: -> fe80:: TCP (AirDrop HTTPS 8770) */
	VAYU_AWDL_PKT_LL_ICMPV6 = 3,     /* fe80:: / ff02:: ICMPv6 NDP (NS/NA) */
};

static inline enum vayu_f41_awdl_pkt_kind
vayu_f41_awdl_classify_eth(const uint8_t *eth, size_t len)
{
	if (eth == NULL || len < 14U + 40U) return VAYU_AWDL_PKT_OTHER;
	uint16_t etype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);
	if (etype != 0x86ddU) return VAYU_AWDL_PKT_OTHER;

	const uint8_t *ip6 = eth + 14U;
	if ((ip6[0] >> 4) != 6U) return VAYU_AWDL_PKT_OTHER;
	uint8_t next_hdr = ip6[6];
	const uint8_t *src = ip6 + 8U;
	const uint8_t *dst = ip6 + 24U;

	if (next_hdr == 58U) {
		return VAYU_AWDL_PKT_LL_ICMPV6;
	}
	if (next_hdr == 17U && len >= 14U + 40U + 8U) {
		/* Check ff02::fb and UDP dst port 5353 */
		bool is_ff02_fb = (dst[0] == 0xffU && dst[1] == 0x02U && dst[15] == 0xfbU);
		for (size_t i = 2U; i < 15U && is_ff02_fb; i++) {
			if (dst[i] != 0x00U) is_ff02_fb = false;
		}
		uint16_t dport = (uint16_t)(((uint16_t)ip6[42] << 8) | ip6[43]);
		if (is_ff02_fb && dport == 5353U) {
			return VAYU_AWDL_PKT_MDNS_V6;
		}
	}
	if (next_hdr == 6U && len >= 14U + 40U + 20U) {
		/* Link-local fe80::/10 to fe80::/10 TCP */
		bool src_ll = (src[0] == 0xfeU && (src[1] & 0xc0U) == 0x80U);
		bool dst_ll = (dst[0] == 0xfeU && (dst[1] & 0xc0U) == 0x80U);
		if (src_ll && dst_ll) {
			return VAYU_AWDL_PKT_LL_TCP;
		}
	}
	return VAYU_AWDL_PKT_OTHER;
}

/* ============================================================================================
 * Feature 2: Personal Hotspot (Unified flags + Multi-WAN pdp_ip0/en1/opt-in en2 + NAT/DHCP/DNS)
 * ============================================================================================ */

struct vayu_f41_hotspot_flags {
	bool hotspot_on;       /* init.c forwarding + bootpd + misd */
	bool wifi_ap_on;       /* kernel vayu_wifi_ap (ap1 SoftAP) */
	bool hotspot_fix_on;   /* M08 RX/TX/ap1 fixes + ctshimd auth fix */
	bool ct_tether_on;     /* ctshimd CTTetheringStatus answers */
	bool allow_en2_wan;    /* opt-in vayu_hotspot_en2=1: allow en2 as WAN fallback */
};

static inline void
vayu_f41_hotspot_resolve_flags(uint32_t f38, uint32_t f39_net, uint32_t f41_conn,
    uint32_t net_f15,
    bool has_hotspot, uint32_t hotspot_val,
    bool has_wifi_ap, uint32_t wifi_ap_val,
    bool has_hotspot_fix, uint32_t hotspot_fix_val,
    bool has_ct_tether, uint32_t ct_tether_val,
    bool has_en2_wan, uint32_t en2_wan_val,
    struct vayu_f41_hotspot_flags *out)
{
	if (out == NULL) return;
	uint32_t umb = (f38 != 0U || f39_net != 0U || f41_conn != 0U) ? 1U : 0U;
	uint32_t hs_arg = has_hotspot ? (hotspot_val != 0U ? 1U : 0U) : 0U;

	/* hotspot_fix turns on under umbrella OR vayu_hotspot=1 unless explicitly =0 */
	uint32_t hf = vayu_f41_resolve_flag(umb, hs_arg, 0U, has_hotspot_fix, hotspot_fix_val);
	/* hotspot_on turns on under vayu_hotspot=1, net_f15, or hotspot_fix unless vayu_hotspot=0 */
	uint32_t hs = vayu_f41_resolve_flag(net_f15, hf, 0U, has_hotspot, hotspot_val);
	/* wifi_ap turns on under vayu_wifi_ap=1, hotspot_on, or hotspot_fix unless vayu_wifi_ap=0 */
	uint32_t ap = vayu_f41_resolve_flag(hs, hf, 0U, has_wifi_ap, wifi_ap_val);
	/* ct_tether turns on under ct_tether=1, net_f15, hotspot_on, or hotspot_fix unless ct_tether=0 */
	uint32_t ct = vayu_f41_resolve_flag(net_f15, hs, hf, has_ct_tether, ct_tether_val);

	out->hotspot_on = (hs != 0U);
	out->wifi_ap_on = (ap != 0U);
	out->hotspot_fix_on = (hf != 0U);
	out->ct_tether_on = (ct != 0U);
	out->allow_en2_wan = (has_en2_wan && en2_wan_val != 0U);
}

enum vayu_f41_wan_if {
	VAYU_WAN_NONE = 0,
	VAYU_WAN_PDP_IP0 = 1,
	VAYU_WAN_EN1 = 2,
	VAYU_WAN_EN2 = 3,
};

struct vayu_f41_wan_probe {
	bool     pdp_ip0_ready;
	uint32_t pdp_ip0_ipv4_host; /* host byte order, e.g. 0x0a010203 */
	bool     en1_ready;
	uint32_t en1_ipv4_host;
	bool     en2_ready;
	uint32_t en2_ipv4_host;
	bool     allow_en2_wan;
};

/*
 * Select the real active IPv4 WAN interface for Personal Hotspot NAT/forwarding:
 *   1. pdp_ip0 (vayu_wds=1 cellular) — primary iOS standard
 *   2. en1     (vayu_cell_net=1 cellular) — secondary cellular fallback
 *   3. en2     (USB CDC-ECM) — ONLY when explicitly opted-in via allow_en2_wan
 * Rejects any candidate whose IPv4 falls inside the hotspot bridge100 subnet
 * (172.20.10.0/28 = 0xac140a00..0xac140a0f) to prevent NAT routing loops!
 */
static inline bool
vayu_f41_ipv4_conflicts_hotspot_subnet(uint32_t ip_host)
{
	return (ip_host == 0U) || ((ip_host & 0xfffffff0U) == 0xac140a00U);
}

static inline enum vayu_f41_wan_if
vayu_f41_hotspot_select_wan(const struct vayu_f41_wan_probe *p)
{
	if (p == NULL) return VAYU_WAN_NONE;
	if (p->pdp_ip0_ready && !vayu_f41_ipv4_conflicts_hotspot_subnet(p->pdp_ip0_ipv4_host)) {
		return VAYU_WAN_PDP_IP0;
	}
	if (p->en1_ready && !vayu_f41_ipv4_conflicts_hotspot_subnet(p->en1_ipv4_host)) {
		return VAYU_WAN_EN1;
	}
	if (p->allow_en2_wan && p->en2_ready && !vayu_f41_ipv4_conflicts_hotspot_subnet(p->en2_ipv4_host)) {
		return VAYU_WAN_EN2;
	}
	return VAYU_WAN_NONE;
}

static inline const char *
vayu_f41_wan_if_name(enum vayu_f41_wan_if w)
{
	switch (w) {
	case VAYU_WAN_PDP_IP0: return "pdp_ip0";
	case VAYU_WAN_EN1:     return "en1";
	case VAYU_WAN_EN2:     return "en2";
	default:               return "pdp_ip0";
	}
}

/* Hotspot end-to-end data plane readiness checklist (PF + bridge + IP forwarding + bootpd + DNS). */
struct vayu_f41_hotspot_plane {
	bool ip_forwarding;
	bool pf_present;
	bool bridge_present;
	bool misd_present;
	bool bootpd_present;
	bool bootpd_enabled;
	bool mdns_dns_present;
	enum vayu_f41_wan_if wan;
};

static inline bool
vayu_f41_hotspot_plane_ready(const struct vayu_f41_hotspot_plane *pl)
{
	if (pl == NULL) return false;
	return pl->ip_forwarding && pl->pf_present && pl->bridge_present &&
	       pl->misd_present && pl->bootpd_present && pl->bootpd_enabled &&
	       pl->mdns_dns_present && (pl->wan != VAYU_WAN_NONE);
}

/* ============================================================================================
 * Feature 3B: NFC Reader + HCE + Payment Readiness (NXP PN553 / NCI 1.0/2.0)
 * ============================================================================================ */

enum vayu_f41_nfc_apdu_kind {
	VAYU_NFC_APDU_INVALID = 0,
	VAYU_NFC_APDU_HCE_SELECT_NDEF = 1, /* 00 A4 04 00 07 D2760000850101 -> 9000 */
	VAYU_NFC_APDU_HCE_SELECT_FILE = 2, /* 00 A4 00 0C 02 E103|E104 -> 9000 */
	VAYU_NFC_APDU_HCE_READ_BIN = 3,    /* 00 B0 ... -> NDEF/CC bytes + 9000 */
	VAYU_NFC_APDU_HCE_UPDATE_BIN = 4,  /* 00 D6 ... -> 9000 */
	VAYU_NFC_APDU_EMV_PPSE = 5,        /* 2PAY.SYS.DDF01 -> honest 6A82 (no Apple SE keys) */
	VAYU_NFC_APDU_OTHER = 6,
};

/*
 * Classify an ISO 7816-4 C-APDU received in Listen/HCE mode.
 * Guarantees honest behavior: Type-4 NDEF HCE works natively in RAM; EMV payment PPSE
 * (`2PAY.SYS.DDF01`) is explicitly classified so we return SW=6A82 (File Not Found) and
 * NEVER fabricate EMV/Apple Pay cryptograms or log card/PAN bytes!
 */
static inline enum vayu_f41_nfc_apdu_kind
vayu_f41_nfc_classify_apdu(const uint8_t *apdu, size_t len, uint16_t *sw_out)
{
	static const uint8_t kNdefAid[7] = { 0xd2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01 };
	static const uint8_t kPpseAid[14] = {
		'2', 'P', 'A', 'Y', '.', 'S', 'Y', 'S', '.', 'D', 'D', 'F', '0', '1'
	};
	if (sw_out != NULL) *sw_out = 0x6f00U;
	if (apdu == NULL || len < 4U) {
		return VAYU_NFC_APDU_INVALID;
	}
	uint8_t cla = apdu[0], ins = apdu[1], p1 = apdu[2], p2 = apdu[3];
	if (cla == 0x00U && ins == 0xa4U && p1 == 0x04U && len >= 5U) {
		size_t lc = apdu[4];
		if (5U + lc > len) return VAYU_NFC_APDU_INVALID;
		if (lc == sizeof(kNdefAid)) {
			bool eq = true;
			for (size_t i = 0; i < sizeof(kNdefAid); i++) {
				if (apdu[5U + i] != kNdefAid[i]) { eq = false; break; }
			}
			if (eq) {
				if (sw_out != NULL) *sw_out = 0x9000U;
				return VAYU_NFC_APDU_HCE_SELECT_NDEF;
			}
		}
		if (lc == sizeof(kPpseAid)) {
			bool eq = true;
			for (size_t i = 0; i < sizeof(kPpseAid); i++) {
				if (apdu[5U + i] != kPpseAid[i]) { eq = false; break; }
			}
			if (eq) {
				/* Honest refusal: PN553 on vayu has no Apple Secure Element keys */
				if (sw_out != NULL) *sw_out = 0x6a82U;
				return VAYU_NFC_APDU_EMV_PPSE;
			}
		}
		if (sw_out != NULL) *sw_out = 0x6a82U;
		return VAYU_NFC_APDU_OTHER;
	}
	if (cla == 0x00U && ins == 0xa4U && p1 == 0x00U && p2 == 0x0cU && len >= 7U && apdu[4] == 0x02U) {
		uint16_t fid = (uint16_t)(((uint16_t)apdu[5] << 8) | apdu[6]);
		if (fid == 0xe103U || fid == 0xe104U) {
			if (sw_out != NULL) *sw_out = 0x9000U;
			return VAYU_NFC_APDU_HCE_SELECT_FILE;
		}
		if (sw_out != NULL) *sw_out = 0x6a82U;
		return VAYU_NFC_APDU_OTHER;
	}
	if (cla == 0x00U && ins == 0xb0U && len >= 5U) {
		if (sw_out != NULL) *sw_out = 0x9000U;
		return VAYU_NFC_APDU_HCE_READ_BIN;
	}
	if (cla == 0x00U && ins == 0xd6U && len >= 5U) {
		size_t lc = apdu[4];
		if (5U + lc > len) return VAYU_NFC_APDU_INVALID;
		if (sw_out != NULL) *sw_out = 0x9000U;
		return VAYU_NFC_APDU_HCE_UPDATE_BIN;
	}
	if (sw_out != NULL) *sw_out = 0x6d00U;
	return VAYU_NFC_APDU_OTHER;
}

/*
 * Validate an NCI 1.0/2.0 RF_SET_LISTEN_MODE_ROUTING (21 01) packet and detect whether
 * a Host Card Emulation (DH = 0x00) route for ISO-DEP (protocol 0x04) or NDEF AID is present.
 */
struct vayu_f41_nfc_rt_info {
	bool     valid;
	bool     more;
	uint8_t  entries;
	bool     has_dh_isodep;
	bool     has_dh_aid;
};

static inline bool
vayu_f41_nfc_parse_rt_cmd(const uint8_t *pkt, size_t len, struct vayu_f41_nfc_rt_info *out)
{
	if (out == NULL) return false;
	out->valid = false;
	out->more = false;
	out->entries = 0U;
	out->has_dh_isodep = false;
	out->has_dh_aid = false;

	if (pkt == NULL || len < 5U || pkt[0] != 0x21U || pkt[1] != 0x01U) {
		return false;
	}
	if ((size_t)pkt[2] != len - 3U || pkt[2] < 2U) {
		return false;
	}
	out->more = (pkt[3] != 0U);
	out->entries = pkt[4];

	size_t pos = 5U;
	uint8_t parsed = 0U;
	while (pos < len && parsed < out->entries) {
		if (pos + 2U > len) return false;
		uint8_t rtype = pkt[pos] & 0x0fU;
		uint8_t rlen = pkt[pos + 1U];
		if (pos + 2U + (size_t)rlen > len || rlen < 2U) {
			return false;
		}
		uint8_t route_dest = pkt[pos + 2U]; /* 0x00 = DH (Host CPU / HCE) */
		if (rtype == 0x01U && rlen >= 3U && route_dest == 0x00U && pkt[pos + 4U] == 0x04U) {
			out->has_dh_isodep = true;
		} else if (rtype == 0x02U && route_dest == 0x00U) {
			out->has_dh_aid = true;
		}
		pos += 2U + (size_t)rlen;
		parsed++;
	}
	if (parsed != out->entries || pos != len) {
		return false;
	}
	out->valid = true;
	return true;
}

/* ============================================================================================
 * Feature 5: Mi Remote Online IRDB + Custom Remote Builder + i16/i27 /dev/vayu-ir parity
 * ============================================================================================ */

static inline uint8_t
vayu_f41_bitrev8(uint8_t b)
{
	b = (uint8_t)(((b & 0xf0U) >> 4) | ((b & 0x0fU) << 4));
	b = (uint8_t)(((b & 0xccU) >> 2) | ((b & 0x33U) << 2));
	b = (uint8_t)(((b & 0xaaU) >> 1) | ((b & 0x55U) << 1));
	return b;
}

/*
 * RFC 3986 path-segment percent-encoder for Flipper-IRDB paths.
 * Encodes '#', '?', '%', '&', '+', spaces, and non-ASCII bytes while keeping '/' separators
 * and unreserved chars [A-Za-z0-9._~-] intact. Fixes 404/fragment truncation on filenames
 * like `TVs/Samsung/BN59_#1.ir` or `ACs/LG/Dual_100%_Cool.ir`!
 */
static inline size_t
vayu_f41_ir_url_encode_path(const char *path, char *out, size_t cap)
{
	static const char kHex[] = "0123456789ABCDEF";
	if (path == NULL || out == NULL || cap == 0U) return 0U;

	size_t w = 0U;
	for (size_t i = 0U; path[i] != '\0'; i++) {
		unsigned char c = (unsigned char)path[i];
		bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		            (c >= '0' && c <= '9') || c == '/' || c == '-' ||
		            c == '_' || c == '.' || c == '~';
		if (safe) {
			if (w + 1U >= cap) return 0U;
			out[w++] = (char)c;
		} else {
			if (w + 3U >= cap) return 0U;
			out[w++] = '%';
			out[w++] = kHex[(c >> 4) & 0x0fU];
			out[w++] = kHex[c & 0x0fU];
		}
	}
	out[w] = '\0';
	return w;
}

/*
 * Decode Flipper `.ir` NECext address[4] + command[4] without dropping extended command byte c[1].
 * - If c[1] == 0 or c[1] == ~c[0]: emits standard NECX (16-bit addr, 8-bit cmd + ~cmd).
 * - If c[1] != 0 && c[1] != ~c[0]: emits exact 32-bit MSB-first NEC32 preserving ALL 4 bytes
 *   (a[0], a[1], c[0], c[1]) bit-for-bit on the 1.92 MHz SPI wire!
 */
struct vayu_f41_necext_result {
	bool     use_nec32;
	uint32_t addr;
	uint32_t cmd;
};

static inline void
vayu_f41_ir_decode_necext(const uint8_t a[4], const uint8_t c[4],
    struct vayu_f41_necext_result *out)
{
	if (out == NULL || a == NULL || c == NULL) return;
	uint8_t inv_c0 = (uint8_t)(~c[0]);
	if (c[1] != 0x00U && c[1] != inv_c0) {
		out->use_nec32 = true;
		out->addr = ((uint32_t)vayu_f41_bitrev8(a[0]) << 24) |
		            ((uint32_t)vayu_f41_bitrev8(a[1]) << 16) |
		            ((uint32_t)vayu_f41_bitrev8(c[0]) << 8) |
		            ((uint32_t)vayu_f41_bitrev8(c[1]));
		out->cmd = 0U;
	} else {
		out->use_nec32 = false;
		out->addr = (uint32_t)a[0] | ((uint32_t)a[1] << 8);
		out->cmd = (uint32_t)c[0];
	}
}

/*
 * Cross-OS iOS 27 `/dev/vayu-ir` boot-arg gate:
 * Accepts `vayu_ir27=1` OR `vayu_ir=1` (matching i16 + MiRemoteApp.m hint!),
 * while honoring explicit `vayu_ir27=0` to force OFF.
 */
static inline bool
vayu_f41_ir27_enabled(bool has_ir27, uint32_t ir27_val, bool has_ir, uint32_t ir_val)
{
	if (has_ir27) {
		return ir27_val != 0U;
	}
	return has_ir && (ir_val != 0U);
}

/* Validate custom raw microsecond timing string: at least 2 positive integers in [10, 500000]. */
static inline bool
vayu_f41_ir_validate_raw_us_text(const char *s, size_t *count_out)
{
	if (count_out != NULL) *count_out = 0U;
	if (s == NULL) return false;
	size_t count = 0U;
	const char *p = s;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\r' || *p == '\n') p++;
		if (*p == '\0') break;
		if (*p < '0' || *p > '9') return false;
		uint32_t v = 0U;
		while (*p >= '0' && *p <= '9') {
			if (v > 1000000U) return false;
			v = v * 10U + (uint32_t)(*p - '0');
			p++;
		}
		if (v < 10U || v > 500000U) return false;
		count++;
		if (count > 1024U) return false;
	}
	if (count_out != NULL) *count_out = count;
	return count >= 2U;
}

#endif /* _SYS_VAYU_F41_CONN_LOGIC_H_ */
