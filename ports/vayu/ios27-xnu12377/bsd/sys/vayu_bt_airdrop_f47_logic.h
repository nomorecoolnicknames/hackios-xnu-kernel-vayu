/*
 * vayu_bt_airdrop_f47_logic.h -- Track F47-02: Pure freestanding C11 BLE Continuity TX Bridge.
 *
 * Root cause proved from live i16-f46 logs + iOS 16.5 (20F66) & macOS bluetoothd disassembly:
 *   1. Apple's 0xfce9 (BD_VSC_LE_META_*) is 100% RX scan-matching offload (0x01 ENA_FEATURES,
 *      0x05 PCFServiceUUID, 0x07 ScanFilterUUID, 0x1e ClearAllMatchingRules, 0x32 MatchingRules
 *      52B pattern+mask+flags where first_nz_off=50 is flags, 0x35 ClearMatchingAddressList).
 *      It NEVER carries TX advertising payloads.
 *   2. Real Apple BLE Continuity / AirDrop TX uses Broadcom Multi-Adv opcodes 0xfd48..0xfd4e:
 *        - 0xfd48 (_BCM_CreateMultipleAdvInstance):  len=7  [addr_type(1), addr(6)]
 *            Reply parser _BCM_CreateMultiAdvInstParser expects CC status=0 + 1B inst_id!
 *            (Returning status=0x01 caused inst=0xff -> bluetoothd aborted before 0xfd4a..0xfd4d!)
 *        - 0xfd49 (_BCM_RemoveMultipleAdvInstance):  len=1  [inst(1)]
 *        - 0xfd4a (_BCM_SetMultipleAdvInstanceParams): len=8 [inst(1), min(2), max(2), type(1), chmap(1), fp(1)]
 *        - 0xfd4b (_BCM_SetMultipleAdvInstanceData): len=33 [inst(1), dlen(1), data(31)]  <- 0x004C Continuity/AirDrop!
 *        - 0xfd4c (_BCM_SetMultipleScanRspInstanceData): len=33 [inst(1), dlen(1), data(31)]
 *        - 0xfd4d (_BCM_SetMultipleAdvInstanceEnable): len=7 [inst(1), en(1), dur(4), flag(1)]
 *        - 0xfd4e (_BCM_UpdateMultipleAdvInstanceAddress): len=8 [inst(1), addr_type(1), addr(6)]
 *      Reply parser for 0xfd49..0xfd4e is 0x100123340 (status-only CC, 0 extra bytes).
 *
 * This module implements a multi-instance (up to 8 instances) priority multiplexer that translates
 * 0xfd48..0xfd4e (plus legacy 0xfd54 & 0xfce9 compatibility) into Bluetooth Core 5.x standard
 * Legacy LE Advertising commands (0x2005/0x2006/0x2008/0x2009/0x200a, with spec-compliant
 * 0x200c scan pause/resume around 0x2005 per Core 5.x Vol 4 Part E §7.8.4) for WCN3990, and
 * provides a strict H4 packet-boundary RX filter that hides only bridge-originated CCs without
 * ever corrupting 0x3e LE Advertising Reports or ACL/SCO streams.
 *
 * Zero kernel dependencies, zero dynamic allocation, zero secret logging (never formats raw MACs
 * or Apple ID hashes). Strictly opt-in behind vayu_airdrop_f47=1 or vayu_bt_adv_bridge=2|3
 * (default 0; preserves vayu_airdrop_f38=1 / vayu_bt_adv_bridge=1 unchanged).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_BT_AIRDROP_F47_LOGIC_H_
#define _SYS_VAYU_BT_AIRDROP_F47_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* H4 packet indicators & HCI event codes */
#define VAYU_F47_H4_CMD                 0x01U
#define VAYU_F47_H4_ACL                 0x02U
#define VAYU_F47_H4_SCO                 0x03U
#define VAYU_F47_H4_EVT                 0x04U
#define VAYU_F47_H4_ISO                 0x05U
#define VAYU_F47_EVT_CC                 0x0eU

/* Standard Bluetooth Core 5.x HCI opcodes */
#define VAYU_F47_OP_RESET               0x0c03U
#define VAYU_F47_OP_LE_SET_RAND_ADDR    0x2005U
#define VAYU_F47_OP_LE_SET_ADV_PARAMS   0x2006U
#define VAYU_F47_OP_LE_SET_ADV_DATA     0x2008U
#define VAYU_F47_OP_LE_SET_SCAN_RSP     0x2009U
#define VAYU_F47_OP_LE_SET_ADV_ENABLE   0x200aU
#define VAYU_F47_OP_LE_SET_SCAN_PARAMS  0x200bU
#define VAYU_F47_OP_LE_SET_SCAN_ENABLE  0x200cU

/* Apple / Broadcom Vendor Specific Commands (OGF 0x3f) */
#define VAYU_F47_OP_APPLE_LE_META       0xfce9U
#define VAYU_F47_OP_BCM_CREATE_MADV     0xfd48U
#define VAYU_F47_OP_BCM_REMOVE_MADV     0xfd49U
#define VAYU_F47_OP_BCM_SET_MADV_PARAMS 0xfd4aU
#define VAYU_F47_OP_BCM_SET_MADV_DATA   0xfd4bU
#define VAYU_F47_OP_BCM_SET_MADV_SCAN   0xfd4cU
#define VAYU_F47_OP_BCM_SET_MADV_ENABLE 0xfd4dU
#define VAYU_F47_OP_BCM_UPD_MADV_ADDR   0xfd4eU
#define VAYU_F47_OP_BCM_ANDROID_MADV    0xfd54U

/* HCI status codes */
#define VAYU_F47_HCI_OK                 0x00U
#define VAYU_F47_HCI_UNKNOWN_CMD        0x01U
#define VAYU_F47_HCI_MEM_EXCEEDED       0x07U
#define VAYU_F47_HCI_INVALID_PARAMS     0x12U

/* Limits & Core 5.x advertising defaults */
#define VAYU_F47_MAX_INST               8U
#define VAYU_F47_ADV_DATA_MAX           31U
#define VAYU_F47_OUT_MAX                256U
#define VAYU_F47_RING_SIZE              16U
#define VAYU_F47_RX_TIMEOUT_CALLS       512U

#define VAYU_F47_ADV_INT_MIN_DEFAULT    0x00a0U /* 100 ms (160 * 0.625 ms) */
#define VAYU_F47_ADV_INT_MAX_DEFAULT    0x00f0U /* 150 ms (240 * 0.625 ms) */
#define VAYU_F47_ADV_INT_MIN_BOUND      0x0020U /* 20 ms (Core 5.x minimum for ADV_IND) */
#define VAYU_F47_ADV_INT_NONCONN_MIN    0x00a0U /* 100 ms (safe WCN3990 floor for ADV_NONCONN/SCAN_IND) */
#define VAYU_F47_ADV_INT_MAX_BOUND      0x4000U /* 10.24 s */
#define VAYU_F47_ADV_TYPE_IND           0x00U
#define VAYU_F47_ADV_TYPE_SCAN_IND      0x02U
#define VAYU_F47_ADV_TYPE_NONCONN_IND   0x03U
#define VAYU_F47_ADV_CHMAP_ALL          0x07U

/* RX filter event flags */
#define VAYU_F47_RX_EVT_2005            0x01U
#define VAYU_F47_RX_EVT_2006            0x02U
#define VAYU_F47_RX_EVT_2008            0x04U
#define VAYU_F47_RX_EVT_2009            0x08U
#define VAYU_F47_RX_EVT_200A            0x10U
#define VAYU_F47_RX_EVT_200C            0x20U
#define VAYU_F47_RX_EVT_EXPIRED         0x80U

/* Mode values */
#define VAYU_F47_MODE_OFF               0U
#define VAYU_F47_MODE_F38_COMPAT        1U      /* Handled by legacy vayu_bt_adv_bridge.h */
#define VAYU_F47_MODE_MADV              2U      /* Full 0xfd48..0xfd4e multi-adv -> legacy LE TX */
#define VAYU_F47_MODE_MADV_VERBOSE      3U      /* Mode 2 + redacted Continuity TX diagnostics */

struct vayu_f47_inst {
	bool     allocated;
	bool     enabled;
	bool     has_addr;
	uint8_t  addr_type;                     /* 0x00 public, 0x01 random */
	uint8_t  addr[6];                       /* HCI LE byte order (NEVER logged!) */

	bool     has_params;
	uint16_t interval_min;
	uint16_t interval_max;
	uint8_t  adv_type;
	uint8_t  ch_map;
	uint8_t  filter_policy;

	uint8_t  adv_data[VAYU_F47_ADV_DATA_MAX];
	uint8_t  adv_data_len;
	uint8_t  scan_rsp[VAYU_F47_ADV_DATA_MAX];
	uint8_t  scan_rsp_len;

	int      continuity_type;               /* Apple 0x004C sub-TLV type or -1 */
	bool     flags_connectable;
	uint32_t seq;                           /* Monotonic update counter for tie-breaking */
};

struct vayu_f47_tx_result {
	bool     consumed;                      /* True: vendor cmd handled; do NOT send raw cmd to UART */
	uint16_t reply_opcode;                  /* Opcode for synthetic CC to bluetoothd */
	uint8_t  reply_status;                  /* HCI status byte for synthetic CC */
	uint8_t  reply_nparams;                 /* 0 (standard) or 1 (inst_id for 0xfd48) */
	uint8_t  reply_param0;                  /* inst_id when reply_nparams == 1 */
	uint32_t hci_len;                       /* Bytes of standard legacy LE HCI written to out_hci */
	bool     continuity_seen;               /* True if payload carries valid Apple 0x004C */
	int      continuity_type;               /* Continuity type byte, or -1 */
	uint8_t  inst_id;                       /* Instance ID affected, or 0xff */
	uint8_t  ad_len;                        /* AD length staged/transmitted */
	bool     is_rx_filter_noop;             /* True for 0xfce9 RX scan-filter commands */
};

struct vayu_f47_bridge {
	uint8_t  mode;                          /* 0=off, 2=madv, 3=madv+verbose */
	bool     airpods_floor;                 /* Enforce >= 100 ms TX interval floor */
	uint32_t seq_counter;

	/* Multi-instance table (0xfd48..0xfd4e & 0xfd54) */
	struct vayu_f47_inst inst[VAYU_F47_MAX_INST];

	/* Hardware controller state mirror */
	int      hw_active_inst;                /* -1 if none */
	bool     hw_adv_on;
	bool     hw_scan_on;
	uint8_t  hw_scan_filter_dup;
	bool     hw_rand_addr_valid;
	uint8_t  hw_rand_addr[6];
	bool     hw_params_valid;
	uint16_t hw_interval_min;
	uint16_t hw_interval_max;
	uint8_t  hw_adv_type;
	uint8_t  hw_own_addr_type;
	uint8_t  hw_ch_map;
	uint8_t  hw_filter_policy;
	uint8_t  hw_adv_data[VAYU_F47_ADV_DATA_MAX];
	uint8_t  hw_adv_data_len;
	uint8_t  hw_scan_rsp[VAYU_F47_ADV_DATA_MAX];
	uint8_t  hw_scan_rsp_len;

	/* Pending bridge-originated CCs to hide from bluetoothd */
	uint8_t  pending_2005;
	uint8_t  pending_2006;
	uint8_t  pending_2008;
	uint8_t  pending_2009;
	uint8_t  pending_200a;
	uint8_t  pending_200a_val[VAYU_F47_RING_SIZE];
	uint8_t  pending_200a_head;
	uint8_t  pending_200a_tail;
	uint8_t  pending_200c;
	uint8_t  pending_200c_val[VAYU_F47_RING_SIZE];
	uint8_t  pending_200c_head;
	uint8_t  pending_200c_tail;

	/* H4 packet-boundary RX framer + 7-byte CC matcher */
	uint8_t  rx_pkt_type;                   /* 0=at boundary; 0x01..0x05=in packet */
	uint8_t  rx_hdr_need;
	uint8_t  rx_hdr_got;
	uint16_t rx_pay_rem;
	uint8_t  rx_hdr_buf[4];
	uint8_t  rx_hold[7];
	uint8_t  rx_held;
	uint16_t rx_calls_left;
	uint8_t  last_cc_status;
	uint16_t last_cc_opcode;

	/* Redacted telemetry counters (ZERO secrets) */
	uint32_t fd48_created;
	uint32_t fd49_removed;
	uint32_t fd4a_params;
	uint32_t fd4b_data;
	uint32_t fd4c_scanrsp;
	uint32_t fd4d_enable;
	uint32_t fd4e_updaddr;
	uint32_t fce9_acked;
	uint32_t fd54_handled;
	uint32_t tx_2005;
	uint32_t tx_2006;
	uint32_t tx_2008;
	uint32_t tx_2009;
	uint32_t tx_200a;
	uint32_t tx_200c_pause;
	uint32_t rx_cc_hidden;
	uint32_t rx_cc_ok;
	uint32_t rx_cc_err;
	uint32_t continuity_tx;
	uint32_t airdrop_tx;
};

static inline uint16_t
vayu_f47_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* Safe non-secret Apple Continuity sub-TLV name lookup */
static inline const char *
vayu_f47_continuity_name(int ctype)
{
	switch (ctype) {
	case 0x05: return "AirDrop";
	case 0x06: return "HomeKit";
	case 0x07: return "AirPods";
	case 0x08: return "Siri";
	case 0x09: return "AirPlayTarget";
	case 0x0a: return "AirPlaySrc";
	case 0x0b: return "MagicSwitch";
	case 0x0c: return "Handoff";
	case 0x0d: return "TetheringTarget";
	case 0x0e: return "TetheringSrc";
	case 0x0f: return "NearbyAction";
	case 0x10: return "NearbyInfo";
	case 0x12: return "FindMy";
	case 0x13: return "NearbyActionV2";
	default:   return ctype >= 0 ? "Continuity" : "none";
	}
}

static inline void
vayu_f47_inst_clear(struct vayu_f47_inst *in)
{
	memset(in, 0, sizeof(*in));
	in->interval_min = VAYU_F47_ADV_INT_MIN_DEFAULT;
	in->interval_max = VAYU_F47_ADV_INT_MAX_DEFAULT;
	in->adv_type = VAYU_F47_ADV_TYPE_NONCONN_IND;
	in->ch_map = VAYU_F47_ADV_CHMAP_ALL;
	in->filter_policy = 0x00U;
	in->continuity_type = -1;
}

static inline void
vayu_f47_bridge_reset(struct vayu_f47_bridge *b, uint8_t mode)
{
	if (b == NULL) {
		return;
	}
	memset(b, 0, sizeof(*b));
	b->mode = mode;
	b->hw_active_inst = -1;
	for (uint32_t i = 0; i < VAYU_F47_MAX_INST; i++) {
		vayu_f47_inst_clear(&b->inst[i]);
	}
}

static inline bool
vayu_f47_bridge_is_madv_opcode(uint16_t opcode)
{
	return (opcode >= VAYU_F47_OP_BCM_CREATE_MADV && opcode <= VAYU_F47_OP_BCM_UPD_MADV_ADDR) ||
	       opcode == VAYU_F47_OP_APPLE_LE_META ||
	       opcode == VAYU_F47_OP_BCM_ANDROID_MADV;
}

/*
 * Parse and validate a BLE AD structure chain [len, type, payload...] <= 31B.
 * Walks compound Apple Manufacturer Specific Data (0xFF 0x4C 0x00) sub-TLVs and prefers
 * reporting AirDrop (0x05) whenever present inside a compound payload (e.g., 0x10 + 0x05).
 */
static inline bool
vayu_f47_parse_ad(const uint8_t *ad, size_t len, uint8_t *trimmed_len_out,
    int *continuity_type_out, bool *connectable_out)
{
	size_t off = 0;
	int ctype = -1;
	bool conn = false;
	bool any = false;

	if (trimmed_len_out != NULL) *trimmed_len_out = 0U;
	if (continuity_type_out != NULL) *continuity_type_out = -1;
	if (connectable_out != NULL) *connectable_out = false;
	if (ad == NULL || len == 0 || len > VAYU_F47_ADV_DATA_MAX) {
		return false;
	}

	while (off < len) {
		uint8_t flen = ad[off];
		if (flen == 0U) {
			if (!any) {
				return false;
			}
			for (size_t k = off; k < len; k++) {
				if (ad[k] != 0U) {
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
			uint8_t flags = ad[off + 2U];
			if ((flags & 0x03U) != 0U) {
				conn = true;
			}
		} else if (ad_type == 0xffU && flen >= 4U &&
		    ad[off + 2U] == 0x4cU && ad[off + 3U] == 0x00U) {
			size_t mpos = off + 4U;
			size_t mend = off + 1U + (size_t)flen;
			uint8_t first_sub = ad[mpos];
			bool saw_airdrop = false;
			if (flen >= 5U && mpos + 2U <= mend) {
				size_t walk = mpos;
				bool clean_chain = true;
				while (walk < mend) {
					if (walk + 2U > mend) {
						clean_chain = false;
						break;
					}
					uint8_t st = ad[walk];
					uint8_t sl = ad[walk + 1U];
					if (st == 0x00U || walk + 2U + (size_t)sl > mend) {
						clean_chain = false;
						break;
					}
					if (st == 0x05U) {
						if (sl < 0x01U) {
							return false;
						}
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
			if (saw_airdrop) {
				ctype = 0x05;
			} else if (ctype < 0) {
				ctype = (int)first_sub;
			}
		}
		any = true;
		off += 1U + (size_t)flen;
	}
	if (!any) {
		return false;
	}
	if (trimmed_len_out != NULL) {
		*trimmed_len_out = (uint8_t)(off <= VAYU_F47_ADV_DATA_MAX ? off : VAYU_F47_ADV_DATA_MAX);
	}
	if (continuity_type_out != NULL) *continuity_type_out = ctype;
	if (connectable_out != NULL) *connectable_out = conn;
	return true;
}

static inline bool
vayu_f47_append(uint8_t *out, uint32_t *out_len, uint32_t cap, const uint8_t *src, uint32_t n)
{
	if (out == NULL || out_len == NULL || *out_len + n > cap) {
		return false;
	}
	memcpy(out + *out_len, src, n);
	*out_len += n;
	return true;
}

static inline bool
vayu_f47_emit_2005(struct vayu_f47_bridge *b, const uint8_t addr[6],
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	uint8_t cmd[10];

	cmd[0] = VAYU_F47_H4_CMD;
	cmd[1] = 0x05U;
	cmd[2] = 0x20U;
	cmd[3] = 0x06U;
	memcpy(cmd + 4, addr, 6);
	if (!vayu_f47_append(out, out_len, cap, cmd, (uint32_t)sizeof(cmd))) {
		return false;
	}
	b->pending_2005++;
	b->rx_calls_left = VAYU_F47_RX_TIMEOUT_CALLS;
	memcpy(b->hw_rand_addr, addr, 6);
	b->hw_rand_addr_valid = true;
	b->tx_2005++;
	return true;
}

static inline bool
vayu_f47_emit_200c(struct vayu_f47_bridge *b, uint8_t enable, uint8_t filter_dup,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	uint8_t cmd[6] = {
		VAYU_F47_H4_CMD, 0x0cU, 0x20U, 0x02U,
		enable ? 0x01U : 0x00U, filter_dup ? 0x01U : 0x00U
	};

	if (!vayu_f47_append(out, out_len, cap, cmd, (uint32_t)sizeof(cmd))) {
		return false;
	}
	if (b->pending_200c < VAYU_F47_RING_SIZE) {
		b->pending_200c_val[b->pending_200c_tail & (VAYU_F47_RING_SIZE - 1U)] = enable ? 1U : 0U;
		b->pending_200c_tail = (uint8_t)((b->pending_200c_tail + 1U) & (VAYU_F47_RING_SIZE - 1U));
		b->pending_200c++;
	}
	b->rx_calls_left = VAYU_F47_RX_TIMEOUT_CALLS;
	b->hw_scan_on = (enable != 0U);
	b->tx_200c_pause++;
	return true;
}

static inline bool
vayu_f47_emit_200a(struct vayu_f47_bridge *b, uint8_t enable,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	uint8_t cmd[5] = { VAYU_F47_H4_CMD, 0x0aU, 0x20U, 0x01U, enable ? 0x01U : 0x00U };

	if (!vayu_f47_append(out, out_len, cap, cmd, (uint32_t)sizeof(cmd))) {
		return false;
	}
	if (b->pending_200a < VAYU_F47_RING_SIZE) {
		b->pending_200a_val[b->pending_200a_tail & (VAYU_F47_RING_SIZE - 1U)] = enable ? 1U : 0U;
		b->pending_200a_tail = (uint8_t)((b->pending_200a_tail + 1U) & (VAYU_F47_RING_SIZE - 1U));
		b->pending_200a++;
	}
	b->rx_calls_left = VAYU_F47_RX_TIMEOUT_CALLS;
	b->hw_adv_on = (enable != 0U);
	b->tx_200a++;
	return true;
}

static inline bool
vayu_f47_emit_2006(struct vayu_f47_bridge *b,
    uint16_t imin, uint16_t imax, uint8_t adv_type, uint8_t own_addr_type,
    uint8_t ch_map, uint8_t filter_policy,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	uint8_t cmd[19];

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = VAYU_F47_H4_CMD;
	cmd[1] = 0x06U;
	cmd[2] = 0x20U;
	cmd[3] = 0x0fU;
	cmd[4] = (uint8_t)(imin & 0xffU);
	cmd[5] = (uint8_t)(imin >> 8);
	cmd[6] = (uint8_t)(imax & 0xffU);
	cmd[7] = (uint8_t)(imax >> 8);
	cmd[8] = adv_type;
	cmd[9] = own_addr_type;
	cmd[10] = 0x00U;                        /* Peer_Address_Type */
	cmd[17] = ch_map;
	cmd[18] = filter_policy;

	if (!vayu_f47_append(out, out_len, cap, cmd, (uint32_t)sizeof(cmd))) {
		return false;
	}
	b->pending_2006++;
	b->rx_calls_left = VAYU_F47_RX_TIMEOUT_CALLS;
	b->hw_params_valid = true;
	b->hw_interval_min = imin;
	b->hw_interval_max = imax;
	b->hw_adv_type = adv_type;
	b->hw_own_addr_type = own_addr_type;
	b->hw_ch_map = ch_map;
	b->hw_filter_policy = filter_policy;
	b->tx_2006++;
	return true;
}

static inline bool
vayu_f47_emit_data(struct vayu_f47_bridge *b, uint16_t opcode,
    const uint8_t *data, uint8_t data_len,
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	uint8_t cmd[36];

	if (data_len > VAYU_F47_ADV_DATA_MAX) {
		data_len = VAYU_F47_ADV_DATA_MAX;
	}
	memset(cmd, 0, sizeof(cmd));
	cmd[0] = VAYU_F47_H4_CMD;
	cmd[1] = (uint8_t)(opcode & 0xffU);
	cmd[2] = (uint8_t)(opcode >> 8);
	cmd[3] = 0x20U;                         /* Core 5.x §7.8.7/7.8.8: always 32 parameter bytes */
	cmd[4] = data_len;
	if (data_len != 0U && data != NULL) {
		memcpy(cmd + 5, data, data_len);
	}
	if (!vayu_f47_append(out, out_len, cap, cmd, (uint32_t)sizeof(cmd))) {
		return false;
	}
	if (opcode == VAYU_F47_OP_LE_SET_ADV_DATA) {
		b->pending_2008++;
		memset(b->hw_adv_data, 0, sizeof(b->hw_adv_data));
		if (data_len != 0U && data != NULL) {
			memcpy(b->hw_adv_data, data, data_len);
		}
		b->hw_adv_data_len = data_len;
		b->tx_2008++;
	} else {
		b->pending_2009++;
		memset(b->hw_scan_rsp, 0, sizeof(b->hw_scan_rsp));
		if (data_len != 0U && data != NULL) {
			memcpy(b->hw_scan_rsp, data, data_len);
		}
		b->hw_scan_rsp_len = data_len;
		b->tx_2009++;
	}
	b->rx_calls_left = VAYU_F47_RX_TIMEOUT_CALLS;
	return true;
}

/*
 * Emit 0x2005 (LE Set Random Address) respecting Core 5.x §7.8.4:
 * advertising AND scanning must both be disabled around 0x2005, then scanning is immediately
 * restored if it was active. Caller decides whether to re-enable advertising afterward.
 */
static inline void
vayu_f47_program_rand_addr(struct vayu_f47_bridge *b, const uint8_t addr[6],
    uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	bool scan_was_on = b->hw_scan_on;
	uint8_t dup = b->hw_scan_filter_dup;

	if (b->hw_rand_addr_valid && memcmp(b->hw_rand_addr, addr, 6) == 0) {
		return;
	}
	if (b->hw_adv_on) {
		(void)vayu_f47_emit_200a(b, 0U, out, out_len, cap);
	}
	if (scan_was_on) {
		(void)vayu_f47_emit_200c(b, 0U, dup, out, out_len, cap);
	}
	(void)vayu_f47_emit_2005(b, addr, out, out_len, cap);
	if (scan_was_on) {
		(void)vayu_f47_emit_200c(b, 1U, dup, out, out_len, cap);
	}
}

/* Priority tier for selecting which enabled Multi-Adv instance drives WCN3990's legacy advertiser */
static inline uint8_t
vayu_f47_inst_priority(const struct vayu_f47_inst *in)
{
	if (!in->allocated || !in->enabled || in->adv_data_len == 0U) {
		return 0U;
	}
	if (in->continuity_type == 0x05) {
		return 4U;                      /* AirDrop (including compound 0x10+0x05) */
	}
	if (in->continuity_type == 0x0f || in->continuity_type == 0x10 ||
	    in->continuity_type == 0x0c || in->continuity_type == 0x07) {
		return 3U;                      /* NearbyAction / NearbyInfo / Handoff / AirPods */
	}
	if (in->continuity_type >= 0) {
		return 2U;                      /* Other Apple 0x004C Continuity */
	}
	return 1U;                              /* Generic CoreBluetooth BLE advertisement */
}

static inline int
vayu_f47_select_best(const struct vayu_f47_bridge *b)
{
	int best = -1;
	uint8_t best_prio = 0U;
	uint32_t best_seq = 0U;

	for (int i = 0; i < (int)VAYU_F47_MAX_INST; i++) {
		uint8_t p = vayu_f47_inst_priority(&b->inst[i]);
		if (p == 0U) {
			continue;
		}
		if (best < 0 || p > best_prio || (p == best_prio && b->inst[i].seq >= best_seq)) {
			best = i;
			best_prio = p;
			best_seq = b->inst[i].seq;
		}
	}
	return best;
}

/* Sanitize advertising parameters for WCN3990 Core 5.x compliance */
static inline void
vayu_f47_sanitize_params(const struct vayu_f47_bridge *b, const struct vayu_f47_inst *in,
    uint16_t *imin_out, uint16_t *imax_out, uint8_t *atype_out, uint8_t *own_type_out,
    uint8_t *chmap_out, uint8_t *fpol_out)
{
	uint8_t atype = in->adv_type;
	uint16_t imin = in->interval_min;
	uint16_t imax = in->interval_max;
	uint8_t chmap = (uint8_t)(in->ch_map & 0x07U);
	uint8_t fpol = in->filter_policy <= 3U ? in->filter_policy : 0x00U;
	uint8_t own_type = (in->has_addr && in->addr_type == 0x01U) ? 0x01U : 0x00U;

	/* Multi-Adv 0xfd4a has no peer address; coerce directed adv (0x01) safely to ADV_IND (0x00) */
	if (atype == 0x01U) {
		atype = VAYU_F47_ADV_TYPE_IND;
	} else if (atype > VAYU_F47_ADV_TYPE_NONCONN_IND) {
		atype = VAYU_F47_ADV_TYPE_NONCONN_IND;
	}
	if (!in->has_params && in->flags_connectable) {
		atype = VAYU_F47_ADV_TYPE_IND;
	}
	uint16_t floor = (b->airpods_floor || atype == VAYU_F47_ADV_TYPE_NONCONN_IND ||
	    atype == VAYU_F47_ADV_TYPE_SCAN_IND) ? VAYU_F47_ADV_INT_NONCONN_MIN : VAYU_F47_ADV_INT_MIN_BOUND;
	if (imin < floor) imin = floor;
	if (imin > VAYU_F47_ADV_INT_MAX_BOUND) imin = VAYU_F47_ADV_INT_MAX_BOUND;
	if (imax < imin) imax = imin;
	if (imax > VAYU_F47_ADV_INT_MAX_BOUND) imax = VAYU_F47_ADV_INT_MAX_BOUND;
	if (chmap == 0U) chmap = VAYU_F47_ADV_CHMAP_ALL;

	*imin_out = imin;
	*imax_out = imax;
	*atype_out = atype;
	*own_type_out = own_type;
	*chmap_out = chmap;
	*fpol_out = fpol;
}

/* Synchronize WCN3990's legacy advertiser with the highest-priority enabled Multi-Adv instance */
static inline void
vayu_f47_sync_hw(struct vayu_f47_bridge *b, uint8_t *out, uint32_t *out_len, uint32_t cap)
{
	int best = vayu_f47_select_best(b);

	if (best < 0) {
		b->hw_active_inst = -1;
		if (b->hw_adv_on) {
			(void)vayu_f47_emit_200a(b, 0U, out, out_len, cap);
		}
		return;
	}

	const struct vayu_f47_inst *in = &b->inst[best];
	uint16_t imin, imax;
	uint8_t atype, own_type, chmap, fpol;
	vayu_f47_sanitize_params(b, in, &imin, &imax, &atype, &own_type, &chmap, &fpol);

	bool need_rand = (own_type == 0x01U) && in->has_addr &&
	    (!b->hw_rand_addr_valid || memcmp(b->hw_rand_addr, in->addr, 6) != 0);
	bool need_params = !b->hw_params_valid ||
	    b->hw_interval_min != imin || b->hw_interval_max != imax ||
	    b->hw_adv_type != atype || b->hw_own_addr_type != own_type ||
	    b->hw_ch_map != chmap || b->hw_filter_policy != fpol;
	bool need_adv = (b->hw_adv_data_len != in->adv_data_len) ||
	    (in->adv_data_len != 0U && memcmp(b->hw_adv_data, in->adv_data, in->adv_data_len) != 0);
	bool need_scan_rsp = (b->hw_scan_rsp_len != in->scan_rsp_len) ||
	    (in->scan_rsp_len != 0U && memcmp(b->hw_scan_rsp, in->scan_rsp, in->scan_rsp_len) != 0);

	if (need_rand) {
		vayu_f47_program_rand_addr(b, in->addr, out, out_len, cap);
	}
	if (b->hw_adv_on && need_params) {
		(void)vayu_f47_emit_200a(b, 0U, out, out_len, cap);
	}
	if (need_params) {
		(void)vayu_f47_emit_2006(b, imin, imax, atype, own_type, chmap, fpol, out, out_len, cap);
	}
	if (need_adv) {
		(void)vayu_f47_emit_data(b, VAYU_F47_OP_LE_SET_ADV_DATA,
		    in->adv_data, in->adv_data_len, out, out_len, cap);
	}
	if (need_scan_rsp) {
		(void)vayu_f47_emit_data(b, VAYU_F47_OP_LE_SET_SCAN_RSP,
		    in->scan_rsp, in->scan_rsp_len, out, out_len, cap);
	}
	if (!b->hw_adv_on) {
		(void)vayu_f47_emit_200a(b, 1U, out, out_len, cap);
	}
	b->hw_active_inst = best;
}

/* Notify bridge when external code (e.g., leinit) sent 0x2005 to WCN3990 */
static inline void
vayu_f47_note_external_randaddr(struct vayu_f47_bridge *b, const uint8_t addr[6])
{
	if (b == NULL || b->mode == VAYU_F47_MODE_OFF || addr == NULL) {
		return;
	}
	memcpy(b->hw_rand_addr, addr, 6);
	b->hw_rand_addr_valid = true;
}

/* Observe standard host HCI commands so controller state mirror stays synchronized */
static inline void
vayu_f47_note_host_cmd(struct vayu_f47_bridge *b, const uint8_t *pkt, uint32_t len)
{
	uint16_t opcode;

	if (b == NULL || b->mode == VAYU_F47_MODE_OFF || pkt == NULL || len < 4U ||
	    pkt[0] != VAYU_F47_H4_CMD) {
		return;
	}
	opcode = vayu_f47_le16(pkt + 1);
	if (opcode == VAYU_F47_OP_RESET) {
		uint8_t mode = b->mode;
		bool floor = b->airpods_floor;
		vayu_f47_bridge_reset(b, mode);
		b->airpods_floor = floor;
	} else if (opcode == VAYU_F47_OP_LE_SET_SCAN_ENABLE && len >= 5U) {
		b->hw_scan_on = (pkt[4] & 0x01U) != 0U;
		if (len >= 6U) {
			b->hw_scan_filter_dup = pkt[5] & 0x01U;
		}
	} else if (opcode == VAYU_F47_OP_LE_SET_ADV_ENABLE && len >= 5U) {
		b->hw_adv_on = (pkt[4] != 0U);
	} else if (opcode == VAYU_F47_OP_LE_SET_RAND_ADDR && len >= 10U) {
		memcpy(b->hw_rand_addr, pkt + 4, 6);
		b->hw_rand_addr_valid = true;
	} else if (opcode == VAYU_F47_OP_LE_SET_ADV_PARAMS && len >= 19U) {
		b->hw_params_valid = true;
		b->hw_interval_min = vayu_f47_le16(pkt + 4);
		b->hw_interval_max = vayu_f47_le16(pkt + 6);
		b->hw_adv_type = pkt[8];
		b->hw_own_addr_type = pkt[9];
		b->hw_ch_map = pkt[17];
		b->hw_filter_policy = pkt[18];
	}
}

/* Fallback Continuity AD extraction for synthetic/legacy 0xfce9 subop 0x32 (only if real 0x004C AD) */
static inline uint8_t
vayu_f47_extract_fce9_ad(const uint8_t *body, size_t body_len,
    uint8_t out_ad[VAYU_F47_ADV_DATA_MAX], int *ctype_out, bool *conn_out)
{
	if (body == NULL || body_len < 5U) {
		return 0U;
	}
	for (size_t i = 0; i + 5U <= body_len; i++) {
		uint8_t ad_len = body[i];
		if (ad_len >= 4U && ad_len <= VAYU_F47_ADV_DATA_MAX - 1U &&
		    i + 1U + (size_t)ad_len <= body_len &&
		    body[i + 1U] == 0xffU && body[i + 2U] == 0x4cU && body[i + 3U] == 0x00U) {
			size_t start = i;
			if (i >= 3U && body[i - 3U] == 0x02U && body[i - 2U] == 0x01U &&
			    (size_t)ad_len + 4U <= VAYU_F47_ADV_DATA_MAX) {
				start = i - 3U;
			}
			size_t total = (i + 1U + (size_t)ad_len) - start;
			uint8_t trimmed = 0U;
			int ctype = -1;
			bool conn = false;
			if (total <= VAYU_F47_ADV_DATA_MAX &&
			    vayu_f47_parse_ad(body + start, total, &trimmed, &ctype, &conn) && ctype >= 0) {
				memcpy(out_ad, body + start, trimmed);
				if (ctype_out != NULL) *ctype_out = ctype;
				if (conn_out != NULL) *conn_out = conn;
				return trimmed;
			}
		}
	}
	return 0U;
}

/*
 * Main TX handler for F47-02 (mode >= 2).
 * Handles:
 *   - 0xfd48..0xfd4e (Apple/Broadcom Multi-Adv instance lifecycle & Continuity TX)
 *   - 0xfd54         (Android/Broadcom Multi-Adv compatibility)
 *   - 0xfce9         (Apple LE_META RX scan filter offload -> empty CC status 0, zero noise)
 * Non-handled commands return result.consumed == false (and standard LE cmds are snooped).
 */
static inline struct vayu_f47_tx_result
vayu_f47_handle_tx_cmd(struct vayu_f47_bridge *b, const uint8_t *pkt, uint32_t len,
    uint8_t *out_hci, uint32_t cap)
{
	struct vayu_f47_tx_result r;
	uint32_t hci_len = 0U;

	memset(&r, 0, sizeof(r));
	r.continuity_type = -1;
	r.inst_id = 0xffU;

	if (b == NULL || b->mode < VAYU_F47_MODE_MADV || pkt == NULL || len < 4U ||
	    pkt[0] != VAYU_F47_H4_CMD) {
		return r;
	}

	uint16_t opcode = vayu_f47_le16(pkt + 1);
	uint32_t plen = pkt[3];
	if (4U + plen > len) {
		plen = len - 4U;
	}
	const uint8_t *pl = pkt + 4;

	if (!vayu_f47_bridge_is_madv_opcode(opcode)) {
		vayu_f47_note_host_cmd(b, pkt, len);
		return r;
	}

	r.consumed = true;
	r.reply_opcode = opcode;
	r.reply_status = VAYU_F47_HCI_OK;

	switch (opcode) {
	case VAYU_F47_OP_BCM_CREATE_MADV: {
		/* _BCM_CreateMultipleAdvInstance: len=7 -> addr_type(1) + addr(6) */
		if (plen < 7U) {
			r.reply_status = VAYU_F47_HCI_INVALID_PARAMS;
			break;
		}
		int slot = -1;
		for (int i = 0; i < (int)VAYU_F47_MAX_INST; i++) {
			if (!b->inst[i].allocated) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			r.reply_status = VAYU_F47_HCI_MEM_EXCEEDED;
			break;
		}
		struct vayu_f47_inst *in = &b->inst[slot];
		vayu_f47_inst_clear(in);
		in->allocated = true;
		in->has_addr = true;
		in->addr_type = pl[0] != 0U ? 0x01U : 0x00U;
		memcpy(in->addr, pl + 1, 6);
		in->seq = ++b->seq_counter;
		b->fd48_created++;

		/* Program random address immediately if no active instance is already transmitting,
		 * or if HW has no random address yet (ensures bluetoothd's initial RPA is live in HW). */
		if (in->addr_type == 0x01U && (!b->hw_rand_addr_valid || !b->hw_adv_on)) {
			vayu_f47_program_rand_addr(b, in->addr, out_hci, &hci_len, cap);
		}
		r.reply_status = VAYU_F47_HCI_OK;
		r.reply_nparams = 1U;
		r.reply_param0 = (uint8_t)slot;
		r.inst_id = (uint8_t)slot;
		break;
	}

	case VAYU_F47_OP_BCM_REMOVE_MADV: {
		/* _BCM_RemoveMultipleAdvInstance: len=1 -> inst(1) */
		if (plen < 1U || pl[0] >= VAYU_F47_MAX_INST) {
			r.reply_status = VAYU_F47_HCI_INVALID_PARAMS;
			break;
		}
		uint8_t id = pl[0];
		r.inst_id = id;
		vayu_f47_inst_clear(&b->inst[id]);
		b->fd49_removed++;
		vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		break;
	}

	case VAYU_F47_OP_BCM_SET_MADV_PARAMS: {
		/* _BCM_SetMultipleAdvInstanceParams: len=8 -> inst(1) min(2) max(2) type(1) chmap(1) fp(1) */
		if (plen < 8U || pl[0] >= VAYU_F47_MAX_INST) {
			r.reply_status = VAYU_F47_HCI_INVALID_PARAMS;
			break;
		}
		uint8_t id = pl[0];
		struct vayu_f47_inst *in = &b->inst[id];
		if (!in->allocated) {
			vayu_f47_inst_clear(in);
			in->allocated = true;
		}
		in->interval_min = vayu_f47_le16(pl + 1);
		in->interval_max = vayu_f47_le16(pl + 3);
		in->adv_type = pl[5];
		in->ch_map = pl[6];
		in->filter_policy = pl[7];
		in->has_params = true;
		in->seq = ++b->seq_counter;
		b->fd4a_params++;
		r.inst_id = id;
		if (in->enabled) {
			vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		}
		break;
	}

	case VAYU_F47_OP_BCM_SET_MADV_DATA: {
		/* _BCM_SetMultipleAdvInstanceData: len=33 -> inst(1) dlen(1) data(31) */
		if (plen < 2U || pl[0] >= VAYU_F47_MAX_INST) {
			r.reply_status = VAYU_F47_HCI_INVALID_PARAMS;
			break;
		}
		uint8_t id = pl[0];
		uint8_t dlen = pl[1];
		struct vayu_f47_inst *in = &b->inst[id];
		if (!in->allocated) {
			vayu_f47_inst_clear(in);
			in->allocated = true;
		}
		if (dlen > VAYU_F47_ADV_DATA_MAX) {
			dlen = VAYU_F47_ADV_DATA_MAX;
		}
		if (2U + (uint32_t)dlen > plen) {
			dlen = (uint8_t)(plen - 2U);
		}
		memset(in->adv_data, 0, sizeof(in->adv_data));
		in->adv_data_len = 0U;
		in->continuity_type = -1;
		in->flags_connectable = false;

		if (dlen != 0U) {
			uint8_t trimmed = 0U;
			int ctype = -1;
			bool conn = false;
			if (vayu_f47_parse_ad(pl + 2, dlen, &trimmed, &ctype, &conn)) {
				memcpy(in->adv_data, pl + 2, trimmed);
				in->adv_data_len = trimmed;
				in->continuity_type = ctype;
				in->flags_connectable = conn;
			} else {
				/* Still carry raw non-empty BLE AD payload verbatim if host framed it cleanly */
				memcpy(in->adv_data, pl + 2, dlen);
				in->adv_data_len = dlen;
			}
		}
		in->seq = ++b->seq_counter;
		b->fd4b_data++;
		r.inst_id = id;
		r.ad_len = in->adv_data_len;
		r.continuity_type = in->continuity_type;
		if (in->continuity_type >= 0) {
			r.continuity_seen = true;
			b->continuity_tx++;
			if (in->continuity_type == 0x05) {
				b->airdrop_tx++;
			}
		}
		if (in->enabled || b->hw_active_inst == (int)id) {
			vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		}
		break;
	}

	case VAYU_F47_OP_BCM_SET_MADV_SCAN: {
		/* _BCM_SetMultipleScanRspInstanceData: len=33 -> inst(1) dlen(1) data(31) */
		if (plen < 2U || pl[0] >= VAYU_F47_MAX_INST) {
			r.reply_status = VAYU_F47_HCI_INVALID_PARAMS;
			break;
		}
		uint8_t id = pl[0];
		uint8_t dlen = pl[1];
		struct vayu_f47_inst *in = &b->inst[id];
		if (!in->allocated) {
			vayu_f47_inst_clear(in);
			in->allocated = true;
		}
		if (dlen > VAYU_F47_ADV_DATA_MAX) {
			dlen = VAYU_F47_ADV_DATA_MAX;
		}
		if (2U + (uint32_t)dlen > plen) {
			dlen = (uint8_t)(plen - 2U);
		}
		memset(in->scan_rsp, 0, sizeof(in->scan_rsp));
		if (dlen != 0U) {
			memcpy(in->scan_rsp, pl + 2, dlen);
		}
		in->scan_rsp_len = dlen;
		in->seq = ++b->seq_counter;
		b->fd4c_scanrsp++;
		r.inst_id = id;
		r.ad_len = dlen;
		if (in->enabled && b->hw_active_inst == (int)id) {
			vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		}
		break;
	}

	case VAYU_F47_OP_BCM_SET_MADV_ENABLE: {
		/* _BCM_SetMultipleAdvInstanceEnable: len=7 -> inst(1) enable(1) dur(4) flag(1) */
		if (plen < 2U || pl[0] >= VAYU_F47_MAX_INST) {
			r.reply_status = VAYU_F47_HCI_INVALID_PARAMS;
			break;
		}
		uint8_t id = pl[0];
		struct vayu_f47_inst *in = &b->inst[id];
		if (!in->allocated) {
			vayu_f47_inst_clear(in);
			in->allocated = true;
		}
		in->enabled = (pl[1] != 0U);
		in->seq = ++b->seq_counter;
		b->fd4d_enable++;
		r.inst_id = id;
		r.ad_len = in->adv_data_len;
		r.continuity_type = in->continuity_type;
		if (in->continuity_type >= 0) {
			r.continuity_seen = true;
		}
		vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		break;
	}

	case VAYU_F47_OP_BCM_UPD_MADV_ADDR: {
		/* _BCM_UpdateMultipleAdvInstanceAddress: len=8 -> inst(1) addr_type(1) addr(6) */
		if (plen < 8U || pl[0] >= VAYU_F47_MAX_INST) {
			r.reply_status = VAYU_F47_HCI_INVALID_PARAMS;
			break;
		}
		uint8_t id = pl[0];
		struct vayu_f47_inst *in = &b->inst[id];
		if (!in->allocated) {
			vayu_f47_inst_clear(in);
			in->allocated = true;
		}
		in->has_addr = true;
		in->addr_type = pl[1] != 0U ? 0x01U : 0x00U;
		memcpy(in->addr, pl + 2, 6);
		in->seq = ++b->seq_counter;
		b->fd4e_updaddr++;
		r.inst_id = id;
		if (in->enabled && b->hw_active_inst == (int)id) {
			vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		}
		break;
	}

	case VAYU_F47_OP_BCM_ANDROID_MADV: {
		/* Android/Broadcom Multi-Adv (0xfd54) compatibility routed to inst[0] */
		b->fd54_handled++;
		if (plen < 1U) {
			break;
		}
		uint8_t sub = pl[0];
		struct vayu_f47_inst *in = &b->inst[0];
		if (!in->allocated) {
			vayu_f47_inst_clear(in);
			in->allocated = true;
		}
		r.inst_id = 0U;
		if (sub == 0x01U && plen >= 24U) {
			in->interval_min = vayu_f47_le16(pl + 1);
			in->interval_max = vayu_f47_le16(pl + 3);
			in->adv_type = pl[5];
			in->ch_map = pl[20];
			in->filter_policy = pl[21];
			in->has_params = true;
			in->seq = ++b->seq_counter;
			if (in->enabled) {
				vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
			}
		} else if (sub == 0x02U && plen >= 2U) {
			uint8_t dlen = pl[1] <= VAYU_F47_ADV_DATA_MAX ? pl[1] : VAYU_F47_ADV_DATA_MAX;
			if (2U + (uint32_t)dlen > plen) dlen = (uint8_t)(plen - 2U);
			memset(in->adv_data, 0, sizeof(in->adv_data));
			in->adv_data_len = 0U;
			in->continuity_type = -1;
			if (dlen != 0U) {
				uint8_t trimmed = 0U;
				int ctype = -1;
				bool conn = false;
				if (vayu_f47_parse_ad(pl + 2, dlen, &trimmed, &ctype, &conn)) {
					memcpy(in->adv_data, pl + 2, trimmed);
					in->adv_data_len = trimmed;
					in->continuity_type = ctype;
					in->flags_connectable = conn;
				}
			}
			in->seq = ++b->seq_counter;
			r.ad_len = in->adv_data_len;
			r.continuity_type = in->continuity_type;
			if (in->continuity_type >= 0) {
				r.continuity_seen = true;
				b->continuity_tx++;
				if (in->continuity_type == 0x05) b->airdrop_tx++;
			}
			if (in->enabled) {
				vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
			}
		} else if (sub == 0x03U && plen >= 2U) {
			uint8_t dlen = pl[1] <= VAYU_F47_ADV_DATA_MAX ? pl[1] : VAYU_F47_ADV_DATA_MAX;
			if (2U + (uint32_t)dlen > plen) dlen = (uint8_t)(plen - 2U);
			memset(in->scan_rsp, 0, sizeof(in->scan_rsp));
			if (dlen != 0U) memcpy(in->scan_rsp, pl + 2, dlen);
			in->scan_rsp_len = dlen;
			in->seq = ++b->seq_counter;
			if (in->enabled) vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		} else if (sub == 0x04U && plen >= 7U) {
			in->has_addr = true;
			in->addr_type = 0x01U;
			memcpy(in->addr, pl + 1, 6);
			in->seq = ++b->seq_counter;
			if (in->enabled) vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		} else if (sub == 0x05U && plen >= 2U) {
			in->enabled = (pl[1] != 0U);
			in->seq = ++b->seq_counter;
			vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
		}
		break;
	}

	case VAYU_F47_OP_APPLE_LE_META: {
		/*
		 * Apple 0xfce9 (BD_VSC_LE_META_*): RX scan matching offload (0x01/0x05/0x07/0x1e/0x32/0x35).
		 * Always answered with empty CC status 0 (satisfies _BCM_SubOpcodeChecker).
		 * Only acts on TX if a synthetic/legacy 0x32 payload genuinely embeds a valid 0x004C AD.
		 */
		b->fce9_acked++;
		r.is_rx_filter_noop = true;
		if (plen >= 7U && pl[0] == 0x32U) {
			uint8_t ad[VAYU_F47_ADV_DATA_MAX];
			int ctype = -1;
			bool conn = false;
			uint8_t ad_len = vayu_f47_extract_fce9_ad(pl + 2, plen - 2U, ad, &ctype, &conn);
			if (ad_len > 0U && ctype >= 0) {
				struct vayu_f47_inst *in = &b->inst[0];
				if (!in->allocated) {
					vayu_f47_inst_clear(in);
					in->allocated = true;
				}
				memcpy(in->adv_data, ad, ad_len);
				in->adv_data_len = ad_len;
				in->continuity_type = ctype;
				in->flags_connectable = conn;
				in->enabled = true;
				in->seq = ++b->seq_counter;
				r.is_rx_filter_noop = false;
				r.inst_id = 0U;
				r.ad_len = ad_len;
				r.continuity_seen = true;
				r.continuity_type = ctype;
				b->continuity_tx++;
				if (ctype == 0x05) b->airdrop_tx++;
				vayu_f47_sync_hw(b, out_hci, &hci_len, cap);
			}
		}
		break;
	}

	default:
		break;
	}

	r.hci_len = hci_len;
	return r;
}

static inline bool
vayu_f47_has_pending(const struct vayu_f47_bridge *b)
{
	return b->pending_2005 != 0U || b->pending_2006 != 0U ||
	       b->pending_2008 != 0U || b->pending_2009 != 0U ||
	       b->pending_200a != 0U || b->pending_200c != 0U;
}

static inline void
vayu_f47_rx_flush(struct vayu_f47_bridge *b, uint8_t *out, size_t out_size, size_t *kept)
{
	for (uint8_t i = 0; i < b->rx_held && *kept < out_size; i++) {
		out[(*kept)++] = b->rx_hold[i];
	}
	b->rx_held = 0U;
}

/*
 * Full H4 packet-boundary RX filter (zero 0x3e scan-report or ACL/SCO corruption).
 * Always tracks H4 packet boundaries even when no CCs are pending.
 * Consumes ONLY 7-byte Command Complete events (04 0e 04 <ncmd> <lo> 20 <status>) belonging
 * to bridge-originated 0x2005/0x2006/0x2008/0x2009/0x200a/0x200c commands.
 */
static inline size_t
vayu_f47_rx_filter(struct vayu_f47_bridge *b, const uint8_t *bytes, size_t count,
    uint8_t *out, size_t out_size, uint8_t *events_out)
{
	size_t kept = 0U;
	uint8_t evts = 0U;

	if (events_out != NULL) {
		*events_out = 0U;
	}
	if (b == NULL || b->mode < VAYU_F47_MODE_MADV) {
		size_t n = count < out_size ? count : out_size;
		if (n != 0U && bytes != NULL && out != NULL) {
			memcpy(out, bytes, n);
		}
		return n;
	}
	if (count == 0U || bytes == NULL || out == NULL) {
		return 0U;
	}

	if (vayu_f47_has_pending(b)) {
		if (b->rx_calls_left == 0U && b->rx_held == 0U) {
			b->pending_2005 = 0U;
			b->pending_2006 = 0U;
			b->pending_2008 = 0U;
			b->pending_2009 = 0U;
			b->pending_200a = 0U;
			b->pending_200a_head = b->pending_200a_tail = 0U;
			b->pending_200c = 0U;
			b->pending_200c_head = b->pending_200c_tail = 0U;
			evts |= VAYU_F47_RX_EVT_EXPIRED;
		} else if (b->rx_calls_left != 0U) {
			b->rx_calls_left--;
		}
	}

	for (size_t i = 0; i < count && kept < out_size; i++) {
		uint8_t byte = bytes[i];
		bool at_boundary = (b->rx_pkt_type == 0U);

		/* Step H4 packet-boundary framer for all H4 packet types */
		if (at_boundary) {
			b->rx_hdr_got = 0U;
			b->rx_pay_rem = 0U;
			if (byte == VAYU_F47_H4_EVT) {
				b->rx_pkt_type = VAYU_F47_H4_EVT;
				b->rx_hdr_need = 2U;
			} else if (byte == VAYU_F47_H4_ACL) {
				b->rx_pkt_type = VAYU_F47_H4_ACL;
				b->rx_hdr_need = 4U;
			} else if (byte == VAYU_F47_H4_SCO) {
				b->rx_pkt_type = VAYU_F47_H4_SCO;
				b->rx_hdr_need = 3U;
			} else if (byte == VAYU_F47_H4_ISO) {
				b->rx_pkt_type = VAYU_F47_H4_ISO;
				b->rx_hdr_need = 4U;
			} else if (byte == VAYU_F47_H4_CMD) {
				b->rx_pkt_type = VAYU_F47_H4_CMD;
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
				if (b->rx_pkt_type == VAYU_F47_H4_EVT) {
					b->rx_pay_rem = (uint16_t)b->rx_hdr_buf[1];
				} else if (b->rx_pkt_type == VAYU_F47_H4_ACL) {
					b->rx_pay_rem = (uint16_t)((uint16_t)b->rx_hdr_buf[2] |
					    ((uint16_t)b->rx_hdr_buf[3] << 8));
				} else if (b->rx_pkt_type == VAYU_F47_H4_SCO ||
				    b->rx_pkt_type == VAYU_F47_H4_CMD) {
					b->rx_pay_rem = (uint16_t)b->rx_hdr_buf[2];
				} else if (b->rx_pkt_type == VAYU_F47_H4_ISO) {
					uint32_t iso_len = ((uint32_t)b->rx_hdr_buf[2] |
					    ((uint32_t)b->rx_hdr_buf[3] << 8)) & 0x3fffU;
					b->rx_pay_rem = (uint16_t)iso_len;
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

		/* Only attempt 7-byte CC match starting strictly at an H4 EVT boundary */
		if (b->rx_held == 0U) {
			if (!at_boundary || byte != VAYU_F47_H4_EVT || !vayu_f47_has_pending(b)) {
				out[kept++] = byte;
				continue;
			}
			b->rx_hold[b->rx_held++] = byte;
			continue;
		}

		b->rx_hold[b->rx_held++] = byte;
		if (b->rx_held == 2U && b->rx_hold[1] != VAYU_F47_EVT_CC) {
			vayu_f47_rx_flush(b, out, out_size, &kept);
			continue;
		}
		if (b->rx_held == 3U && b->rx_hold[2] != 0x04U) {
			vayu_f47_rx_flush(b, out, out_size, &kept);
			continue;
		}
		if (b->rx_held == 5U) {
			uint8_t lo = b->rx_hold[4];
			bool want = (lo == 0x05U && b->pending_2005 != 0U) ||
			            (lo == 0x06U && b->pending_2006 != 0U) ||
			            (lo == 0x08U && b->pending_2008 != 0U) ||
			            (lo == 0x09U && b->pending_2009 != 0U) ||
			            (lo == 0x0aU && b->pending_200a != 0U) ||
			            (lo == 0x0cU && b->pending_200c != 0U);
			if (!want) {
				vayu_f47_rx_flush(b, out, out_size, &kept);
				continue;
			}
		}
		if (b->rx_held == 6U && b->rx_hold[5] != 0x20U) {
			vayu_f47_rx_flush(b, out, out_size, &kept);
			continue;
		}
		if (b->rx_held < 7U) {
			continue;
		}

		/* Full 7-byte bridge Command Complete matched: consume and reconcile HW state */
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

		if (lo == 0x05U && b->pending_2005 != 0U) {
			b->pending_2005--;
			if (st != 0U) {
				b->hw_rand_addr_valid = false;
			}
			evts |= VAYU_F47_RX_EVT_2005;
		} else if (lo == 0x06U && b->pending_2006 != 0U) {
			b->pending_2006--;
			if (st != 0U) {
				b->hw_params_valid = false;
			}
			evts |= VAYU_F47_RX_EVT_2006;
		} else if (lo == 0x08U && b->pending_2008 != 0U) {
			b->pending_2008--;
			if (st != 0U) {
				b->hw_adv_data_len = 0U;
			}
			evts |= VAYU_F47_RX_EVT_2008;
		} else if (lo == 0x09U && b->pending_2009 != 0U) {
			b->pending_2009--;
			if (st != 0U) {
				b->hw_scan_rsp_len = 0U;
			}
			evts |= VAYU_F47_RX_EVT_2009;
		} else if (lo == 0x0aU && b->pending_200a != 0U) {
			uint8_t target = b->pending_200a_val[b->pending_200a_head & (VAYU_F47_RING_SIZE - 1U)];
			b->pending_200a_head = (uint8_t)((b->pending_200a_head + 1U) & (VAYU_F47_RING_SIZE - 1U));
			b->pending_200a--;
			if (st == 0U) {
				b->hw_adv_on = (target != 0U);
			} else if (target != 0U) {
				b->hw_adv_on = false;
			}
			evts |= VAYU_F47_RX_EVT_200A;
		} else if (lo == 0x0cU && b->pending_200c != 0U) {
			uint8_t target = b->pending_200c_val[b->pending_200c_head & (VAYU_F47_RING_SIZE - 1U)];
			b->pending_200c_head = (uint8_t)((b->pending_200c_head + 1U) & (VAYU_F47_RING_SIZE - 1U));
			b->pending_200c--;
			if (st == 0U) {
				b->hw_scan_on = (target != 0U);
			} else if (target != 0U) {
				b->hw_scan_on = false;
			}
			evts |= VAYU_F47_RX_EVT_200C;
		}
	}

	if (events_out != NULL) {
		*events_out = evts;
	}
	return kept;
}

#endif /* _SYS_VAYU_BT_AIRDROP_F47_LOGIC_H_ */
