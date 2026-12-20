/*
 * vayu_bt_adv_bridge.h -- Pure-C BLE Continuity / AirDrop advertising bridge for WCN3990.
 *
 * Translates Apple/Broadcom HCI Vendor Specific Commands (0xfce9 BD_VSC_LE_META_* and
 * 0xfd54 Broadcom Multi-Adv) into Bluetooth Core 5.x standard Legacy LE Advertising commands:
 *   - 0x2006 LE Set Advertising Parameters (15 params)
 *   - 0x2008 LE Set Advertising Data (32 params: 1B len + 31B zero-padded)
 *   - 0x2009 LE Set Scan Response Data (32 params: 1B len + 31B zero-padded)
 *   - 0x200a LE Set Advertising Enable (1 param: 0x00 or 0x01)
 *
 * Designed for both XNU kernel inclusion (bsd/dev/vayu_bt.c) and standalone C11 host unit tests.
 * Zero kernel-only dependencies; zero secret logging (never logs Apple ID hashes or raw AD bytes).
 *
 * Strictly opt-in behind boot-args `vayu_bt_adv_bridge=1|2` or umbrella `vayu_airdrop_f38=1`
 * (default 0: completely transparent).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_BT_ADV_BRIDGE_H_
#define _SYS_VAYU_BT_ADV_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* HCI packet types & opcodes */
#define VAYU_BT_H4_CMD                  0x01U
#define VAYU_BT_H4_EVT                  0x04U
#define VAYU_BT_EVT_CC                  0x0eU

#define VAYU_BT_OP_RESET                0x0c03U
#define VAYU_BT_OP_LE_SET_RAND_ADDR     0x2005U
#define VAYU_BT_OP_LE_SET_ADV_PARAMS    0x2006U
#define VAYU_BT_OP_LE_SET_ADV_DATA      0x2008U
#define VAYU_BT_OP_LE_SET_SCAN_RSP      0x2009U
#define VAYU_BT_OP_LE_SET_ADV_ENABLE    0x200aU
#define VAYU_BT_OP_LE_SET_SCAN_PARAMS   0x200bU
#define VAYU_BT_OP_LE_SET_SCAN_ENABLE   0x200cU
#define VAYU_BT_OP_APPLE_LE_META        0xfce9U
#define VAYU_BT_OP_BCM_CREATE_MADV      0xfd48U
#define VAYU_BT_OP_BCM_MULTI_ADV        0xfd54U

/* Apple 0xfce9 (BD_VSC_LE_META_*) sub-opcodes seen in iOS 16.5 bluetoothd */
#define VAYU_FCE9_SUB_ENA_FEATURES      0x01U   /* len=5: 01 <p0> <p1> <mask_lo> <mask_hi>; or >=24 multi-adv params */
#define VAYU_FCE9_SUB_SET_ADV_DATA      0x02U   /* Broadcom multi-adv set adv data */
#define VAYU_FCE9_SUB_SET_SCAN_RSP      0x03U   /* Broadcom multi-adv set scan rsp data */
#define VAYU_FCE9_SUB_SET_RAND_ADDR     0x04U   /* Broadcom multi-adv set random addr */
#define VAYU_FCE9_SUB_PCF_OR_ENABLE     0x05U   /* len<=3: multi-adv enable; len>=14: ADV_PCF_FEATURE_SEL */
#define VAYU_FCE9_SUB_PCF_CLEAR         0x1eU   /* len=1: ADV_PCF clear */
#define VAYU_FCE9_SUB_SET_ADV_EX        0x32U   /* len=54: Apple LE_META slot payload / Continuity adv */
#define VAYU_FCE9_SUB_DISABLE_SLOT      0x35U   /* len=2: Apple LE_META disable/clear slot */

/* BLE Legacy Advertising defaults tuned for Apple Continuity / AirDrop discovery */
#define VAYU_BT_ADV_INT_MIN_DEFAULT     0x00a0U /* 100 ms (160 * 0.625 ms) */
#define VAYU_BT_ADV_INT_MAX_DEFAULT     0x00f0U /* 150 ms (240 * 0.625 ms) */
#define VAYU_BT_ADV_INT_MIN_BOUND       0x0020U /* 20 ms (Core 5.x minimum) */
#define VAYU_BT_ADV_INT_MAX_BOUND       0x4000U /* 10.24 s (Core 5.x maximum) */
#define VAYU_BT_ADV_TYPE_IND            0x00U   /* ADV_IND (connectable undirected) */
#define VAYU_BT_ADV_TYPE_NONCONN_IND    0x03U   /* ADV_NONCONN_IND (non-connectable beacon) */
#define VAYU_BT_ADV_CHMAP_ALL           0x07U   /* Channels 37, 38, 39 */
#define VAYU_BT_ADV_DATA_MAX            31U
#define VAYU_BT_ADV_OUT_MAX             256U    /* Fits disable + params + data + scan_rsp + enable */
#define VAYU_BT_ADV_RX_TIMEOUT_CALLS    256U

/* Return flags from vayu_bt_adv_bridge_handle_cmd() */
#define VAYU_BT_ADV_RES_PASS            0x00U   /* Not handled by bridge; pass to existing path */
#define VAYU_BT_ADV_RES_ACK_OK          0x01U   /* Bridge handled cmd: send CC status 0x00, 0 params */
#define VAYU_BT_ADV_RES_EMITTED         0x02U   /* Bridge wrote real legacy HCI cmds to out_cmds */
#define VAYU_BT_ADV_RES_CONTINUITY      0x04U   /* Valid Apple Continuity 0x004C payload detected */

/* Events reported by vayu_bt_adv_bridge_rx_filter() */
#define VAYU_BT_ADV_RX_EVT_2006         0x01U
#define VAYU_BT_ADV_RX_EVT_2008         0x02U
#define VAYU_BT_ADV_RX_EVT_2009         0x04U
#define VAYU_BT_ADV_RX_EVT_200A         0x08U
#define VAYU_BT_ADV_RX_EVT_EXPIRED      0x10U

struct vayu_bt_adv_bridge {
	uint8_t  mode;                  /* 0=off, 1=0xfce9/0xfd54 bridge, 2=+0xfd48 mode 2 */
	bool     hw_adv_on;             /* Controller advertising state mirror */
	bool     hw_scan_on;            /* Controller scanning state mirror */
	bool     rand_addr_set;         /* Valid random address programmed via 0x2005 */
	uint8_t  rand_addr[6];          /* Random address in HCI LE order */

	/* Advertising parameters */
	bool     params_programmed;
	bool     params_dirty;
	uint16_t interval_min;
	uint16_t interval_max;
	uint8_t  adv_type;
	uint8_t  own_addr_type;
	uint8_t  ch_map;
	uint8_t  filter_policy;

	/* Staged advertising & scan response payloads */
	uint8_t  adv_data[VAYU_BT_ADV_DATA_MAX];
	uint8_t  adv_data_len;
	bool     adv_data_dirty;
	uint8_t  scan_rsp[VAYU_BT_ADV_DATA_MAX];
	uint8_t  scan_rsp_len;
	bool     scan_rsp_dirty;
	uint8_t  active_slot;
	uint16_t ena_mask;
	int      last_continuity_type;  /* Apple 0x004C Continuity type byte, or -1 */
	bool     resume_adv_after_rand; /* Re-enable adv after pausing for 0x2005 */
	int      last_sub32_first_nz;   /* f39 M08: non-secret first-nonzero offset in 0xfce9/0x32 (-1=all zero) */
	uint16_t last_sub32_len;        /* f39 M08: body length of last 0xfce9/0x32 */

	/* Pending bridge-originated CCs to hide from bluetoothd */
	uint8_t  pending_2006;
	uint8_t  pending_2008;
	uint8_t  pending_2009;
	uint8_t  pending_200a;
	uint8_t  pending_200a_val[8];
	uint8_t  pending_200a_head;
	uint8_t  pending_200a_tail;

	/* f40 N06: H4 packet-boundary RX framer + CC matcher */
	uint8_t  rx_pkt_type;           /* 0=boundary, 0x02=ACL, 0x03=SCO, 0x04=EVT, 0x05=ISO, 0x01=CMD */
	uint8_t  rx_hdr_need;           /* remaining header bytes in current H4 packet */
	uint8_t  rx_hdr_got;            /* header bytes buffered in rx_hdr_buf */
	uint16_t rx_pay_rem;            /* remaining payload bytes in current H4 packet */
	uint8_t  rx_hdr_buf[4];         /* H4 packet header bytes (excl. type byte) */
	bool     airpods_floor;         /* vayu_bt_airpods=1: enforce >= 100 ms (0x00a0) TX interval */
	uint8_t  rx_hold[7];
	uint8_t  rx_held;
	uint16_t rx_calls_left;
	uint8_t  last_cc_status;
	uint16_t last_cc_opcode;

	/* Diagnostics (zero secrets) */
	uint32_t fce9_handled;
	uint32_t fd54_handled;
	uint32_t tx_2006;
	uint32_t tx_2008;
	uint32_t tx_2009;
	uint32_t tx_200a;
	uint32_t rx_cc_hidden;
	uint32_t rx_cc_ok;
	uint32_t rx_cc_err;
	uint32_t continuity_seen;
};

static inline uint16_t
vayu_bt_adv_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline void
vayu_bt_adv_bridge_reset(struct vayu_bt_adv_bridge *b, uint8_t mode)
{
	memset(b, 0, sizeof(*b));
	b->mode = mode;
	b->interval_min = VAYU_BT_ADV_INT_MIN_DEFAULT;
	b->interval_max = VAYU_BT_ADV_INT_MAX_DEFAULT;
	b->adv_type = VAYU_BT_ADV_TYPE_NONCONN_IND;
	b->own_addr_type = 0x00U;       /* switches to 0x01 once 0x2005 succeeds */
	b->ch_map = VAYU_BT_ADV_CHMAP_ALL;
	b->filter_policy = 0x00U;
	b->params_dirty = true;
	b->last_continuity_type = -1;
	b->last_sub32_first_nz = -1;
	b->last_sub32_len = 0U;
}

/* Validate a BLE AD structure chain [len, type, value...] <= 31B and return Continuity type or -1. */
static inline bool
vayu_bt_adv_validate_ad(const uint8_t *ad, size_t len, int *continuity_type_out, bool *connectable_out)
{
	size_t off = 0;
	int ctype = -1;
	bool conn = false;
	bool any = false;

	if (ad == NULL || len == 0 || len > VAYU_BT_ADV_DATA_MAX) {
		return false;
	}
	while (off < len) {
		uint8_t flen = ad[off];
		if (flen == 0) {
			/* Trailing zero padding is allowed only if we already parsed >= 1 valid AD item
			 * and every remaining byte is 0x00. */
			if (!any) {
				return false;
			}
			for (size_t k = off; k < len; k++) {
				if (ad[k] != 0) {
					return false;
				}
			}
			break;
		}
		if (off + 1U + (size_t)flen > len) {
			return false;
		}
		uint8_t ad_type = ad[off + 1U];
		if (ad_type == 0x00U) {
			return false;
		}
		if (ad_type == 0x01U && flen == 2U) {
			/* Flags AD: LE General/Limited Discoverable or BR/EDR not supported */
			uint8_t flags = ad[off + 2U];
			if ((flags & 0x03U) != 0U) {
				conn = true;
			}
		} else if (ad_type == 0xffU && flen >= 4U &&
		    ad[off + 2U] == 0x4cU && ad[off + 3U] == 0x00U) {
			/* F41_09_COMPOUND_APPLE_AD: walk compound 0x004C sub-TLVs (e.g. 0x10 + 0x05 AirDrop) */
			size_t mpos = off + 4U;
			size_t mend = off + 1U + (size_t)flen;
			uint8_t first_sub = ad[mpos];
			bool saw_airdrop = false;
			if (flen >= 5U && mpos + 2U <= mend) {
				size_t walk = mpos;
				bool clean_chain = true;
				while (walk < mend) {
					if (walk + 2U > mend) { clean_chain = false; break; }
					uint8_t st = ad[walk];
					uint8_t sl = ad[walk + 1U];
					if (st == 0x00U || walk + 2U + (size_t)sl > mend) { clean_chain = false; break; }
					if (st == 0x05U) {
						if (sl < 0x01U) return false;
						saw_airdrop = true;
					}
					walk += 2U + (size_t)sl;
				}
				if (!clean_chain && first_sub == 0x05U) {
					return false;
				}
			} else if (first_sub == 0x05U) {
				return false;
			}
			ctype = saw_airdrop ? 0x05 : (int)first_sub;
		}
		any = true;
		off += 1U + (size_t)flen;
	}
	if (!any) {
		return false;
	}
	if (continuity_type_out != NULL) {
		*continuity_type_out = ctype;
	}
	if (connectable_out != NULL) {
		*connectable_out = conn;
	}
	return true;
}

/* Measure trimmed AD length (excluding trailing 0x00 padding) for a validated AD buffer. */
static inline uint8_t
vayu_bt_adv_ad_trimmed_len(const uint8_t *ad, size_t len)
{
	size_t off = 0;

	while (off < len && ad[off] != 0U) {
		size_t step = 1U + (size_t)ad[off];
		if (off + step > len) {
			break;
		}
		off += step;
	}
	return (uint8_t)(off <= VAYU_BT_ADV_DATA_MAX ? off : VAYU_BT_ADV_DATA_MAX);
}

/*
 * Extract a valid BLE Advertising Data block (1..31B) from an Apple 0xfce9 sub-opcode 0x32 body.
 * Returns extracted length (0 if the 0x32 payload is empty/all-zero or contains no valid AD data).
 *
 * Handles:
 *   (a) All-zero body (slot clear / filter reset) -> returns 0 cleanly (never emits garbage).
 *   (b) Length-prefixed AD block at known header offsets (off=0, 2, 10, 16, 20):
 *       body[off] in 4..31 followed by a valid BLE AD TLV chain.
 *   (c) Embedded Apple Continuity AD structure (`<len> ff 4c 00 <type> ...`), optionally preceded
 *       by a 3-byte Flags AD (`02 01 XX`), anywhere within body.
 */
static inline uint8_t
vayu_bt_adv_extract_sub32(const uint8_t *body, size_t body_len,
    uint8_t out_ad[VAYU_BT_ADV_DATA_MAX], int *continuity_type_out, bool *connectable_out)
{
	static const size_t len_offsets[] = { 0U, 2U, 10U, 16U, 20U };
	bool all_zero = true;

	if (continuity_type_out != NULL) {
		*continuity_type_out = -1;
	}
	if (connectable_out != NULL) {
		*connectable_out = false;
	}
	if (body == NULL || body_len < 4U) {
		return 0;
	}
	for (size_t i = 0; i < body_len; i++) {
		if (body[i] != 0U) {
			all_zero = false;
			break;
		}
	}
	if (all_zero) {
		return 0;
	}

	/* 1. Try structured length-prefixed AD blocks at known header offsets (prefer Apple 0x004C). */
	for (size_t k = 0; k < sizeof(len_offsets) / sizeof(len_offsets[0]); k++) {
		size_t o = len_offsets[k];
		if (o + 1U >= body_len) {
			continue;
		}
		uint8_t candidate_len = body[o];
		if (candidate_len < 4U || candidate_len > VAYU_BT_ADV_DATA_MAX ||
		    o + 1U + (size_t)candidate_len > body_len) {
			continue;
		}
		int ctype = -1;
		bool conn = false;
		if (vayu_bt_adv_validate_ad(body + o + 1U, candidate_len, &ctype, &conn) && ctype >= 0) {
			uint8_t trimmed = vayu_bt_adv_ad_trimmed_len(body + o + 1U, candidate_len);
			memcpy(out_ad, body + o + 1U, trimmed);
			if (continuity_type_out != NULL) *continuity_type_out = ctype;
			if (connectable_out != NULL) *connectable_out = conn;
			return trimmed;
		}
	}

	/* 2. Scan for an embedded Apple Manufacturer Specific AD (`<ad_len> 0xff 0x4c 0x00 <type>`). */
	for (size_t i = 0; i + 5U <= body_len; i++) {
		uint8_t ad_len = body[i];
		if (ad_len >= 4U && ad_len <= VAYU_BT_ADV_DATA_MAX - 1U &&
		    i + 1U + (size_t)ad_len <= body_len &&
		    body[i + 1U] == 0xffU && body[i + 2U] == 0x4cU && body[i + 3U] == 0x00U) {
			size_t start = i;
			/* Include immediately preceding Flags AD (02 01 XX) if present and fits <= 31B. */
			if (i >= 3U && body[i - 3U] == 0x02U && body[i - 2U] == 0x01U &&
			    (size_t)ad_len + 4U <= VAYU_BT_ADV_DATA_MAX) {
				start = i - 3U;
			}
			size_t total = (i + 1U + (size_t)ad_len) - start;
			int ctype = -1;
			bool conn = false;
			if (total <= VAYU_BT_ADV_DATA_MAX &&
			    vayu_bt_adv_validate_ad(body + start, total, &ctype, &conn)) {
				memcpy(out_ad, body + start, total);
				if (continuity_type_out != NULL) *continuity_type_out = ctype;
				if (connectable_out != NULL) *connectable_out = conn;
				return (uint8_t)total;
			}
		}
	}

	/* 3. Fallback: accept a non-Apple valid length-prefixed AD chain at offset 0. */
	if (body[0] >= 2U && body[0] <= VAYU_BT_ADV_DATA_MAX && 1U + (size_t)body[0] <= body_len) {
		int ctype = -1;
		bool conn = false;
		if (vayu_bt_adv_validate_ad(body + 1U, body[0], &ctype, &conn)) {
			uint8_t trimmed = vayu_bt_adv_ad_trimmed_len(body + 1U, body[0]);
			memcpy(out_ad, body + 1U, trimmed);
			if (continuity_type_out != NULL) *continuity_type_out = ctype;
			if (connectable_out != NULL) *connectable_out = conn;
			return trimmed;
		}
	}
	return 0;
}

static inline bool
vayu_bt_adv_append(uint8_t *out, uint32_t *out_len, uint32_t cap, const uint8_t *src, uint32_t n)
{
	if (out == NULL || out_len == NULL || *out_len + n > cap) {
		return false;
	}
	memcpy(out + *out_len, src, n);
	*out_len += n;
	return true;
}

static inline bool
vayu_bt_adv_emit_200a(struct vayu_bt_adv_bridge *b, uint8_t enable,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	uint8_t cmd[5] = { VAYU_BT_H4_CMD, 0x0aU, 0x20U, 0x01U, enable ? 0x01U : 0x00U };

	if (!vayu_bt_adv_append(out, out_len, cap, cmd, sizeof(cmd))) {
		return false;
	}
	if (b->pending_200a < 8U) {
		b->pending_200a_val[b->pending_200a_tail & 7U] = enable ? 1U : 0U;
		b->pending_200a_tail = (uint8_t)((b->pending_200a_tail + 1U) & 7U);
		b->pending_200a++;
	}
	b->rx_calls_left = VAYU_BT_ADV_RX_TIMEOUT_CALLS;
	b->hw_adv_on = (enable != 0U);
	b->tx_200a++;
	return true;
}

static inline bool
vayu_bt_adv_emit_2006(struct vayu_bt_adv_bridge *b,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	uint8_t cmd[19];
	uint16_t imin = b->interval_min;
	uint16_t imax = b->interval_max;

	/* f40 N06: enforce safe >= 100 ms (0x00a0) TX interval floor when vayu_bt_airpods=1 */
	uint16_t min_floor = b->airpods_floor ? VAYU_BT_ADV_INT_MIN_DEFAULT : VAYU_BT_ADV_INT_MIN_BOUND;
	if (imin < min_floor) imin = min_floor;
	if (imin > VAYU_BT_ADV_INT_MAX_BOUND) imin = VAYU_BT_ADV_INT_MAX_BOUND;
	if (imax < imin) imax = imin;
	if (imax > VAYU_BT_ADV_INT_MAX_BOUND) imax = VAYU_BT_ADV_INT_MAX_BOUND;

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = VAYU_BT_H4_CMD;
	cmd[1] = 0x06U;
	cmd[2] = 0x20U;
	cmd[3] = 0x0fU;                 /* 15 parameter bytes */
	cmd[4] = (uint8_t)(imin & 0xffU);
	cmd[5] = (uint8_t)(imin >> 8);
	cmd[6] = (uint8_t)(imax & 0xffU);
	cmd[7] = (uint8_t)(imax >> 8);
	cmd[8] = b->adv_type;
	cmd[9] = b->rand_addr_set ? 0x01U : b->own_addr_type;
	cmd[10] = 0x00U;                /* Peer_Address_Type */
	/* cmd[11..16] = Peer_Address = 0 */
	cmd[17] = b->ch_map != 0U ? b->ch_map : VAYU_BT_ADV_CHMAP_ALL;
	cmd[18] = b->filter_policy;

	if (!vayu_bt_adv_append(out, out_len, cap, cmd, sizeof(cmd))) {
		return false;
	}
	b->pending_2006++;
	b->rx_calls_left = VAYU_BT_ADV_RX_TIMEOUT_CALLS;
	b->params_programmed = true;
	b->params_dirty = false;
	b->tx_2006++;
	return true;
}

/* Spec-compliant 32-byte LE Set Advertising Data (0x2008) or Scan Response Data (0x2009). */
static inline bool
vayu_bt_adv_emit_data(struct vayu_bt_adv_bridge *b, uint16_t opcode,
    const uint8_t *data, uint8_t data_len,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	uint8_t cmd[36];

	if (data_len > VAYU_BT_ADV_DATA_MAX) {
		data_len = VAYU_BT_ADV_DATA_MAX;
	}
	memset(cmd, 0, sizeof(cmd));
	cmd[0] = VAYU_BT_H4_CMD;
	cmd[1] = (uint8_t)(opcode & 0xffU);
	cmd[2] = (uint8_t)(opcode >> 8);
	cmd[3] = 0x20U;                 /* Core 5.x §7.8.7/7.8.8: always 32 parameter bytes */
	cmd[4] = data_len;
	if (data_len != 0U && data != NULL) {
		memcpy(cmd + 5, data, data_len);
	}
	if (!vayu_bt_adv_append(out, out_len, cap, cmd, sizeof(cmd))) {
		return false;
	}
	if (opcode == VAYU_BT_OP_LE_SET_ADV_DATA) {
		b->pending_2008++;
		b->adv_data_dirty = false;
		b->tx_2008++;
	} else {
		b->pending_2009++;
		b->scan_rsp_dirty = false;
		b->tx_2009++;
	}
	b->rx_calls_left = VAYU_BT_ADV_RX_TIMEOUT_CALLS;
	return true;
}

/* Commit staged params + data + enable to the controller, respecting Core 5.x ordering rules. */
static inline bool
vayu_bt_adv_commit_enable(struct vayu_bt_adv_bridge *b,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	bool emitted = false;

	if (b->adv_data_len == 0U) {
		return false;
	}
	/* Core 5.x §7.8.5: 0x2006 is disallowed while advertising is active -> disable first. */
	if (b->hw_adv_on && (!b->params_programmed || b->params_dirty)) {
		emitted |= vayu_bt_adv_emit_200a(b, 0U, out, out_len, cap);
	}
	if (!b->params_programmed || b->params_dirty) {
		emitted |= vayu_bt_adv_emit_2006(b, out, out_len, cap);
	}
	if (b->adv_data_dirty) {
		emitted |= vayu_bt_adv_emit_data(b, VAYU_BT_OP_LE_SET_ADV_DATA,
		    b->adv_data, b->adv_data_len, out, out_len, cap);
	}
	if (b->scan_rsp_dirty && b->scan_rsp_len != 0U) {
		emitted |= vayu_bt_adv_emit_data(b, VAYU_BT_OP_LE_SET_SCAN_RSP,
		    b->scan_rsp, b->scan_rsp_len, out, out_len, cap);
	}
	if (!b->hw_adv_on) {
		emitted |= vayu_bt_adv_emit_200a(b, 1U, out, out_len, cap);
	}
	return emitted;
}

/*
 * Called before sending a host 0x2005 (LE Set Random Address) or 0xfd48 -> 0x2005.
 * Core 5.x §7.8.4 forbids 0x2005 while advertising is active: pause with 0x200a(0) first.
 */
static inline bool
vayu_bt_adv_bridge_before_randaddr(struct vayu_bt_adv_bridge *b, const uint8_t addr[6],
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	bool emitted = false;

	if (b->mode == 0U) {
		return false;
	}
	if (addr != NULL) {
		memcpy(b->rand_addr, addr, 6);
		b->rand_addr_set = true;
		if (b->own_addr_type != 0x01U) {
			b->own_addr_type = 0x01U;
			b->params_dirty = true;
		}
	}
	if (b->hw_adv_on) {
		emitted = vayu_bt_adv_emit_200a(b, 0U, out, out_len, cap);
		b->resume_adv_after_rand = true;
	}
	return emitted;
}

/* Non-secret first-nonzero byte offset helper for 0xfce9/0x32 diagnostics (-1 if all zero). */
static inline int
vayu_bt_adv_first_nonzero_off(const uint8_t *body, size_t body_len)
{
	if (body == NULL) {
		return -1;
	}
	for (size_t i = 0; i < body_len; i++) {
		if (body[i] != 0U) {
			return (int)i;
		}
	}
	return -1;
}

/*
 * f39 M08 Fix 5: Called once the 0x2005 (LE Set Random Address) Command Complete arrives.
 * Clears resume_adv_after_rand unconditionally; when status_2005 == 0 && b->adv_data_len != 0,
 * re-enables advertising via 0x200a(1) (preceded by 0x2006 if params_dirty & cap permits).
 */
static inline bool
vayu_bt_adv_bridge_after_randaddr(struct vayu_bt_adv_bridge *b, uint8_t status_2005,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	bool emitted = false;

	if (b == NULL || b->mode == 0U || !b->resume_adv_after_rand) {
		return false;
	}
	b->resume_adv_after_rand = false;
	if (status_2005 != 0U || b->adv_data_len == 0U || b->hw_adv_on) {
		return false;
	}
	if (out == NULL || out_len == NULL) {
		return false;
	}
	if ((!b->params_programmed || b->params_dirty) && (*out_len + 24U <= cap)) {
		emitted |= vayu_bt_adv_emit_2006(b, out, out_len, cap);
	}
	emitted |= vayu_bt_adv_emit_200a(b, 1U, out, out_len, cap);
	return emitted;
}

/* Observe standard host commands so bridge state stays synchronized with bluetoothd. */
static inline void
vayu_bt_adv_bridge_note_host_cmd(struct vayu_bt_adv_bridge *b, const uint8_t *pkt, uint32_t len)
{
	uint16_t opcode;

	if (b->mode == 0U || pkt == NULL || len < 4U || pkt[0] != VAYU_BT_H4_CMD) {
		return;
	}
	opcode = vayu_bt_adv_le16(pkt + 1);
	if (opcode == VAYU_BT_OP_RESET) {
		uint8_t mode = b->mode;
		vayu_bt_adv_bridge_reset(b, mode);
	} else if (opcode == VAYU_BT_OP_LE_SET_SCAN_ENABLE && len >= 5U) {
		b->hw_scan_on = (pkt[4] & 0x01U) != 0U;
	} else if (opcode == VAYU_BT_OP_LE_SET_ADV_ENABLE && len >= 5U) {
		b->hw_adv_on = (pkt[4] != 0U);
	} else if (opcode == VAYU_BT_OP_LE_SET_RAND_ADDR && len >= 10U) {
		memcpy(b->rand_addr, pkt + 4, 6);
		b->rand_addr_set = true;
		b->own_addr_type = 0x01U;
	} else if (opcode == VAYU_BT_OP_LE_SET_ADV_PARAMS && len >= 19U) {
		b->params_programmed = true;
		b->params_dirty = false;
	}
}

/*
 * Main TX translator for 0xfce9 (Apple LE_META) and 0xfd54 (Broadcom Multi-Adv).
 * Returns bitmask of VAYU_BT_ADV_RES_* flags; any generated standard HCI commands are written
 * to out_cmds[0..*out_len-1].
 */
static inline uint8_t
vayu_bt_adv_bridge_handle_cmd(struct vayu_bt_adv_bridge *b, const uint8_t *pkt, uint32_t len,
    uint8_t *out_cmds, uint32_t *out_len, uint32_t cap)
{
	uint16_t opcode;
	uint8_t subop;
	const uint8_t *pl;
	uint32_t plen;
	uint8_t res = VAYU_BT_ADV_RES_PASS;

	if (out_len != NULL) {
		*out_len = 0U;
	}
	if (b == NULL || b->mode == 0U || pkt == NULL || len < 4U || pkt[0] != VAYU_BT_H4_CMD) {
		return VAYU_BT_ADV_RES_PASS;
	}
	opcode = vayu_bt_adv_le16(pkt + 1);
	if (opcode != VAYU_BT_OP_APPLE_LE_META && opcode != VAYU_BT_OP_BCM_MULTI_ADV) {
		return VAYU_BT_ADV_RES_PASS;
	}
	plen = pkt[3];
	if (4U + plen > len) {
		plen = len - 4U;
	}
	pl = pkt + 4;
	if (opcode == VAYU_BT_OP_APPLE_LE_META) {
		b->fce9_handled++;
	} else {
		b->fd54_handled++;
	}
	res = VAYU_BT_ADV_RES_ACK_OK;
	if (plen < 1U) {
		return res;
	}
	subop = pl[0];

	switch (subop) {
	case VAYU_FCE9_SUB_ENA_FEATURES:
		if (plen >= 24U) {
			/* Broadcom Multi-Adv Set Parameters (subop 0x01, >=24B) */
			uint16_t imin = vayu_bt_adv_le16(pl + 1);
			uint16_t imax = vayu_bt_adv_le16(pl + 3);
			uint8_t atype = pl[5] <= 3U ? pl[5] : VAYU_BT_ADV_TYPE_NONCONN_IND;
			uint8_t chmap = pl[20] & 0x07U;
			uint8_t fpol = pl[21] <= 3U ? pl[21] : 0U;

			if (imin != b->interval_min || imax != b->interval_max ||
			    atype != b->adv_type || chmap != b->ch_map || fpol != b->filter_policy) {
				b->interval_min = imin;
				b->interval_max = imax;
				b->adv_type = atype;
				b->ch_map = chmap != 0U ? chmap : VAYU_BT_ADV_CHMAP_ALL;
				b->filter_policy = fpol;
				b->params_dirty = true;
			}
			if (b->adv_data_len != 0U && b->hw_adv_on) {
				if (vayu_bt_adv_commit_enable(b, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			}
		} else if (plen == 5U) {
			/* Apple LE_META_ENA_FEATURES: 01 <p0> <p1> <mask_lo> <mask_hi> */
			uint16_t mask = vayu_bt_adv_le16(pl + 3);
			b->ena_mask = mask;
			if (mask == 0U && b->hw_adv_on) {
				if (vayu_bt_adv_emit_200a(b, 0U, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			} else if ((mask & 0x05U) != 0U && b->adv_data_len != 0U) {
				if (vayu_bt_adv_commit_enable(b, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			}
		}
		break;

	case VAYU_FCE9_SUB_SET_ADV_DATA:
		if (plen >= 2U) {
			uint8_t dlen = pl[1];
			if (dlen == 0U) {
				b->adv_data_len = 0U;
				b->adv_data_dirty = false;
				b->last_continuity_type = -1;
				if (b->hw_adv_on && vayu_bt_adv_emit_200a(b, 0U, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			} else if (dlen <= VAYU_BT_ADV_DATA_MAX && 2U + (uint32_t)dlen <= plen) {
				int ctype = -1;
				bool conn = false;
				if (vayu_bt_adv_validate_ad(pl + 2, dlen, &ctype, &conn)) {
					uint8_t trimmed = vayu_bt_adv_ad_trimmed_len(pl + 2, dlen);
					uint8_t want_type = conn ? VAYU_BT_ADV_TYPE_IND : VAYU_BT_ADV_TYPE_NONCONN_IND;
					if (want_type != b->adv_type) {
						b->adv_type = want_type;
						b->params_dirty = true;
					}
					memcpy(b->adv_data, pl + 2, trimmed);
					b->adv_data_len = trimmed;
					b->adv_data_dirty = true;
					b->last_continuity_type = ctype;
					if (ctype >= 0) {
						b->continuity_seen++;
						res |= VAYU_BT_ADV_RES_CONTINUITY;
					}
					if (vayu_bt_adv_commit_enable(b, out_cmds, out_len, cap)) {
						res |= VAYU_BT_ADV_RES_EMITTED;
					}
				}
			}
		}
		break;

	case VAYU_FCE9_SUB_SET_SCAN_RSP:
		if (plen >= 2U) {
			uint8_t rlen = pl[1];
			if (rlen <= VAYU_BT_ADV_DATA_MAX && 2U + (uint32_t)rlen <= plen) {
				b->scan_rsp_len = rlen;
				if (rlen != 0U) {
					memcpy(b->scan_rsp, pl + 2, rlen);
				}
				b->scan_rsp_dirty = true;
				if (vayu_bt_adv_emit_data(b, VAYU_BT_OP_LE_SET_SCAN_RSP,
				    b->scan_rsp, b->scan_rsp_len, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			}
		}
		break;

	case VAYU_FCE9_SUB_SET_RAND_ADDR:
		if (plen >= 7U) {
			memcpy(b->rand_addr, pl + 1, 6);
			b->rand_addr_set = true;
			if (b->own_addr_type != 0x01U) {
				b->own_addr_type = 0x01U;
				b->params_dirty = true;
			}
		}
		break;

	case VAYU_FCE9_SUB_PCF_OR_ENABLE:
		/* len 2..3: Broadcom Multi-Adv Enable (05 <en> [inst]); len >= 14: ADV_PCF_FEATURE_SEL */
		if (plen >= 2U && plen <= 3U) {
			uint8_t en = pl[1] != 0U ? 1U : 0U;
			if (en != 0U) {
				if (b->adv_data_len != 0U &&
				    vayu_bt_adv_commit_enable(b, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			} else if (b->hw_adv_on) {
				if (vayu_bt_adv_emit_200a(b, 0U, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			}
		}
		break;

	case VAYU_FCE9_SUB_SET_ADV_EX:
		/* Apple 0xfce9 subop 0x32 (len 54 in live log): 32 <slot> <52B body> */
		if (plen >= 3U) {
			uint8_t slot = pl[1];
			uint8_t ad[VAYU_BT_ADV_DATA_MAX];
			int ctype = -1;
			bool conn = false;
			uint8_t ad_len = vayu_bt_adv_extract_sub32(pl + 2, plen - 2U, ad, &ctype, &conn);
			b->last_sub32_len = (uint16_t)(plen - 2U);
			b->last_sub32_first_nz = vayu_bt_adv_first_nonzero_off(pl + 2, plen - 2U);

			if (ad_len > 0U) {
				uint8_t want_type = conn ? VAYU_BT_ADV_TYPE_IND : VAYU_BT_ADV_TYPE_NONCONN_IND;
				b->active_slot = slot;
				if (want_type != b->adv_type) {
					b->adv_type = want_type;
					b->params_dirty = true;
				}
				if (ad_len != b->adv_data_len || memcmp(b->adv_data, ad, ad_len) != 0) {
					memcpy(b->adv_data, ad, ad_len);
					b->adv_data_len = ad_len;
					b->adv_data_dirty = true;
				}
				b->last_continuity_type = ctype;
				if (ctype >= 0) {
					b->continuity_seen++;
					res |= VAYU_BT_ADV_RES_CONTINUITY;
				}
				if (vayu_bt_adv_commit_enable(b, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			} else if (b->hw_adv_on && b->active_slot == slot) {
				/* Explicit all-zero slot update disables advertising on this slot cleanly */
				b->adv_data_len = 0U;
				b->adv_data_dirty = false;
				b->last_continuity_type = -1;
				if (vayu_bt_adv_emit_200a(b, 0U, out_cmds, out_len, cap)) {
					res |= VAYU_BT_ADV_RES_EMITTED;
				}
			}
		}
		break;

	case VAYU_FCE9_SUB_DISABLE_SLOT:
		/* Apple 0xfce9 subop 0x35 (len 2): 35 <slot> */
		if (plen >= 2U && b->hw_adv_on && pl[1] == b->active_slot) {
			b->adv_data_len = 0U;
			b->adv_data_dirty = false;
			b->last_continuity_type = -1;
			if (vayu_bt_adv_emit_200a(b, 0U, out_cmds, out_len, cap)) {
				res |= VAYU_BT_ADV_RES_EMITTED;
			}
		}
		break;

	case VAYU_FCE9_SUB_PCF_CLEAR:
	default:
		/* RX PCF clear / unknown sub-opcodes: ack status 0 with 0 params without disturbing scan */
		break;
	}
	return res;
}

static inline bool
vayu_bt_adv_bridge_has_pending(const struct vayu_bt_adv_bridge *b)
{
	return b->pending_2006 != 0U || b->pending_2008 != 0U ||
	       b->pending_2009 != 0U || b->pending_200a != 0U;
}

static inline void
vayu_bt_adv_rx_flush(struct vayu_bt_adv_bridge *b, uint8_t *out, size_t out_size, size_t *kept)
{
	for (uint8_t i = 0; i < b->rx_held && *kept < out_size; i++) {
		out[(*kept)++] = b->rx_hold[i];
	}
	b->rx_held = 0U;
}

/*
 * H4-packet-boundary-safe RX filter: consumes ONLY Command Complete events (7 bytes:
 * 04 0e 04 <ncmd> <op_lo> 20 <status>) for pending bridge-injected 0x2006/0x2008/0x2009/0x200a.
 * All other events (including 0x3e LE Advertising Reports, 0x200b/0x200c scan CCs, 0x2005 CCs,
 * ACL/SCO packets, and host-originated commands when pending == 0) pass through byte-for-byte.
 */
static inline size_t
vayu_bt_adv_bridge_rx_filter(struct vayu_bt_adv_bridge *b, const uint8_t *bytes, size_t count,
    uint8_t *out, size_t out_size, uint8_t *events_out)
{
	size_t kept = 0U;
	uint8_t evts = 0U;

	if (events_out != NULL) {
		*events_out = 0U;
	}
	if (b == NULL || b->mode == 0U) {
		size_t n = count < out_size ? count : out_size;
		if (n != 0U) memcpy(out, bytes, n);
		return n;
	}
	if (vayu_bt_adv_bridge_has_pending(b)) {
		if (b->rx_calls_left == 0U && b->rx_held == 0U) {
			b->pending_2006 = 0U;
			b->pending_2008 = 0U;
			b->pending_2009 = 0U;
			b->pending_200a = 0U;
			b->pending_200a_head = b->pending_200a_tail = 0U;
			evts |= VAYU_BT_ADV_RX_EVT_EXPIRED;
		} else if (b->rx_calls_left != 0U) {
			b->rx_calls_left--;
		}
	}

	for (size_t i = 0; i < count && kept < out_size; i++) {
		uint8_t byte = bytes[i];
		bool at_boundary = (b->rx_pkt_type == 0U);

		/* f40 N06: true H4 packet-boundary framer step */
		if (at_boundary) {
			b->rx_hdr_got = 0U;
			b->rx_pay_rem = 0U;
			if (byte == 0x04U) {
				b->rx_pkt_type = 0x04U;
				b->rx_hdr_need = 2U;
			} else if (byte == 0x02U) {
				b->rx_pkt_type = 0x02U;
				b->rx_hdr_need = 4U;
			} else if (byte == 0x03U) {
				b->rx_pkt_type = 0x03U;
				b->rx_hdr_need = 3U;
			} else if (byte == 0x05U) {
				b->rx_pkt_type = 0x05U;
				b->rx_hdr_need = 4U;
			} else if (byte == 0x01U) {
				b->rx_pkt_type = 0x01U;
				b->rx_hdr_need = 3U;
			} else {
				b->rx_pkt_type = 0U;
				b->rx_hdr_need = 0U;
			}
		} else if (b->rx_hdr_need > 0U) {
			if (b->rx_hdr_got < 4U) {
				b->rx_hdr_buf[b->rx_hdr_got++] = byte;
			}
			b->rx_hdr_need--;
			if (b->rx_hdr_need == 0U) {
				if (b->rx_pkt_type == 0x04U) {
					b->rx_pay_rem = (uint16_t)b->rx_hdr_buf[1];
				} else if (b->rx_pkt_type == 0x02U) {
					b->rx_pay_rem = (uint16_t)((uint16_t)b->rx_hdr_buf[2] | ((uint16_t)b->rx_hdr_buf[3] << 8));
				} else if (b->rx_pkt_type == 0x03U || b->rx_pkt_type == 0x01U) {
					b->rx_pay_rem = (uint16_t)b->rx_hdr_buf[2];
				} else if (b->rx_pkt_type == 0x05U) {
					b->rx_pay_rem = (uint16_t)(((uint16_t)b->rx_hdr_buf[2] | ((uint16_t)b->rx_hdr_buf[3] << 8)) & 0x3fffU);
				}
				if (b->rx_pay_rem == 0U) {
					b->rx_pkt_type = 0U;
				}
			}
		} else if (b->rx_pay_rem > 0U) {
			b->rx_pay_rem--;
			if (b->rx_pay_rem == 0U) {
				b->rx_pkt_type = 0U;
			}
		} else {
			b->rx_pkt_type = 0U;
		}

		if (b->rx_held == 0U) {
			if (!at_boundary || byte != VAYU_BT_H4_EVT || !vayu_bt_adv_bridge_has_pending(b)) {
				out[kept++] = byte;
				continue;
			}
			b->rx_hold[b->rx_held++] = byte;
			continue;
		}
		b->rx_hold[b->rx_held++] = byte;
		if (b->rx_held == 2U && b->rx_hold[1] != VAYU_BT_EVT_CC) {
			vayu_bt_adv_rx_flush(b, out, out_size, &kept);
			continue;
		}
		if (b->rx_held == 3U && b->rx_hold[2] != 0x04U) {
			vayu_bt_adv_rx_flush(b, out, out_size, &kept);
			continue;
		}
		if (b->rx_held == 5U) {
			uint8_t lo = b->rx_hold[4];
			bool want = (lo == 0x06U && b->pending_2006 != 0U) ||
			            (lo == 0x08U && b->pending_2008 != 0U) ||
			            (lo == 0x09U && b->pending_2009 != 0U) ||
			            (lo == 0x0aU && b->pending_200a != 0U);
			if (!want) {
				vayu_bt_adv_rx_flush(b, out, out_size, &kept);
				continue;
			}
		}
		if (b->rx_held == 6U && b->rx_hold[5] != 0x20U) {
			vayu_bt_adv_rx_flush(b, out, out_size, &kept);
			continue;
		}
		if (b->rx_held < 7U) {
			continue;
		}

		/* Full 7-byte bridge Command Complete matched: consume and update real status */
		uint8_t lo = b->rx_hold[4];
		uint8_t st = b->rx_hold[6];
		b->rx_held = 0U;
		b->rx_cc_hidden++;
		b->last_cc_status = st;
		b->last_cc_opcode = (uint16_t)(0x2000U | lo);
		if (st == 0U) {
			b->rx_cc_ok++;
		} else {
			b->rx_cc_err++;
		}

		if (lo == 0x06U && b->pending_2006 != 0U) {
			b->pending_2006--;
			if (st != 0U) b->params_programmed = false;
			evts |= VAYU_BT_ADV_RX_EVT_2006;
		} else if (lo == 0x08U && b->pending_2008 != 0U) {
			b->pending_2008--;
			evts |= VAYU_BT_ADV_RX_EVT_2008;
		} else if (lo == 0x09U && b->pending_2009 != 0U) {
			b->pending_2009--;
			evts |= VAYU_BT_ADV_RX_EVT_2009;
		} else if (lo == 0x0aU && b->pending_200a != 0U) {
			uint8_t target = b->pending_200a_val[b->pending_200a_head & 7U];
			b->pending_200a_head = (uint8_t)((b->pending_200a_head + 1U) & 7U);
			b->pending_200a--;
			if (st == 0U) {
				b->hw_adv_on = (target != 0U);
			} else if (target != 0U) {
				b->hw_adv_on = false;
			}
			evts |= VAYU_BT_ADV_RX_EVT_200A;
		}
	}
	if (events_out != NULL) {
		*events_out = evts;
	}
	return kept;
}

#endif /* _SYS_VAYU_BT_ADV_BRIDGE_H_ */
