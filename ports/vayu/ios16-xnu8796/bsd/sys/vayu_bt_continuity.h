/*
 * vayu_bt_continuity.h -- Pure C11 H4 Packet-Boundary RX Framing + Extended Advertising
 * (0x3e subevent 0x0d) + Apple Continuity 0x07 (AirPods/Beats Proximity Pairing) Validator.
 *
 * Designed for both XNU kernel inclusion (bsd/dev/vayu_bt.c) and standalone C11 host unit tests.
 * Zero kernel-only dependencies. Zero secret logging (NEVER stores or logs raw BLE MACs,
 * Continuity payload hashes, auth tags, or secrets).
 *
 * Strictly opt-in behind boot-arg `vayu_bt_airpods=1` (default 0).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_BT_CONTINUITY_H_
#define _SYS_VAYU_BT_CONTINUITY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* HCI H4 packet indicators (Bluetooth Core 5.x Vol 4 Part A §2) */
#define VAYU_BT_CONT_H4_BOUNDARY        0x00U
#define VAYU_BT_CONT_H4_CMD             0x01U
#define VAYU_BT_CONT_H4_ACL             0x02U
#define VAYU_BT_CONT_H4_SCO             0x03U
#define VAYU_BT_CONT_H4_EVT             0x04U
#define VAYU_BT_CONT_H4_ISO             0x05U

/* HCI event codes & LE Meta subevents */
#define VAYU_BT_CONT_EVT_CC             0x0eU
#define VAYU_BT_CONT_EVT_LE_META        0x3eU
#define VAYU_BT_CONT_SUBEVT_ADV_RPT     0x02U   /* Core 5.x §7.7.65.2  Legacy Adv Report */
#define VAYU_BT_CONT_SUBEVT_EXT_ADV_RPT 0x0dU   /* Core 5.x §7.7.65.13 Extended Adv Report */
#define VAYU_BT_CONT_EXT_RPT_HDR_LEN    24U     /* Fixed per-report header incl. Data_Length */
#define VAYU_BT_CONT_LEG_RPT_HDR_LEN    9U      /* Event_Type(1)+AddrType(1)+Addr(6)+DataLen(1) */

/* Apple Manufacturer Specific Company ID & Continuity types */
#define VAYU_BT_APPLE_COMPANY_LO        0x4cU
#define VAYU_BT_APPLE_COMPANY_HI        0x00U
#define VAYU_BT_CONT_TYPE_AIRDROP       0x05U
#define VAYU_BT_CONT_TYPE_AIRPODS       0x07U
#define VAYU_BT_CONT_TYPE_AIRPLAY_TGT   0x09U
#define VAYU_BT_CONT_TYPE_AIRPLAY_SRC   0x0aU
#define VAYU_BT_CONT_TYPE_MAGICSWITCH   0x0bU
#define VAYU_BT_CONT_TYPE_HANDOFF       0x0cU
#define VAYU_BT_CONT_TYPE_TETHER_TGT    0x0dU
#define VAYU_BT_CONT_TYPE_TETHER_SRC    0x0eU
#define VAYU_BT_CONT_TYPE_NEARBY_ACT    0x0fU
#define VAYU_BT_CONT_TYPE_NEARBY_INFO   0x10U
#define VAYU_BT_CONT_TYPE_FINDMY        0x12U

/* Continuity 0x10 Nearby Info non-secret data flag bit */
#define VAYU_BT_NEARBY_INFO_FLAG_04     0x04U

/* Verified Apple AirPods / Beats Proximity Pairing (0x07) Model IDs (big-endian on wire) */
#define VAYU_BT_AIRPODS_MODEL_NONE      0x0000U
#define VAYU_BT_AIRPODS_MODEL_1         0x0220U /* AirPods (1st gen) */
#define VAYU_BT_AIRPODS_MODEL_MAX       0x0a20U /* AirPods Max */
#define VAYU_BT_AIRPODS_MODEL_PRO_1     0x0e20U /* AirPods Pro (1st gen) */
#define VAYU_BT_AIRPODS_MODEL_2         0x0f20U /* AirPods (2nd gen) */
#define VAYU_BT_AIRPODS_MODEL_3         0x1320U /* AirPods (3rd gen) */
#define VAYU_BT_AIRPODS_MODEL_PRO_2     0x1420U /* AirPods Pro (2nd gen, Lightning) */
#define VAYU_BT_AIRPODS_MODEL_PRO_2_C   0x2420U /* AirPods Pro (2nd gen, USB-C) */

/* Safe TX advertising interval floor when vayu_bt_airpods=1 (100 ms = 160 * 0.625 ms) */
#define VAYU_BT_AIRPODS_TX_INT_FLOOR    0x00a0U
#define VAYU_BT_AIRPODS_TX_INT_MIN_SPEC 0x0020U
#define VAYU_BT_AIRPODS_TX_INT_MAX_SPEC 0x4000U

/*
 * H4 packet-boundary RX framer state.
 * Tracks exact H4 packet boundaries so Command Complete matching can NEVER trigger on
 * coincident byte patterns inside 0x3e LE Advertising Reports, ACL, or SCO payloads.
 */
struct vayu_bt_h4_rx_framer {
	uint8_t  rx_pkt_type;   /* 0=boundary, 0x02=ACL, 0x03=SCO, 0x04=EVT, 0x05=ISO, 0x01=CMD */
	uint8_t  rx_hdr_need;   /* remaining header bytes to read (0..4) */
	uint8_t  rx_hdr_got;    /* header bytes buffered in rx_hdr_buf (0..4) */
	uint16_t rx_pay_rem;    /* remaining payload bytes in current packet */
	uint8_t  rx_hdr_buf[4]; /* current H4 packet header (after 1-byte type indicator) */

	/* Non-secret packet counters */
	uint32_t rx_pkts_evt;
	uint32_t rx_pkts_acl;
	uint32_t rx_pkts_sco;
	uint32_t rx_pkts_other;
	uint32_t rx_stray_bytes;
};

/* Non-secret AirPods 0x07 diagnostic summary (zero payload/MAC/hash fields) */
struct vayu_bt_airpods_info {
	bool     valid;
	uint8_t  flen;          /* AD structure length byte (>= 6) */
	uint8_t  sub_len;       /* Continuity 0x07 sub-TLV length (>= 1, <= flen - 5) */
	uint8_t  pairing_mode;  /* sub-TLV byte 0 (e.g. 0x01 nearby, 0x07 pairing) */
	uint16_t model_id;      /* e.g. 0x0e20 Pro 1, 0x1420 Pro 2, or 0 if sub_len < 3 */
};

/* Non-secret Apple Continuity AD summary (zero payload/MAC/hash fields) */
struct vayu_bt_continuity_info {
	bool                        found;
	uint8_t                     type;          /* 0x05, 0x07, 0x0c, 0x10, ... */
	uint8_t                     sub_len;       /* Continuity sub-TLV length (0 if unavailable) */
	bool                        nearby_has_04; /* For 0x10 Nearby Info: data_flags bit 0x04 set */
	struct vayu_bt_airpods_info airpods;       /* Populated when type == 0x07 */
};

/* Non-secret summary of an HCI LE Advertising / Extended Advertising Report event */
struct vayu_bt_ext_adv_summary {
	bool     valid_event;
	uint8_t  subevent;         /* 0x02 or 0x0d */
	uint8_t  num_reports;      /* declared Num_Reports (ev[4]) */
	uint8_t  reports_parsed;   /* bounded reports actually inspected */
	bool     truncated;        /* true if ev_len ended before declared event end */
	int      first_ctype;      /* first Apple Continuity type seen, or -1 */
	uint16_t first_airpods_id; /* first AirPods 0x07 model ID seen, or 0 */
	uint32_t cnt_airdrop;      /* 0x05 */
	uint32_t cnt_airpods;      /* 0x07 */
	uint32_t cnt_handoff;      /* 0x0c */
	uint32_t cnt_nearby_info;  /* 0x10 */
	uint32_t cnt_other_apple;  /* other 0x004c types */
};

static inline void
vayu_bt_h4_rx_framer_reset(struct vayu_bt_h4_rx_framer *fr)
{
	if (fr != NULL) {
		memset(fr, 0, sizeof(*fr));
	}
}

/*
 * Advance H4 RX packet framer by one byte.
 * Sets *at_boundary_out = true iff this byte began at an H4 packet boundary (rx_pkt_type == 0
 * prior to consuming the byte).
 */
static inline void
vayu_bt_h4_rx_framer_step(struct vayu_bt_h4_rx_framer *fr, uint8_t byte, bool *at_boundary_out)
{
	bool at_boundary = (fr->rx_pkt_type == VAYU_BT_CONT_H4_BOUNDARY);

	if (at_boundary_out != NULL) {
		*at_boundary_out = at_boundary;
	}
	if (at_boundary) {
		fr->rx_hdr_got = 0U;
		fr->rx_pay_rem = 0U;
		switch (byte) {
		case VAYU_BT_CONT_H4_EVT:
			fr->rx_pkt_type = VAYU_BT_CONT_H4_EVT;
			fr->rx_hdr_need = 2U; /* event_code(1) + param_total_len(1) */
			break;
		case VAYU_BT_CONT_H4_ACL:
			fr->rx_pkt_type = VAYU_BT_CONT_H4_ACL;
			fr->rx_hdr_need = 4U; /* handle_flags(2) + data_total_len(2) */
			break;
		case VAYU_BT_CONT_H4_SCO:
			fr->rx_pkt_type = VAYU_BT_CONT_H4_SCO;
			fr->rx_hdr_need = 3U; /* handle(2) + data_total_len(1) */
			break;
		case VAYU_BT_CONT_H4_ISO:
			fr->rx_pkt_type = VAYU_BT_CONT_H4_ISO;
			fr->rx_hdr_need = 4U; /* handle_flags(2) + iso_data_load_len(2, 14-bit) */
			break;
		case VAYU_BT_CONT_H4_CMD:
			fr->rx_pkt_type = VAYU_BT_CONT_H4_CMD;
			fr->rx_hdr_need = 3U; /* opcode(2) + param_total_len(1) */
			break;
		default:
			/* Stray or QCA IBS sleep byte (0xfc/0xfd/0xfe): stays at boundary */
			fr->rx_pkt_type = VAYU_BT_CONT_H4_BOUNDARY;
			fr->rx_hdr_need = 0U;
			fr->rx_stray_bytes++;
			break;
		}
		return;
	}

	if (fr->rx_hdr_need > 0U) {
		if (fr->rx_hdr_got < 4U) {
			fr->rx_hdr_buf[fr->rx_hdr_got++] = byte;
		}
		fr->rx_hdr_need--;
		if (fr->rx_hdr_need == 0U) {
			switch (fr->rx_pkt_type) {
			case VAYU_BT_CONT_H4_EVT:
				fr->rx_pay_rem = (uint16_t)fr->rx_hdr_buf[1];
				break;
			case VAYU_BT_CONT_H4_ACL:
				fr->rx_pay_rem = (uint16_t)((uint16_t)fr->rx_hdr_buf[2] |
				    ((uint16_t)fr->rx_hdr_buf[3] << 8));
				break;
			case VAYU_BT_CONT_H4_SCO:
			case VAYU_BT_CONT_H4_CMD:
				fr->rx_pay_rem = (uint16_t)fr->rx_hdr_buf[2];
				break;
			case VAYU_BT_CONT_H4_ISO:
				fr->rx_pay_rem = (uint16_t)(((uint16_t)fr->rx_hdr_buf[2] |
				    ((uint16_t)fr->rx_hdr_buf[3] << 8)) & 0x3fffU);
				break;
			default:
				fr->rx_pay_rem = 0U;
				break;
			}
			if (fr->rx_pay_rem == 0U) {
				if (fr->rx_pkt_type == VAYU_BT_CONT_H4_EVT) fr->rx_pkts_evt++;
				else if (fr->rx_pkt_type == VAYU_BT_CONT_H4_ACL) fr->rx_pkts_acl++;
				else if (fr->rx_pkt_type == VAYU_BT_CONT_H4_SCO) fr->rx_pkts_sco++;
				else fr->rx_pkts_other++;
				fr->rx_pkt_type = VAYU_BT_CONT_H4_BOUNDARY;
			}
		}
		return;
	}

	if (fr->rx_pay_rem > 0U) {
		fr->rx_pay_rem--;
		if (fr->rx_pay_rem == 0U) {
			if (fr->rx_pkt_type == VAYU_BT_CONT_H4_EVT) fr->rx_pkts_evt++;
			else if (fr->rx_pkt_type == VAYU_BT_CONT_H4_ACL) fr->rx_pkts_acl++;
			else if (fr->rx_pkt_type == VAYU_BT_CONT_H4_SCO) fr->rx_pkts_sco++;
			else fr->rx_pkts_other++;
			fr->rx_pkt_type = VAYU_BT_CONT_H4_BOUNDARY;
		}
	} else {
		fr->rx_pkt_type = VAYU_BT_CONT_H4_BOUNDARY;
	}
}

/* Public diagnostic names (zero secrets) */
static inline const char *
vayu_bt_continuity_type_name(int type)
{
	switch (type) {
	case VAYU_BT_CONT_TYPE_AIRDROP:     return "AirDrop";
	case VAYU_BT_CONT_TYPE_AIRPODS:     return "AirPods";
	case VAYU_BT_CONT_TYPE_AIRPLAY_TGT: return "AirPlay target";
	case VAYU_BT_CONT_TYPE_AIRPLAY_SRC: return "AirPlay source";
	case VAYU_BT_CONT_TYPE_MAGICSWITCH: return "MagicSwitch";
	case VAYU_BT_CONT_TYPE_HANDOFF:     return "Handoff";
	case VAYU_BT_CONT_TYPE_TETHER_TGT:  return "Tethering target";
	case VAYU_BT_CONT_TYPE_TETHER_SRC:  return "Tethering source";
	case VAYU_BT_CONT_TYPE_NEARBY_ACT:  return "Nearby";
	case VAYU_BT_CONT_TYPE_NEARBY_INFO: return "Nearby info";
	case VAYU_BT_CONT_TYPE_FINDMY:      return "Find My";
	default:                            return "other";
	}
}

static inline const char *
vayu_bt_airpods_model_name(uint16_t model_id)
{
	switch (model_id) {
	case VAYU_BT_AIRPODS_MODEL_1:       return "AirPods 1";
	case VAYU_BT_AIRPODS_MODEL_2:       return "AirPods 2";
	case VAYU_BT_AIRPODS_MODEL_3:       return "AirPods 3";
	case VAYU_BT_AIRPODS_MODEL_PRO_1:   return "AirPods Pro 1";
	case VAYU_BT_AIRPODS_MODEL_PRO_2:   return "AirPods Pro 2";
	case VAYU_BT_AIRPODS_MODEL_PRO_2_C: return "AirPods Pro 2 (USB-C)";
	case VAYU_BT_AIRPODS_MODEL_MAX:     return "AirPods Max";
	default:                            return "unknown";
	}
}

/*
 * Safe TX advertising interval floor helper.
 * When airpods_mode is true (vayu_bt_airpods=1), enforces interval_min >= 100 ms (0x00a0)
 * and interval_max >= interval_min within Core 5.x bounds [0x0020, 0x4000].
 */
static inline void
vayu_bt_continuity_clamp_tx_interval(bool airpods_mode, uint16_t *imin, uint16_t *imax)
{
	uint16_t floor_min = airpods_mode ? VAYU_BT_AIRPODS_TX_INT_FLOOR : VAYU_BT_AIRPODS_TX_INT_MIN_SPEC;
	uint16_t lo;
	uint16_t hi;

	if (imin == NULL || imax == NULL) {
		return;
	}
	lo = *imin;
	hi = *imax;
	if (lo < floor_min) {
		lo = floor_min;
	}
	if (lo > VAYU_BT_AIRPODS_TX_INT_MAX_SPEC) {
		lo = VAYU_BT_AIRPODS_TX_INT_MAX_SPEC;
	}
	if (hi < lo) {
		hi = lo;
	}
	if (hi > VAYU_BT_AIRPODS_TX_INT_MAX_SPEC) {
		hi = VAYU_BT_AIRPODS_TX_INT_MAX_SPEC;
	}
	*imin = lo;
	*imax = hi;
}

/*
 * Continuity 0x07 (AirPods/Beats Proximity Pairing) read-only validator.
 * Walks BLE AD structures in `ad[0..len-1]` (NEVER modifies input), validates:
 *   - AD type 0xff, flen >= 6, Company ID 0x4c 0x00, Continuity type 0x07
 *   - sub_len = ad[off+5] in [1, flen - 5]
 *   - Extracts AirPods model ID (big-endian bytes at ad[off+7..off+8]) when sub_len >= 3 && flen >= 8
 * Returns true iff a structurally valid Continuity 0x07 AD structure is present.
 */
static inline bool
vayu_bt_continuity_validate_07(const uint8_t *ad, size_t len, struct vayu_bt_airpods_info *info_out)
{
	size_t off = 0U;

	if (info_out != NULL) {
		memset(info_out, 0, sizeof(*info_out));
	}
	if (ad == NULL || len < 7U) {
		return false;
	}
	while (off < len) {
		uint8_t flen = ad[off];
		if (flen == 0U) {
			break;
		}
		if (off + 1U + (size_t)flen > len) {
			return false;
		}
		if (ad[off + 1U] == 0xffU && flen >= 4U &&
		    ad[off + 2U] == VAYU_BT_APPLE_COMPANY_LO &&
		    ad[off + 3U] == VAYU_BT_APPLE_COMPANY_HI &&
		    ad[off + 4U] == VAYU_BT_CONT_TYPE_AIRPODS) {
			if (flen < 6U || off + 6U >= len) {
				return false;
			}
			uint8_t sub_len = ad[off + 5U];
			if (sub_len < 1U || sub_len > (uint8_t)(flen - 5U)) {
				return false;
			}
			if (info_out != NULL) {
				info_out->valid = true;
				info_out->flen = flen;
				info_out->sub_len = sub_len;
				info_out->pairing_mode = ad[off + 6U];
				if (sub_len >= 3U && flen >= 8U && off + 8U < len) {
					info_out->model_id = (uint16_t)(((uint16_t)ad[off + 7U] << 8) |
					    (uint16_t)ad[off + 8U]);
				} else {
					info_out->model_id = VAYU_BT_AIRPODS_MODEL_NONE;
				}
			}
			return true;
		}
		off += 1U + (size_t)flen;
	}
	return false;
}

/*
 * General read-only Apple 0x004c Continuity AD parser (0x05 AirDrop, 0x07 AirPods,
 * 0x0c Handoff, 0x10 Nearby Info, etc.). Never extracts or logs MACs, auth tags, or hashes.
 */
static inline bool
vayu_bt_continuity_parse_ad(const uint8_t *ad, size_t len, struct vayu_bt_continuity_info *out)
{
	size_t off = 0U;

	if (out != NULL) {
		memset(out, 0, sizeof(*out));
	}
	if (ad == NULL || len < 5U) {
		return false;
	}
	while (off < len) {
		uint8_t flen = ad[off];
		if (flen == 0U) {
			break;
		}
		if (off + 1U + (size_t)flen > len) {
			return false;
		}
		if (ad[off + 1U] == 0xffU && flen >= 4U &&
		    ad[off + 2U] == VAYU_BT_APPLE_COMPANY_LO &&
		    ad[off + 3U] == VAYU_BT_APPLE_COMPANY_HI) {
			uint8_t ctype = ad[off + 4U];
			uint8_t sub_len = (flen >= 5U && off + 5U < len) ? ad[off + 5U] : 0U;

			if (ctype == VAYU_BT_CONT_TYPE_AIRDROP) {
				if (flen < 6U || sub_len < 1U || sub_len > (uint8_t)(flen - 5U)) {
					return false;
				}
			} else if (ctype == VAYU_BT_CONT_TYPE_AIRPODS) {
				struct vayu_bt_airpods_info ap;
				if (!vayu_bt_continuity_validate_07(ad + off, 1U + (size_t)flen, &ap)) {
					return false;
				}
				if (out != NULL) {
					out->found = true;
					out->type = ctype;
					out->sub_len = ap.sub_len;
					out->airpods = ap;
				}
				return true;
			} else if (ctype == VAYU_BT_CONT_TYPE_HANDOFF) {
				if (flen < 6U || sub_len < 1U || sub_len > (uint8_t)(flen - 5U)) {
					return false;
				}
			} else if (ctype == VAYU_BT_CONT_TYPE_NEARBY_INFO) {
				if (flen < 6U || sub_len < 1U || sub_len > (uint8_t)(flen - 5U)) {
					return false;
				}
				if (out != NULL) {
					out->found = true;
					out->type = ctype;
					out->sub_len = sub_len;
					/* data_flags sits at sub-TLV byte 1 (ad[off + 7]) */
					if (sub_len >= 2U && flen >= 7U && off + 7U < len) {
						out->nearby_has_04 =
						    (ad[off + 7U] & VAYU_BT_NEARBY_INFO_FLAG_04) != 0U;
					}
				}
				return true;
			}

			if (out != NULL) {
				out->found = true;
				out->type = ctype;
				out->sub_len = sub_len;
			}
			return true;
		}
		off += 1U + (size_t)flen;
	}
	return false;
}

static inline void
vayu_bt_ext_adv_record_ci(struct vayu_bt_ext_adv_summary *s, const struct vayu_bt_continuity_info *ci)
{
	if (!ci->found) {
		return;
	}
	if (s->first_ctype < 0) {
		s->first_ctype = (int)ci->type;
	}
	switch (ci->type) {
	case VAYU_BT_CONT_TYPE_AIRDROP:
		s->cnt_airdrop++;
		break;
	case VAYU_BT_CONT_TYPE_AIRPODS:
		s->cnt_airpods++;
		if (s->first_airpods_id == 0U && ci->airpods.model_id != 0U) {
			s->first_airpods_id = ci->airpods.model_id;
		}
		break;
	case VAYU_BT_CONT_TYPE_HANDOFF:
		s->cnt_handoff++;
		break;
	case VAYU_BT_CONT_TYPE_NEARBY_INFO:
		s->cnt_nearby_info++;
		break;
	default:
		s->cnt_other_apple++;
		break;
	}
}

/*
 * Bluetooth Core 5.x §7.7.65.13 HCI_LE_Extended_Advertising_Report (0x3e subevent 0x0d) parser.
 * Exact wire layout:
 *   ev[0]     = 0x04 (H4 Event)
 *   ev[1]     = 0x3e (LE Meta Event)
 *   ev[2]     = Parameter_Total_Length
 *   ev[3]     = 0x0d (Subevent_Code)
 *   ev[4]     = Num_Reports
 *   Per report at `pos`:
 *     pos+0..1   Event_Type (2)
 *     pos+2      Address_Type (1)
 *     pos+3..8   Address (6)               [NEVER logged or copied]
 *     pos+9      Primary_PHY (1)
 *     pos+10     Secondary_PHY (1)
 *     pos+11     Advertising_SID (1)
 *     pos+12     Tx_Power (1)
 *     pos+13     RSSI (1)
 *     pos+14..15 Periodic_Adv_Interval (2)
 *     pos+16     Direct_Address_Type (1)
 *     pos+17..22 Direct_Address (6)        [NEVER logged or copied]
 *     pos+23     Data_Length (1)           [24-byte header total]
 *     pos+24..   Data[Data_Length]
 */
static inline bool
vayu_bt_ext_adv_parse(const uint8_t *ev, size_t ev_len, struct vayu_bt_ext_adv_summary *out)
{
	size_t wire_end;
	size_t limit;
	size_t pos;
	uint8_t num_reports;

	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->first_ctype = -1;

	if (ev == NULL || ev_len < 5U ||
	    ev[0] != VAYU_BT_CONT_H4_EVT ||
	    ev[1] != VAYU_BT_CONT_EVT_LE_META ||
	    ev[3] != VAYU_BT_CONT_SUBEVT_EXT_ADV_RPT) {
		return false;
	}

	wire_end = 3U + (size_t)ev[2];
	if (wire_end < 5U) {
		return false;
	}
	limit = ev_len < wire_end ? ev_len : wire_end;
	out->truncated = (ev_len < wire_end);
	num_reports = ev[4];
	out->valid_event = true;
	out->subevent = VAYU_BT_CONT_SUBEVT_EXT_ADV_RPT;
	out->num_reports = num_reports;

	pos = 5U;
	for (uint8_t r = 0U; r < num_reports; r++) {
		if (pos + VAYU_BT_CONT_EXT_RPT_HDR_LEN > limit) {
			out->truncated = true;
			break;
		}
		uint8_t data_len = ev[pos + 23U];
		size_t data_off = pos + VAYU_BT_CONT_EXT_RPT_HDR_LEN;

		/* Reject malformed report claiming more data than declared HCI event length */
		if (data_off + (size_t)data_len > wire_end) {
			out->truncated = true;
			break;
		}
		size_t avail = limit - data_off;
		size_t scan_len = (size_t)data_len <= avail ? (size_t)data_len : avail;
		if ((size_t)data_len > avail) {
			out->truncated = true;
		}

		out->reports_parsed++;
		if (scan_len >= 5U) {
			struct vayu_bt_continuity_info ci;
			if (vayu_bt_continuity_parse_ad(ev + data_off, scan_len, &ci)) {
				vayu_bt_ext_adv_record_ci(out, &ci);
			}
		}

		if ((size_t)data_len > avail) {
			break;
		}
		pos = data_off + (size_t)data_len;
	}
	return true;
}

/*
 * Companion Bluetooth Core 5.x §7.7.65.2 Legacy LE Advertising Report (0x3e subevent 0x02) parser.
 * Exact wire layout: ev[4]=Num_Reports, per report 9-byte header + Data[data_len] + RSSI(1).
 */
static inline bool
vayu_bt_legacy_adv_parse(const uint8_t *ev, size_t ev_len, struct vayu_bt_ext_adv_summary *out)
{
	size_t wire_end;
	size_t limit;
	size_t pos;
	uint8_t num_reports;

	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->first_ctype = -1;

	if (ev == NULL || ev_len < 5U ||
	    ev[0] != VAYU_BT_CONT_H4_EVT ||
	    ev[1] != VAYU_BT_CONT_EVT_LE_META ||
	    ev[3] != VAYU_BT_CONT_SUBEVT_ADV_RPT) {
		return false;
	}

	wire_end = 3U + (size_t)ev[2];
	if (wire_end < 5U) {
		return false;
	}
	limit = ev_len < wire_end ? ev_len : wire_end;
	out->truncated = (ev_len < wire_end);
	num_reports = ev[4];
	out->valid_event = true;
	out->subevent = VAYU_BT_CONT_SUBEVT_ADV_RPT;
	out->num_reports = num_reports;

	pos = 5U;
	for (uint8_t r = 0U; r < num_reports; r++) {
		if (pos + VAYU_BT_CONT_LEG_RPT_HDR_LEN > limit) {
			out->truncated = true;
			break;
		}
		uint8_t data_len = ev[pos + 8U];
		size_t data_off = pos + VAYU_BT_CONT_LEG_RPT_HDR_LEN;

		/* Legacy report includes trailing 1-byte RSSI */
		if (data_off + (size_t)data_len + 1U > wire_end) {
			out->truncated = true;
			break;
		}
		size_t avail = limit - data_off;
		size_t scan_len = (size_t)data_len <= avail ? (size_t)data_len : avail;
		if ((size_t)data_len > avail) {
			out->truncated = true;
		}

		out->reports_parsed++;
		if (scan_len >= 5U) {
			struct vayu_bt_continuity_info ci;
			if (vayu_bt_continuity_parse_ad(ev + data_off, scan_len, &ci)) {
				vayu_bt_ext_adv_record_ci(out, &ci);
			}
		}

		if ((size_t)data_len + 1U > avail) {
			break;
		}
		pos = data_off + (size_t)data_len + 1U;
	}
	return true;
}

#ifdef _SYS_VAYU_BT_ADV_BRIDGE_H_
/*
 * H4-packet-boundary-framed RX filter for `struct vayu_bt_adv_bridge`.
 *
 * Uses `struct vayu_bt_h4_rx_framer` (`rx_pkt_type`, `rx_hdr_need`, `rx_pay_rem`, `rx_hdr_buf[4]`)
 * so that `[0x04, 0x0e, 0x04, ncmd, op_lo, 0x20, status]` is ONLY matched/consumed when byte 0
 * (`0x04`) begins at an actual H4 packet boundary!
 *
 * Any 0x3e LE Advertising Report (subevent 0x02 Legacy or 0x0d Extended), ACL, or SCO packet is
 * forwarded 100% verbatim even when its encrypted AirPods 0x07 payload contains the exact 7-byte
 * sequence `04 0e 04 01 0a 20 00`.
 *
 * IMPORTANT: Call continuously on every RX chunk while `b->mode != 0` so `fr` stays locked to
 * H4 packet boundaries even across `pending` 0 -> 1 transitions.
 */
static inline size_t
vayu_bt_adv_bridge_rx_filter_framed(struct vayu_bt_adv_bridge *b, struct vayu_bt_h4_rx_framer *fr,
    const uint8_t *bytes, size_t count, uint8_t *out, size_t out_size, uint8_t *events_out)
{
	size_t kept = 0U;
	uint8_t evts = 0U;

	if (events_out != NULL) {
		*events_out = 0U;
	}
	if (b == NULL || fr == NULL || b->mode == 0U) {
		size_t n = count < out_size ? count : out_size;
		if (n != 0U && out != NULL && bytes != NULL) {
			memcpy(out, bytes, n);
		}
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

	for (size_t i = 0U; i < count && kept < out_size; i++) {
		uint8_t byte = bytes[i];
		bool at_boundary = false;

		vayu_bt_h4_rx_framer_step(fr, byte, &at_boundary);

		if (b->rx_held == 0U) {
			if (!at_boundary || byte != VAYU_BT_H4_EVT || !vayu_bt_adv_bridge_has_pending(b)) {
				out[kept++] = byte;
				continue;
			}
			b->rx_hold[b->rx_held++] = byte;
			continue;
		}

		/* Continuing a candidate 7-byte bridge Command Complete started at an H4 boundary */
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

		/* Full 7-byte packet-boundary Command Complete matched: consume & mirror status */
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
			if (st != 0U) {
				b->params_programmed = false;
			}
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

#endif /* _SYS_VAYU_BT_CONTINUITY_H_ */
