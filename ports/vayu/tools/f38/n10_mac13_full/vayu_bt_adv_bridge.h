/*
 * vayu_bt_adv_bridge.h -- Broadcom 0xfce9 (BD_VSC_LE_META_*) -> HCI 4.0 legacy LE Advertising bridge.
 *
 * Strictly opt-in behind vayu_bt_adv_bridge=1 (default 0; also armed by vayu_mac_f38=1 unless
 * vayu_bt_adv_bridge=0).
 *
 * Why macOS 13.4 AirDrop (Finder / sharingd + bluetoothd + libbt_mac_kc.dylib) needs this on WCN3990:
 *   Apple's bluetoothd sends Broadcom-proprietary LE_META multi-advertising commands (opcode 0xfce9,
 *   sub-opcodes 0x01/0x02/0x03/0x04/0x05 and Apple Continuity 0x32/0x35/0x1e, captured live in
 *   airdrop_bt_log.txt) to broadcast Continuity / AirDrop beacons (AD 0xFF Company ID 0x004C).
 *   Qualcomm WCN3990 has no Broadcom 0xfce9 offload, so either returning fake status 0 drops the beacon
 *   silently, or refusing 0xfce9 with 0x01 leaves bluetoothd retrying 0xfce9 without advertising.
 *
 *   This bridge translates 0xfce9 sub-opcodes into real HCI 4.0 legacy LE advertising commands on the
 *   WCN3990 UART (0x2005 Set Random Address, 0x2006 Set Adv Params, 0x2008 Set Adv Data, 0x2009 Set
 *   Scan Response Data, 0x200a Set Adv Enable), hides their real controller Command Complete events
 *   from bluetoothd, and answers bluetoothd's 0xfce9 with a clean status-0 empty-body CC (satisfying
 *   bluetoothd's strict empty-body sub-opcode check).
 *
 * Pure C11, zero kernel/Apple headers: compiles in both bsd/dev/vayu_bt.c and host C11 unit tests.
 */
#ifndef _VAYU_BT_ADV_BRIDGE_H_
#define _VAYU_BT_ADV_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VAYU_BT_ADV_OPCODE_FCE9     0xfce9u
#define VAYU_BT_ADV_MAX_DATA        31u
#define VAYU_BT_ADV_OUT_MAX         160u
#define VAYU_BT_ADV_HIDE_MAX        16u

/* HCI 4.0 legacy LE advertising opcodes */
#define VAYU_HCI_LE_SET_RAND_ADDR   0x2005u
#define VAYU_HCI_LE_SET_ADV_PARAMS  0x2006u
#define VAYU_HCI_LE_SET_ADV_DATA    0x2008u
#define VAYU_HCI_LE_SET_SCAN_RSP    0x2009u
#define VAYU_HCI_LE_SET_ADV_ENABLE  0x200au

typedef struct {
	uint16_t min_interval;                  /* 0.625 ms units, clamped 0x0020..0x4000 */
	uint16_t max_interval;
	uint8_t  adv_type;                      /* 0x00 ADV_IND, 0x02 ADV_SCAN_IND, 0x03 ADV_NONCONN_IND */
	uint8_t  own_addr_type;                 /* 0x00 public, 0x01 random */
	uint8_t  ch_map;                        /* bitmask ch 37/38/39 (default 0x07) */
	uint8_t  filter_policy;
	bool     have_rand_addr;
	uint8_t  rand_addr[6];
	uint8_t  adv_data[VAYU_BT_ADV_MAX_DATA];
	uint8_t  adv_len;
	uint8_t  scan_rsp[VAYU_BT_ADV_MAX_DATA];
	uint8_t  scan_rsp_len;
	bool     adv_enabled;
	/* FIFO of controller CC opcodes to hide from bluetoothd */
	uint16_t hide_q[VAYU_BT_ADV_HIDE_MAX];
	uint32_t hide_head;
	uint32_t hide_count;
	/* Partial RX event buffer when inspecting an incoming 7-byte CC */
	uint8_t  rx_hold[8];
	uint32_t rx_held;
	/* Telemetry */
	uint32_t fce9_seen;
	uint32_t legacy_emitted;
	uint32_t cc_hidden;
} vayu_bt_adv_bridge_t;

static inline void
vayu_bt_adv_bridge_init(vayu_bt_adv_bridge_t *b)
{
	if (b == NULL) {
		return;
	}
	memset(b, 0, sizeof(*b));
	b->min_interval = 0x00a0u;              /* 100 ms (Apple Continuity default) */
	b->max_interval = 0x00f0u;              /* 150 ms */
	b->adv_type = 0x00u;                    /* ADV_IND */
	b->own_addr_type = 0x00u;               /* upgraded to 0x01 once random addr known */
	b->ch_map = 0x07u;                      /* all 3 advertising channels */
	b->filter_policy = 0x00u;
}

static inline void
vayu_bt_adv_bridge_note_rand_addr(vayu_bt_adv_bridge_t *b, const uint8_t addr[6])
{
	if (b == NULL || addr == NULL) {
		return;
	}
	memcpy(b->rand_addr, addr, 6);
	b->have_rand_addr = true;
	b->own_addr_type = 0x01u;
}

static inline bool
vayu_bt_adv_hide_push(vayu_bt_adv_bridge_t *b, uint16_t opcode)
{
	if (b->hide_count >= VAYU_BT_ADV_HIDE_MAX) {
		return false;
	}
	uint32_t idx = (b->hide_head + b->hide_count) % VAYU_BT_ADV_HIDE_MAX;
	b->hide_q[idx] = opcode;
	b->hide_count++;
	return true;
}

static inline bool
vayu_bt_adv_append_cmd(vayu_bt_adv_bridge_t *b, uint8_t *out, uint32_t out_cap, uint32_t *out_len,
    uint16_t opcode, const uint8_t *params, uint8_t plen)
{
	uint32_t need = 4u + (uint32_t)plen;
	if (*out_len + need > out_cap || b->hide_count >= VAYU_BT_ADV_HIDE_MAX) {
		return false;
	}
	out[*out_len + 0] = 0x01u;              /* H4 Command */
	out[*out_len + 1] = (uint8_t)(opcode & 0xffu);
	out[*out_len + 2] = (uint8_t)(opcode >> 8);
	out[*out_len + 3] = plen;
	if (plen != 0 && params != NULL) {
		memcpy(out + *out_len + 4, params, plen);
	}
	*out_len += need;
	(void)vayu_bt_adv_hide_push(b, opcode);
	b->legacy_emitted++;
	return true;
}

/* Validate a chain of BLE AD structures (length, type, data...); returns valid length <= 31. */
static inline uint8_t
vayu_bt_adv_valid_ad_len(const uint8_t *buf, uint32_t avail)
{
	uint32_t off = 0;
	uint32_t max_len = avail < VAYU_BT_ADV_MAX_DATA ? avail : VAYU_BT_ADV_MAX_DATA;

	while (off < max_len) {
		uint8_t elen = buf[off];
		if (elen == 0) {
			break;
		}
		if (off + 1u + (uint32_t)elen > max_len) {
			break;
		}
		off += 1u + (uint32_t)elen;
	}
	return (uint8_t)off;
}

/*
 * Extract BLE AD payload from Apple Broadcom 0xfce9 sub-opcode 0x32 (54-byte Continuity multi-adv).
 * First searches for Apple Manufacturer Specific Data AD structure (<len> 0xFF 0x4C 0x00 ...) anywhere
 * inside payload[2..plen], taking any valid AD structures starting at or preceding it; falls back to
 * scanning for the first valid non-zero AD structure if no 0x004C tag is present.
 */
static inline uint8_t
vayu_bt_adv_extract_apple_32(const uint8_t *params, uint32_t plen, uint8_t dst[VAYU_BT_ADV_MAX_DATA])
{
	if (plen < 4) {
		return 0;
	}
	/* 1. Direct search for Apple Continuity Manufacturer Specific Data: <ad_len> 0xFF 0x4C 0x00 */
	for (uint32_t i = 2; i + 4 <= plen; i++) {
		uint8_t ad_len = params[i];
		if (ad_len >= 3 && ad_len <= 30 && params[i + 1] == 0xffu &&
		    params[i + 2] == 0x4cu && params[i + 3] == 0x00u &&
		    i + 1u + (uint32_t)ad_len <= plen) {
			/* Include preceding 3-byte Flags AD (02 01 XX) if immediately before */
			uint32_t start = i;
			if (start >= 5 && params[start - 3] == 0x02u && params[start - 2] == 0x01u) {
				start -= 3;
			}
			uint8_t n = vayu_bt_adv_valid_ad_len(params + start, plen - start);
			if (n != 0) {
				memcpy(dst, params + start, n);
				return n;
			}
		}
	}
	/* 2. Standard length-prefixed AD payload at params[2] if plausible */
	if (plen >= 5 && params[2] >= 2 && params[2] <= VAYU_BT_ADV_MAX_DATA &&
	    3u + (uint32_t)params[2] <= plen) {
		uint8_t n = vayu_bt_adv_valid_ad_len(params + 3, params[2]);
		if (n != 0) {
			memcpy(dst, params + 3, n);
			return n;
		}
	}
	return 0;
}

static inline void
vayu_bt_adv_emit_start(vayu_bt_adv_bridge_t *b, uint8_t *out, uint32_t out_cap, uint32_t *out_len)
{
	uint8_t dis = 0x00u;
	uint8_t en = 0x01u;
	uint8_t p_params[15];
	uint8_t p_data[32];

	/* 1. Disable advertising first so 0x2006 / 0x2008 never fail with Command Disallowed (0x0c) */
	if (b->adv_enabled) {
		(void)vayu_bt_adv_append_cmd(b, out, out_cap, out_len, VAYU_HCI_LE_SET_ADV_ENABLE, &dis, 1);
	}
	/* 2. 0x2006 LE Set Advertising Parameters */
	memset(p_params, 0, sizeof(p_params));
	p_params[0] = (uint8_t)(b->min_interval & 0xffu);
	p_params[1] = (uint8_t)(b->min_interval >> 8);
	p_params[2] = (uint8_t)(b->max_interval & 0xffu);
	p_params[3] = (uint8_t)(b->max_interval >> 8);
	p_params[4] = b->adv_type;
	p_params[5] = b->have_rand_addr ? 0x01u : b->own_addr_type;
	p_params[6] = 0x00u;                    /* peer addr type */
	/* p_params[7..12] = 0 peer addr */
	p_params[13] = b->ch_map != 0 ? b->ch_map : 0x07u;
	p_params[14] = b->filter_policy;
	(void)vayu_bt_adv_append_cmd(b, out, out_cap, out_len, VAYU_HCI_LE_SET_ADV_PARAMS, p_params, 15);

	/* 3. 0x2008 LE Set Advertising Data (always 32 bytes: len + 31 zero-padded payload) */
	memset(p_data, 0, sizeof(p_data));
	if (b->adv_len > 0) {
		p_data[0] = b->adv_len;
		memcpy(p_data + 1, b->adv_data, b->adv_len);
	}
	(void)vayu_bt_adv_append_cmd(b, out, out_cap, out_len, VAYU_HCI_LE_SET_ADV_DATA, p_data, 32);

	/* 4. Optional 0x2009 LE Set Scan Response Data */
	if (b->scan_rsp_len > 0) {
		memset(p_data, 0, sizeof(p_data));
		p_data[0] = b->scan_rsp_len;
		memcpy(p_data + 1, b->scan_rsp, b->scan_rsp_len);
		(void)vayu_bt_adv_append_cmd(b, out, out_cap, out_len, VAYU_HCI_LE_SET_SCAN_RSP, p_data, 32);
	}

	/* 5. 0x200a LE Set Advertising Enable (1) */
	if (vayu_bt_adv_append_cmd(b, out, out_cap, out_len, VAYU_HCI_LE_SET_ADV_ENABLE, &en, 1)) {
		b->adv_enabled = true;
	}
}

static inline void
vayu_bt_adv_emit_stop(vayu_bt_adv_bridge_t *b, uint8_t *out, uint32_t out_cap, uint32_t *out_len)
{
	uint8_t dis = 0x00u;

	if (!b->adv_enabled) {
		return;
	}
	if (vayu_bt_adv_append_cmd(b, out, out_cap, out_len, VAYU_HCI_LE_SET_ADV_ENABLE, &dis, 1)) {
		b->adv_enabled = false;
	}
}

/*
 * Process one complete outbound H4 packet from bluetoothd.
 * Returns true if the packet was 0xfce9 and consumed by the bridge (caller MUST answer bluetoothd
 * with a synthetic CC status 0x00 empty body for 0xfce9, and transmit out[0..*out_len) to the UART).
 * Returns false for any non-0xfce9 packet (also snoops 0x0c03 Reset and 0x2005/0xfd48 rand addr).
 */
static inline bool
vayu_bt_adv_bridge_tx(vayu_bt_adv_bridge_t *b, const uint8_t *pkt, uint32_t len,
    uint8_t *out, uint32_t out_cap, uint32_t *out_len)
{
	if (out_len != NULL) {
		*out_len = 0;
	}
	if (b == NULL || pkt == NULL || len < 4 || pkt[0] != 0x01u) {
		return false;
	}
	uint16_t opcode = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
	uint32_t plen = pkt[3];
	if (4u + plen > len) {
		return false;
	}
	const uint8_t *params = pkt + 4;

	/* Snoop HCI Reset and random address updates */
	if (opcode == 0x0c03u) {
		vayu_bt_adv_bridge_init(b);
		return false;
	}
	if (opcode == VAYU_HCI_LE_SET_RAND_ADDR && plen == 6) {
		vayu_bt_adv_bridge_note_rand_addr(b, params);
		return false;
	}
	if (opcode == 0xfd48u && plen == 7 && params[0] == 0x01u) {
		vayu_bt_adv_bridge_note_rand_addr(b, params + 1);
		return false;
	}
	if (opcode != VAYU_BT_ADV_OPCODE_FCE9) {
		return false;
	}

	b->fce9_seen++;
	if (plen == 0 || out == NULL || out_len == NULL) {
		return true;
	}
	uint8_t subop = params[0];

	switch (subop) {
	case 0x01u: {
		/* Multi-Adv Set Params (standard 24 B or Apple compact 5 B: 01 <int_lo> <int_hi> ...) */
		if (plen >= 5) {
			uint16_t min_i = (uint16_t)params[1] | ((uint16_t)params[2] << 8);
			uint16_t max_i = (plen >= 6) ? ((uint16_t)params[3] | ((uint16_t)params[4] << 8)) : min_i;
			if (min_i < 0x0020u || min_i > 0x4000u) min_i = 0x00a0u;
			if (max_i < min_i || max_i > 0x4000u) max_i = min_i;
			b->min_interval = min_i;
			b->max_interval = max_i;
			if (plen >= 15) {
				b->adv_type = params[5] <= 3 ? params[5] : 0x00u;
				if (params[13] != 0) b->ch_map = params[13] & 0x07u;
				b->filter_policy = params[14] <= 3 ? params[14] : 0x00u;
			}
		}
		break;
	}
	case 0x02u: {
		/* Standard Broadcom Multi-Adv Set Advertising Data: 02 <len> <data[0..31]> [<inst>] */
		if (plen >= 2) {
			uint8_t dlen = params[1];
			if (dlen > VAYU_BT_ADV_MAX_DATA) dlen = VAYU_BT_ADV_MAX_DATA;
			if (2u + (uint32_t)dlen > plen) dlen = (uint8_t)(plen - 2u);
			b->adv_len = dlen;
			if (dlen != 0) {
				memcpy(b->adv_data, params + 2, dlen);
			}
			if (b->adv_enabled && b->adv_len > 0) {
				vayu_bt_adv_emit_start(b, out, out_cap, out_len);
			}
		}
		break;
	}
	case 0x03u: {
		/* Standard Broadcom Multi-Adv Set Scan Response Data: 03 <len> <data[0..31]> [<inst>] */
		if (plen >= 2) {
			uint8_t dlen = params[1];
			if (dlen > VAYU_BT_ADV_MAX_DATA) dlen = VAYU_BT_ADV_MAX_DATA;
			if (2u + (uint32_t)dlen > plen) dlen = (uint8_t)(plen - 2u);
			b->scan_rsp_len = dlen;
			if (dlen != 0) {
				memcpy(b->scan_rsp, params + 2, dlen);
			}
		}
		break;
	}
	case 0x04u: {
		/* Standard Broadcom Multi-Adv Set Random Address: 04 <addr[6]> [<inst>] */
		if (plen >= 7) {
			vayu_bt_adv_bridge_note_rand_addr(b, params + 1);
			(void)vayu_bt_adv_append_cmd(b, out, out_cap, out_len,
			    VAYU_HCI_LE_SET_RAND_ADDR, b->rand_addr, 6);
		}
		break;
	}
	case 0x05u: {
		/* Multi-Adv Enable: standard 05 <en> <inst> (plen 3), or Apple 14-byte config (plen >= 14) */
		bool enable = false;
		if (plen == 3) {
			enable = params[1] != 0;
		} else if (plen >= 14) {
			/* Apple 0x05 config observed in live log (05 00.. 02 04 00 00): enable if adv_len > 0 */
			enable = (b->adv_len > 0);
		} else if (plen >= 2) {
			enable = params[1] != 0;
		}
		if (enable && b->adv_len > 0) {
			vayu_bt_adv_emit_start(b, out, out_cap, out_len);
		} else if (!enable) {
			vayu_bt_adv_emit_stop(b, out, out_cap, out_len);
		}
		break;
	}
	case 0x32u: {
		/* Apple Broadcom Continuity Multi-Adv Data (54 bytes in airdrop_bt_log.txt) */
		uint8_t extracted[VAYU_BT_ADV_MAX_DATA];
		uint8_t n = vayu_bt_adv_extract_apple_32(params, plen, extracted);
		if (n > 0) {
			b->adv_len = n;
			memcpy(b->adv_data, extracted, n);
			vayu_bt_adv_emit_start(b, out, out_cap, out_len);
		}
		break;
	}
	case 0x35u: {
		/* Apple Broadcom Multi-Adv state toggle (02: 35 <state/inst>) */
		if (plen >= 2 && params[1] == 0x00u) {
			vayu_bt_adv_emit_stop(b, out, out_cap, out_len);
		} else if (b->adv_len > 0) {
			vayu_bt_adv_emit_start(b, out, out_cap, out_len);
		}
		break;
	}
	case 0x1eu: {
		/* Apple Broadcom Multi-Adv clear / stop (01: 1e) */
		vayu_bt_adv_emit_stop(b, out, out_cap, out_len);
		b->adv_len = 0;
		break;
	}
	default:
		/* Unknown 0xfce9 sub-opcode: still answered with status 0 empty body so bluetoothd never stalls */
		break;
	}

	return true;
}

/*
 * Filter one inbound UART byte from the WCN3990 controller.
 * Hides any 7-byte Command Complete event (04 0e 04 <n> <op_lo> <op_hi> <status>) matching the head
 * of hide_q[]; passes all other bytes through unchanged into out[*out_len..].
 */
static inline void
vayu_bt_adv_bridge_rx_byte(vayu_bt_adv_bridge_t *b, uint8_t byte, bool packet_boundary,
    uint8_t *out, uint32_t out_cap, uint32_t *out_len)
{
	if (b == NULL || out == NULL || out_len == NULL) {
		return;
	}
	if (b->rx_held == 0) {
		if (b->hide_count == 0 || !packet_boundary || byte != 0x04u) {
			if (*out_len < out_cap) {
				out[(*out_len)++] = byte;
			}
			return;
		}
		b->rx_hold[0] = byte;
		b->rx_held = 1;
		return;
	}

	b->rx_hold[b->rx_held++] = byte;
	/* Check match against 04 0e 04 <num_pkts> <op_lo> <op_hi> <status> */
	bool mismatch = false;
	if (b->rx_held == 2 && b->rx_hold[1] != 0x0eu) {
		mismatch = true;
	} else if (b->rx_held == 3 && b->rx_hold[2] != 0x04u) {
		mismatch = true;
	} else if (b->rx_held == 6) {
		uint16_t got = (uint16_t)b->rx_hold[4] | ((uint16_t)b->rx_hold[5] << 8);
		uint16_t want = b->hide_q[b->hide_head];
		if (got != want) {
			mismatch = true;
		}
	}

	if (mismatch) {
		for (uint32_t i = 0; i < b->rx_held && *out_len < out_cap; i++) {
			out[(*out_len)++] = b->rx_hold[i];
		}
		b->rx_held = 0;
		return;
	}

	if (b->rx_held == 7) {
		/* Matched head of hide_q: consume and hide this CC from bluetoothd */
		b->hide_head = (b->hide_head + 1u) % VAYU_BT_ADV_HIDE_MAX;
		b->hide_count--;
		b->cc_hidden++;
		b->rx_held = 0;
	}
}

#endif /* _VAYU_BT_ADV_BRIDGE_H_ */
