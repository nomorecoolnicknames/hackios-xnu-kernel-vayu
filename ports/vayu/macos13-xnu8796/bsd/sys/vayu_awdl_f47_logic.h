/*
 * vayu_awdl_f47_logic.h -- Pure freestanding C11 logic for Track F47-03:
 *   1. WCN3990 WMI 0x7006 (WMI_TLV_MGMT_TX_COMPLETION_EVENTID, TLV tag 0x1a7, len 20)
 *      parser & dual 32-bit/16-bit desc_id routing (preserving ap1 0x41000000/0x4100
 *      and en0 STA low desc_ids, while handling WCN3990's 16-bit desc_id truncation).
 *   2. 5 GHz AWDL Social Channel selection (ch 149 5745 MHz OPCLASS 0x7c95,
 *      ch 44 5220 MHz OPCLASS 0x732c, ch 6 2437 MHz OPCLASS 0x5106) matched to
 *      en0 STA band & regulatory rules, with vayu_awdl_chan= override.
 *   3. WMI_MGMT_RX_EVENTID (0x7001) Action Frame (fc=0xd0, Category 0x7f, OUI 00:17:f2)
 *      parsing (clamping to hdr->buf_len) and classification.
 *   4. STA-safe brief passive off-channel dwell scheduler (WMI_START_SCAN_CMDID 0x3001,
 *      isolated scan_id 0xa047, 30-50 ms dwell, single-channel-per-dwell while en0 STA
 *      is associated, on-channel PSF/MIF TX during FOREIGN_CHANNEL window).
 *
 * Strictly opt-in behind vayu_airdrop_f47=1 (default 0 = exact legacy behavior).
 * Zero kernel-only dependencies; compiles cleanly under GCC, Clang, and XNU.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_AWDL_F47_LOGIC_H_
#define _SYS_VAYU_AWDL_F47_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- WCN3990 WMI Event / Command / TLV Constants ---------------------------------------------- */

#define VAYU_AWDL_F47_WMI_EV_SCAN               0x3001U
#define VAYU_AWDL_F47_WMI_CMD_START_SCAN        0x3001U
#define VAYU_AWDL_F47_WMI_EV_MGMT_RX            0x7001U
#define VAYU_AWDL_F47_WMI_EV_MGMT_TX_COMPL      0x7006U
#define VAYU_AWDL_F47_WMI_CMD_MGMT_TX_SEND      0x7008U

#define VAYU_AWDL_F47_TAG_ARRAY_UINT32          0x10U
#define VAYU_AWDL_F47_TAG_ARRAY_BYTE            0x11U
#define VAYU_AWDL_F47_TAG_ARRAY_FIXED_STRUCT    0x13U
#define VAYU_AWDL_F47_TAG_SCAN_EVENT            0x24U
#define VAYU_AWDL_F47_TAG_MGMT_RX_HDR           0x2cU
#define VAYU_AWDL_F47_TAG_START_SCAN_CMD        0x4dU
#define VAYU_AWDL_F47_TAG_MGMT_TX_SEND          0x1a6U
#define VAYU_AWDL_F47_TAG_MGMT_TX_COMPL         0x1a7U

/* Isolated scan_id / scan_req_id so AWDL off-channel dwells never collide with iOS scan 0xa001 */
#define VAYU_AWDL_F47_SCAN_ID                   0xa047U
#define VAYU_AWDL_F47_SCAN_REQ_ID               0xa047U

#define VAYU_AWDL_F47_SCAN_EV_STARTED           0x001U
#define VAYU_AWDL_F47_SCAN_EV_COMPLETED         0x002U
#define VAYU_AWDL_F47_SCAN_EV_BSS_CHANNEL       0x004U
#define VAYU_AWDL_F47_SCAN_EV_FOREIGN           0x008U
#define VAYU_AWDL_F47_SCAN_EV_DEQUEUED          0x010U
#define VAYU_AWDL_F47_SCAN_EV_PREEMPTED         0x020U
#define VAYU_AWDL_F47_SCAN_EV_START_FAILED      0x040U
#define VAYU_AWDL_F47_SCAN_EV_FOREIGN_EXIT      0x100U

#define VAYU_AWDL_F47_SCAN_PASSIVE              0x01U
#define VAYU_AWDL_F47_SCAN_CHAN_STAT            0x10U
#define VAYU_AWDL_F47_SCAN_FILTER_PROBE_REQ     0x20U

/* WMI_MGMT_TX_COMPLETION status values (ath10k / WCN3990) */
#define VAYU_AWDL_F47_TX_STATUS_OK              0U
#define VAYU_AWDL_F47_TX_STATUS_DISCARD         1U
#define VAYU_AWDL_F47_TX_STATUS_INSPECT         2U
#define VAYU_AWDL_F47_TX_STATUS_NO_ACK          3U

/*
 * Dual 32-bit + 16-bit desc_id tags:
 * Live i16-f46 logs proved WCN3990 firmware truncates WMI_MGMT_TX_SEND desc_id to 16 bits
 * (0x5a000001 -> 0x00000001). Putting the tag in BOTH bits [31:24] and bits [15:8] ensures
 * unambiguous owner identification regardless of whether firmware echoes 32 bits or 16 bits:
 *   - en0 STA:  0x0001..0x3fff (untouched sequential low IDs)
 *   - ap1 AP:   0x41004100..0x410041ff (32-bit: 0x41xxxxxx, 16-bit: 0x41xx)
 *   - awdl0:    0x5a005a00..0x5a005aff (32-bit: 0x5axxxxxx, 16-bit: 0x5axx)
 */
#define VAYU_AWDL_F47_AP_TAG32_MASK             0xff000000U
#define VAYU_AWDL_F47_AP_TAG32_MAGIC            0x41000000U
#define VAYU_AWDL_F47_AP_TAG16_MASK             0x0000ff00U
#define VAYU_AWDL_F47_AP_TAG16_MAGIC            0x00004100U

#define VAYU_AWDL_F47_AWDL_TAG32_MASK           0xff000000U
#define VAYU_AWDL_F47_AWDL_TAG32_MAGIC          0x5a000000U
#define VAYU_AWDL_F47_AWDL_TAG16_MASK           0x0000ff00U
#define VAYU_AWDL_F47_AWDL_TAG16_MAGIC          0x00005a00U

#define VAYU_AWDL_F47_INFLIGHT_SLOTS            8U

/* AWDL social channels & OPCLASS wire encodings (LE16: [chan, opclass]) */
#define VAYU_AWDL_F47_CHAN_6                    6U
#define VAYU_AWDL_F47_CHAN_44                   44U
#define VAYU_AWDL_F47_CHAN_149                  149U

#define VAYU_AWDL_F47_FREQ_6                    2437U
#define VAYU_AWDL_F47_FREQ_44                   5220U
#define VAYU_AWDL_F47_FREQ_149                  5745U

#define VAYU_AWDL_F47_OPCLASS_6                 0x5106U /* opclass 81 (0x51), ch 6 (0x06) */
#define VAYU_AWDL_F47_OPCLASS_44                0x732cU /* opclass 115 (0x73), ch 44 (0x2c) */
#define VAYU_AWDL_F47_OPCLASS_149               0x7c95U /* opclass 124 (0x7c), ch 149 (0x95) */

/* Sentinel returned by vayu_awdl_f47_mgmt_tx_freq() when off-channel TX should be deferred */
#define VAYU_AWDL_F47_TX_DEFER                  0xffffU

/* Dwell scheduler safe bounds (always < 102.4 ms AP beacon interval!) */
#define VAYU_AWDL_F47_DWELL_DEFAULT_MS          40U
#define VAYU_AWDL_F47_DWELL_MIN_MS              20U
#define VAYU_AWDL_F47_DWELL_MAX_MS              80U
#define VAYU_AWDL_F47_DWELL_INTERVAL_MS         2000U
#define VAYU_AWDL_F47_DWELL_MAX_BACKOFF_MS      10000U
#define VAYU_AWDL_F47_DWELL_STUCK_GUARD_MS      500U
#define VAYU_AWDL_F47_DWELL_MAX_CHANS           3U

/* ---- Little-endian byte helpers --------------------------------------------------------------- */

static inline uint16_t
vayu_awdl_f47_rd16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
vayu_awdl_f47_rd32(const uint8_t *p)
{
	return (uint32_t)vayu_awdl_f47_rd16(p) | ((uint32_t)vayu_awdl_f47_rd16(p + 2) << 16);
}

static inline uint8_t *
vayu_awdl_f47_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)(v >> 8);
	return p + 2;
}

static inline uint8_t *
vayu_awdl_f47_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)((v >> 8) & 0xffU);
	p[2] = (uint8_t)((v >> 16) & 0xffU);
	p[3] = (uint8_t)(v >> 24);
	return p + 4;
}

static inline uint8_t *
vayu_awdl_f47_put_tlv(uint8_t *p, uint16_t tag, uint16_t len)
{
	p = vayu_awdl_f47_put16(p, len);
	p = vayu_awdl_f47_put16(p, tag);
	return p;
}

/* ---- Boot-arg / Config Resolution ------------------------------------------------------------- */

struct vayu_awdl_f47_cfg {
	bool     f47_enabled;
	bool     awdl_on;
	bool     awdl_tx_on;
	uint8_t  chan_override;         /* 0 = auto band-match, else 6 / 44 / 149 */
	uint32_t dwell_ms;              /* 0 = off-channel dwell disabled, else [20..80] ms */
};

static inline bool
vayu_awdl_f47_is_social_chan(uint32_t ch)
{
	return ch == VAYU_AWDL_F47_CHAN_6 ||
	       ch == VAYU_AWDL_F47_CHAN_44 ||
	       ch == VAYU_AWDL_F47_CHAN_149;
}

/*
 * Resolve F47-03 + legacy AWDL flags across i16, i27, and mac13.
 * Default when vayu_airdrop_f47=0: f47_enabled=false, dwell_ms=0, chan_override=0
 * (byte-for-byte legacy behavior). Explicit =0 overrides always win.
 */
static inline void
vayu_awdl_f47_resolve_cfg(
    uint32_t airdrop_f47,
    uint32_t umbrella_f38,
    uint32_t umbrella_f39,
    uint32_t umbrella_f41,
    uint32_t umbrella_mac_airdrop,
    bool has_wifi_awdl, uint32_t wifi_awdl,
    bool has_awdl_tx, uint32_t awdl_tx,
    bool has_awdl_chan, uint32_t awdl_chan,
    bool has_dwell_ms, uint32_t dwell_ms_arg,
    struct vayu_awdl_f47_cfg *out)
{
	bool f47;
	bool any_umbrella;

	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	f47 = (airdrop_f47 != 0U);
	any_umbrella = f47 || (umbrella_f38 != 0U) || (umbrella_f39 != 0U) ||
	    (umbrella_f41 != 0U) || (umbrella_mac_airdrop != 0U);

	out->f47_enabled = f47;
	out->awdl_on = has_wifi_awdl ? (wifi_awdl != 0U) : any_umbrella;
	if (!out->awdl_on) {
		out->awdl_tx_on = false;
	} else if (has_awdl_tx) {
		out->awdl_tx_on = (awdl_tx != 0U);
	} else {
		out->awdl_tx_on = any_umbrella;
	}

	if (f47) {
		if (has_awdl_chan && vayu_awdl_f47_is_social_chan(awdl_chan)) {
			out->chan_override = (uint8_t)awdl_chan;
		} else {
			out->chan_override = 0U;
		}
		if (has_dwell_ms) {
			if (dwell_ms_arg == 0U) {
				out->dwell_ms = 0U;
			} else if (dwell_ms_arg < VAYU_AWDL_F47_DWELL_MIN_MS) {
				out->dwell_ms = VAYU_AWDL_F47_DWELL_MIN_MS;
			} else if (dwell_ms_arg > VAYU_AWDL_F47_DWELL_MAX_MS) {
				out->dwell_ms = VAYU_AWDL_F47_DWELL_MAX_MS;
			} else {
				out->dwell_ms = dwell_ms_arg;
			}
		} else {
			out->dwell_ms = VAYU_AWDL_F47_DWELL_DEFAULT_MS;
		}
	} else {
		out->chan_override = 0U;
		out->dwell_ms = 0U;
	}
}

/* ---- 1. WMI 0x7006 (TLV tag 0x1a7) Management TX Completion Parser & Routing ------------------ */

struct vayu_awdl_f47_tx_compl {
	bool     valid;
	uint32_t desc_id;
	uint32_t status;        /* 0=OK, 1=DISCARD, 2=INSPECT, 3=NO_ACK */
	uint32_t pdev_id;
	uint32_t ppdu_id;
	uint32_t ack_rssi;
	uint16_t tlv_tag;
	uint16_t tlv_len;
};

/*
 * Parse WMI_TLV_MGMT_TX_COMPLETION_EVENTID (0x7006) payload (after 4-byte WMI event ID).
 * WCN3990 wire layout (confirmed in live i16-f46 logs: event len 28 -> payload len 24):
 *   TLV hdr (4B): le16 len=20, le16 tag=0x1a7 (WMI_TLV_TAG_STRUCT_MGMT_TX_COMPL_EVENT)
 *   TLV val (20B):
 *     +0  le32 desc_id
 *     +4  le32 status    (0=OK, 1=DISCARD, 2=INSPECT, 3=NO_ACK)
 *     +8  le32 pdev_id
 *     +12 le32 ppdu_id
 *     +16 le32 ack_rssi
 */
static inline bool
vayu_awdl_f47_parse_mgmt_tx_compl(const uint8_t *p, uint32_t len,
    struct vayu_awdl_f47_tx_compl *out)
{
	uint32_t off;

	if (out != NULL) {
		memset(out, 0, sizeof(*out));
	}
	if (p == NULL || out == NULL || len < 12U) {
		return false;
	}
	for (off = 0U; off + 4U <= len; ) {
		uint16_t tlen = vayu_awdl_f47_rd16(p + off);
		uint16_t ttag = vayu_awdl_f47_rd16(p + off + 2U);
		uint32_t next;

		if (off + 4U + (uint32_t)tlen > len) {
			break;
		}
		if (ttag == VAYU_AWDL_F47_TAG_MGMT_TX_COMPL && tlen >= 8U) {
			const uint8_t *v = p + off + 4U;
			out->valid = true;
			out->tlv_tag = ttag;
			out->tlv_len = tlen;
			out->desc_id = vayu_awdl_f47_rd32(v + 0U);
			out->status = vayu_awdl_f47_rd32(v + 4U);
			out->pdev_id = (tlen >= 12U) ? vayu_awdl_f47_rd32(v + 8U) : 0U;
			out->ppdu_id = (tlen >= 16U) ? vayu_awdl_f47_rd32(v + 12U) : 0U;
			out->ack_rssi = (tlen >= 20U) ? vayu_awdl_f47_rd32(v + 16U) : 0U;
			return true;
		}
		next = off + 4U + (uint32_t)tlen;
		if (next <= off) {
			break;
		}
		off = next;
	}
	return false;
}

static inline uint32_t
vayu_awdl_f47_make_awdl_desc_id(uint32_t seq)
{
	return VAYU_AWDL_F47_AWDL_TAG32_MAGIC | VAYU_AWDL_F47_AWDL_TAG16_MAGIC | (seq & 0x00ffU);
}

static inline uint32_t
vayu_awdl_f47_make_ap_desc_id(uint32_t seq)
{
	return VAYU_AWDL_F47_AP_TAG32_MAGIC | VAYU_AWDL_F47_AP_TAG16_MAGIC | (seq & 0x00ffU);
}

static inline bool
vayu_awdl_f47_is_ap_desc_id(uint32_t desc_id)
{
	if ((desc_id & VAYU_AWDL_F47_AP_TAG32_MASK) == VAYU_AWDL_F47_AP_TAG32_MAGIC) {
		return true;
	}
	if ((desc_id & 0xffff0000U) == 0U &&
	    (desc_id & VAYU_AWDL_F47_AP_TAG16_MASK) == VAYU_AWDL_F47_AP_TAG16_MAGIC) {
		return true;
	}
	return false;
}

static inline bool
vayu_awdl_f47_is_awdl_desc_id(uint32_t desc_id)
{
	if ((desc_id & VAYU_AWDL_F47_AWDL_TAG32_MASK) == VAYU_AWDL_F47_AWDL_TAG32_MAGIC) {
		return true;
	}
	if ((desc_id & 0xffff0000U) == 0U &&
	    (desc_id & VAYU_AWDL_F47_AWDL_TAG16_MASK) == VAYU_AWDL_F47_AWDL_TAG16_MAGIC) {
		return true;
	}
	return false;
}

/* Per-AWDL management TX completion tracker (supports 32-bit, 16-bit, and inflight matching). */
struct vayu_awdl_f47_tx_tracker {
	uint32_t tx_ok;
	uint32_t tx_fail;
	uint32_t tx_discard;
	uint32_t tx_inspect;
	uint32_t tx_no_ack;
	uint32_t last_tx_status;
	uint32_t last_desc_id;
	uint32_t last_ack_rssi;
	bool     has_compl;
	uint32_t inflight_desc[VAYU_AWDL_F47_INFLIGHT_SLOTS];
	bool     inflight_used[VAYU_AWDL_F47_INFLIGHT_SLOTS];
	uint32_t inflight_wr;
};

static inline void
vayu_awdl_f47_tx_tracker_reset(struct vayu_awdl_f47_tx_tracker *tr)
{
	if (tr != NULL) {
		memset(tr, 0, sizeof(*tr));
	}
}

static inline void
vayu_awdl_f47_tx_tracker_submit(struct vayu_awdl_f47_tx_tracker *tr, uint32_t desc_id)
{
	uint32_t slot;

	if (tr == NULL) {
		return;
	}
	slot = tr->inflight_wr % VAYU_AWDL_F47_INFLIGHT_SLOTS;
	tr->inflight_wr++;
	tr->inflight_desc[slot] = desc_id;
	tr->inflight_used[slot] = true;
}

/*
 * Consume a decoded WMI 0x7006 completion if it belongs to AWDL.
 * Matches:
 *   1. Direct 32-bit AWDL tag (0x5axxxxxx)
 *   2. Direct 16-bit truncated AWDL tag (0x00005axx)
 *   3. Exact or 16-bit-masked match against an active inflight submitted AWDL desc_id
 * Never matches AP (0x41xxxxxx / 0x000041xx) or STA-only descriptors.
 * Returns true if consumed by AWDL, false otherwise.
 */
static inline bool
vayu_awdl_f47_tx_tracker_complete(struct vayu_awdl_f47_tx_tracker *tr,
    uint32_t desc_id, uint32_t status, uint32_t ack_rssi)
{
	bool matched = false;

	if (tr == NULL || vayu_awdl_f47_is_ap_desc_id(desc_id)) {
		return false;
	}
	for (uint32_t i = 0U; i < VAYU_AWDL_F47_INFLIGHT_SLOTS; i++) {
		if (!tr->inflight_used[i]) {
			continue;
		}
		if (tr->inflight_desc[i] == desc_id ||
		    ((desc_id & 0xffff0000U) == 0U &&
		     (tr->inflight_desc[i] & 0x0000ffffU) == desc_id)) {
			tr->inflight_used[i] = false;
			matched = true;
			break;
		}
	}
	if (!matched && vayu_awdl_f47_is_awdl_desc_id(desc_id)) {
		matched = true;
	}
	if (!matched) {
		return false;
	}
	tr->has_compl = true;
	tr->last_desc_id = desc_id;
	tr->last_tx_status = status;
	tr->last_ack_rssi = ack_rssi;
	if (status == VAYU_AWDL_F47_TX_STATUS_OK) {
		tr->tx_ok++;
	} else {
		tr->tx_fail++;
		if (status == VAYU_AWDL_F47_TX_STATUS_DISCARD) {
			tr->tx_discard++;
		} else if (status == VAYU_AWDL_F47_TX_STATUS_INSPECT) {
			tr->tx_inspect++;
		} else if (status == VAYU_AWDL_F47_TX_STATUS_NO_ACK) {
			tr->tx_no_ack++;
		}
	}
	return true;
}

/* ---- 2. 5 GHz AWDL Social Channel (149 / 44) & OPCLASS Selection ------------------------------ */

static inline uint16_t
vayu_awdl_f47_chan_to_freq(uint8_t ch)
{
	if (ch >= 1U && ch <= 13U) {
		return (uint16_t)(2407U + (uint16_t)ch * 5U);
	}
	if (ch == 14U) {
		return 2484U;
	}
	if (ch >= 36U && ch <= 177U) {
		return (uint16_t)(5000U + (uint16_t)ch * 5U);
	}
	return VAYU_AWDL_F47_FREQ_6;
}

static inline uint8_t
vayu_awdl_f47_freq_to_chan(uint32_t freq)
{
	if (freq >= 2412U && freq <= 2472U && ((freq - 2407U) % 5U) == 0U) {
		return (uint8_t)((freq - 2407U) / 5U);
	}
	if (freq == 2484U) {
		return 14U;
	}
	if (freq >= 5180U && freq <= 5885U && ((freq - 5000U) % 5U) == 0U) {
		return (uint8_t)((freq - 5000U) / 5U);
	}
	return 0U;
}

/*
 * Apple AWDL OPCLASS 2-byte channel slot encoding (LE16 = [chan, opclass]):
 *   - ch 149 (5745 MHz) -> 0x7c95 (opclass 124 / UNII-3 20 MHz)
 *   - ch 44  (5220 MHz) -> 0x732c (opclass 115 / UNII-1 20 MHz)
 *   - ch 6   (2437 MHz) -> 0x5106 (opclass 81  / 2.4 GHz 20 MHz)
 */
static inline uint16_t
vayu_awdl_f47_chan_to_opclass(uint8_t ch)
{
	uint8_t opclass = 81U;

	if (ch >= 36U && ch <= 48U) {
		opclass = 115U;
	} else if (ch >= 149U && ch <= 165U) {
		opclass = 124U;
	} else if (ch > 14U) {
		opclass = 118U;
	}
	return (uint16_t)((uint16_t)ch | ((uint16_t)opclass << 8));
}

/*
 * Select the active AWDL social channel (149, 44, or 6) based on en0 STA operating channel
 * and regulatory permission:
 *   - f47_enabled == false: always returns 6 (exact legacy behavior).
 *   - override_chan in {6, 44, 149}: always honored.
 *   - STA on 2.4 GHz (1..14): ch 6.
 *   - STA on 5 GHz (>= 36): ch 44 if STA is literally on ch 44 (zero off-channel!), else
 *     ch 149 if permitted by REG_CHAN_LIST_CC (primary Apple 5 GHz AWDL social channel,
 *     matching Vlad's ch 161 CN/US AP), else ch 44 if permitted (EU/JP), else ch 6.
 *   - STA idle (0): ch 149 if permitted, else ch 44 if permitted, else ch 6.
 */
static inline uint8_t
vayu_awdl_f47_select_social_chan(uint8_t sta_chan, uint8_t override_chan,
    bool allow_149, bool allow_44, bool f47_enabled)
{
	if (!f47_enabled) {
		return VAYU_AWDL_F47_CHAN_6;
	}
	if (vayu_awdl_f47_is_social_chan(override_chan)) {
		return override_chan;
	}
	if (sta_chan >= 1U && sta_chan <= 14U) {
		return VAYU_AWDL_F47_CHAN_6;
	}
	if (sta_chan == VAYU_AWDL_F47_CHAN_44 && allow_44) {
		return VAYU_AWDL_F47_CHAN_44;
	}
	if (allow_149) {
		return VAYU_AWDL_F47_CHAN_149;
	}
	if (allow_44) {
		return VAYU_AWDL_F47_CHAN_44;
	}
	return VAYU_AWDL_F47_CHAN_6;
}

/*
 * Choose the chanfreq argument for WMI_MGMT_TX_SEND_CMDID (0x7008):
 *   - Legacy (f47_enabled == false): returns awdl_chan frequency directly.
 *   - Same channel as en0 STA (sta_chan != 0 && sta_chan == awdl_chan): returns 0
 *     (vdev's current operating channel -> zero off-channel jump, WCN3990 status=0).
 *   - Active off-channel dwell tuned to target frequency: returns offchan_freq.
 *   - Otherwise (STA is on a different channel and radio is NOT dwelling): returns
 *     VAYU_AWDL_F47_TX_DEFER (0xffff) so caller defers TX until the dwell window
 *     instead of provoking guaranteed WCN3990 status=1 (DISCARD).
 */
static inline uint16_t
vayu_awdl_f47_mgmt_tx_freq(uint8_t sta_chan, uint8_t awdl_chan,
    bool offchan_active, uint16_t offchan_freq, bool f47_enabled)
{
	uint16_t target_freq = vayu_awdl_f47_chan_to_freq(awdl_chan);

	if (!f47_enabled) {
		return target_freq;
	}
	if (sta_chan != 0U && sta_chan == awdl_chan) {
		return 0U;
	}
	if (offchan_active && offchan_freq == target_freq) {
		return offchan_freq;
	}
	return VAYU_AWDL_F47_TX_DEFER;
}

/* ---- 3. WMI_MGMT_RX_EVENTID (0x7001) Action Frame Parsing & Classification -------------------- */

enum vayu_awdl_f47_rx_kind {
	VAYU_AWDL_F47_RX_NONE = 0,
	VAYU_AWDL_F47_RX_AWDL_AF = 1,
	VAYU_AWDL_F47_RX_OTHER_ACTION = 2
};

struct vayu_awdl_f47_mgmt_rx {
	bool                       valid;
	uint32_t                   chan;
	int16_t                    rssi;
	uint32_t                   buf_len;
	const uint8_t             *frame;
	uint32_t                   frame_len;
	enum vayu_awdl_f47_rx_kind kind;
	uint8_t                    awdl_subtype;
};

/* Classify a raw 802.11 management frame starting at FC byte 0. */
static inline enum vayu_awdl_f47_rx_kind
vayu_awdl_f47_classify_action(const uint8_t *f, uint32_t flen, uint8_t *subtype_out)
{
	if (subtype_out != NULL) {
		*subtype_out = 0U;
	}
	if (f == NULL || flen < 25U) {
		return VAYU_AWDL_F47_RX_NONE;
	}
	/* Type=Mgmt (bits 3:2 == 0), Subtype=Action (bits 7:4 == 0xd -> 0xd0) */
	if ((f[0] & 0xfcU) != 0xd0U) {
		return VAYU_AWDL_F47_RX_NONE;
	}
	/* Apple AWDL Vendor Action Frame: Category 0x7f, OUI 00:17:f2, Type 0x08, PSF(0)/MIF(3) */
	if (flen >= 40U &&
	    f[24] == 0x7fU &&
	    f[25] == 0x00U && f[26] == 0x17U && f[27] == 0xf2U &&
	    f[28] == 0x08U &&
	    (f[30] == 0x00U || f[30] == 0x03U)) {
		if (subtype_out != NULL) {
			*subtype_out = f[30];
		}
		return VAYU_AWDL_F47_RX_AWDL_AF;
	}
	return VAYU_AWDL_F47_RX_OTHER_ACTION;
}

/*
 * Parse WMI_MGMT_RX_EVENTID (0x7001) TLVs (TAG_MGMT_RX_HDR 0x2c + TAG_ARRAY_BYTE 0x11),
 * clamp frame_len to hdr->buf_len (removing 4-byte TLV padding!), extract hardware RX channel
 * and RSSI (snr - 95), and classify Action frames.
 */
static inline bool
vayu_awdl_f47_parse_mgmt_rx(const uint8_t *p, uint32_t len,
    struct vayu_awdl_f47_mgmt_rx *out)
{
	const uint8_t *hdr = NULL;
	const uint8_t *frame = NULL;
	uint32_t hlen = 0U, flen = 0U, off = 0U;

	if (out != NULL) {
		memset(out, 0, sizeof(*out));
	}
	if (p == NULL || out == NULL || len < 8U) {
		return false;
	}
	while (off + 4U <= len) {
		uint16_t tlen = vayu_awdl_f47_rd16(p + off);
		uint16_t ttag = vayu_awdl_f47_rd16(p + off + 2U);
		uint32_t next;

		if (off + 4U + (uint32_t)tlen > len) {
			break;
		}
		if (ttag == VAYU_AWDL_F47_TAG_MGMT_RX_HDR && hdr == NULL) {
			hdr = p + off + 4U;
			hlen = tlen;
		} else if (ttag == VAYU_AWDL_F47_TAG_ARRAY_BYTE && frame == NULL) {
			frame = p + off + 4U;
			flen = tlen;
		}
		next = off + 4U + (uint32_t)tlen;
		if (next <= off) {
			break;
		}
		off = next;
	}
	if (frame == NULL || flen < 24U) {
		return false;
	}
	out->valid = true;
	out->chan = 0U;
	out->rssi = -60;
	out->buf_len = flen;
	if (hdr != NULL && hlen >= 20U) {
		uint32_t hdr_chan = vayu_awdl_f47_rd32(hdr + 0U);
		uint32_t hdr_snr = vayu_awdl_f47_rd32(hdr + 4U);
		uint32_t hdr_blen = vayu_awdl_f47_rd32(hdr + 16U);

		out->chan = hdr_chan;
		out->rssi = (int16_t)((int32_t)hdr_snr - 95);
		if (hdr_blen > 0U && hdr_blen < flen) {
			flen = hdr_blen;
		}
		out->buf_len = hdr_blen;
	}
	out->frame = frame;
	out->frame_len = flen;
	out->kind = vayu_awdl_f47_classify_action(frame, flen, &out->awdl_subtype);
	return true;
}

/* ---- 4. STA-Safe Brief Passive Off-Channel Dwell Scheduler ------------------------------------ */

struct vayu_awdl_f47_dwell_sched {
	bool     enabled;
	uint32_t dwell_ms;
	uint32_t interval_ms;
	uint8_t  pinned_chan;

	bool     in_flight;
	bool     foreign_active;
	uint16_t foreign_freq;
	uint16_t req_freqs[VAYU_AWDL_F47_DWELL_MAX_CHANS];
	uint32_t req_nfreqs;
	uint64_t start_ms;
	uint64_t last_done_ms;
	uint32_t backoff_ms;
	uint32_t cycle_idx;
	uint32_t tx_sent_in_dwell;

	/* Diagnostics */
	uint32_t dwells_req;
	uint32_t dwells_ok;
	uint32_t dwells_fail;
	uint32_t dwells_timeout;
	uint32_t foreign_hits;
	uint32_t offchan_tx_triggers;
};

static inline void
vayu_awdl_f47_dwell_init(struct vayu_awdl_f47_dwell_sched *ds,
    bool f47_enabled, uint32_t dwell_ms, uint8_t pinned_chan)
{
	if (ds == NULL) {
		return;
	}
	memset(ds, 0, sizeof(*ds));
	ds->enabled = f47_enabled && (dwell_ms != 0U);
	if (dwell_ms == 0U) {
		ds->dwell_ms = 0U;
	} else if (dwell_ms < VAYU_AWDL_F47_DWELL_MIN_MS) {
		ds->dwell_ms = VAYU_AWDL_F47_DWELL_MIN_MS;
	} else if (dwell_ms > VAYU_AWDL_F47_DWELL_MAX_MS) {
		ds->dwell_ms = VAYU_AWDL_F47_DWELL_MAX_MS;
	} else {
		ds->dwell_ms = dwell_ms;
	}
	ds->interval_ms = VAYU_AWDL_F47_DWELL_INTERVAL_MS;
	ds->backoff_ms = VAYU_AWDL_F47_DWELL_INTERVAL_MS;
	ds->pinned_chan = vayu_awdl_f47_is_social_chan(pinned_chan) ? pinned_chan : 0U;
}

static inline bool
vayu_awdl_f47_dwell_chan_permitted(uint8_t ch, bool allow_149, bool allow_44)
{
	if (ch == VAYU_AWDL_F47_CHAN_149) {
		return allow_149;
	}
	if (ch == VAYU_AWDL_F47_CHAN_44) {
		return allow_44;
	}
	return ch == VAYU_AWDL_F47_CHAN_6;
}

/*
 * Decide whether to launch a brief passive off-channel dwell scan right now.
 * Strictly guards en0 STA health:
 *   - Never runs during STA join/auth/assoc, active iOS scan, SoftAP active, display off,
 *     or while STA has consecutive TX failures.
 *   - While en0 STA is associated (sta_chan != 0), scans AT MOST 1 channel per dwell
 *     (<= 80 ms total off-channel time, < 1 AP beacon period of 102.4 ms!).
 *   - While en0 STA is idle (sta_chan == 0), may scan up to 3 permitted social channels
 *     ([5745, 5220, 2437]) in one burst.
 *   - Includes stuck-scan watchdog + exponential backoff up to 10 s.
 */
static inline bool
vayu_awdl_f47_dwell_should_start(struct vayu_awdl_f47_dwell_sched *ds,
    uint64_t now_ms,
    uint8_t sta_chan,
    bool sta_joining,
    bool scan_busy,
    bool ap_up,
    bool display_off,
    uint32_t sta_tx_consec_fail,
    uint8_t primary_social_chan,
    bool allow_149,
    bool allow_44,
    uint16_t freqs_out[VAYU_AWDL_F47_DWELL_MAX_CHANS],
    uint32_t *nfreqs_out)
{
	uint32_t n = 0U;
	uint32_t wait_ms;

	if (nfreqs_out != NULL) {
		*nfreqs_out = 0U;
	}
	if (ds == NULL || freqs_out == NULL || nfreqs_out == NULL) {
		return false;
	}
	if (!ds->enabled || ds->dwell_ms == 0U) {
		return false;
	}
	/* Watchdog for a lost SCAN_EV_COMPLETED so scheduler can never wedge */
	if (ds->in_flight) {
		uint32_t max_busy = ds->dwell_ms * (ds->req_nfreqs != 0U ? ds->req_nfreqs : 1U) +
		    VAYU_AWDL_F47_DWELL_STUCK_GUARD_MS;
		if (now_ms >= ds->start_ms && (now_ms - ds->start_ms) > (uint64_t)max_busy) {
			ds->in_flight = false;
			ds->foreign_active = false;
			ds->foreign_freq = 0U;
			ds->last_done_ms = now_ms;
			ds->dwells_timeout++;
			ds->backoff_ms = ds->backoff_ms * 2U;
			if (ds->backoff_ms > VAYU_AWDL_F47_DWELL_MAX_BACKOFF_MS) {
				ds->backoff_ms = VAYU_AWDL_F47_DWELL_MAX_BACKOFF_MS;
			}
		} else {
			return false;
		}
	}
	/* Hard safety guards protecting en0 STA, iOS Wi-Fi scan, SoftAP, and display sleep */
	if (sta_joining || scan_busy || ap_up || display_off || sta_tx_consec_fail != 0U) {
		return false;
	}
	/* If STA is already on the primary social channel and user didn't pin another, zero off-chan! */
	if (sta_chan != 0U && ds->pinned_chan == 0U && sta_chan == primary_social_chan) {
		return false;
	}
	wait_ms = ds->backoff_ms > ds->interval_ms ? ds->backoff_ms : ds->interval_ms;
	if (ds->last_done_ms != 0U && now_ms >= ds->last_done_ms &&
	    (now_ms - ds->last_done_ms) < (uint64_t)wait_ms) {
		return false;
	}

	if (ds->pinned_chan != 0U) {
		if (ds->pinned_chan == sta_chan) {
			return false;   /* already on pinned channel */
		}
		if (vayu_awdl_f47_dwell_chan_permitted(ds->pinned_chan, allow_149, allow_44)) {
			freqs_out[n++] = vayu_awdl_f47_chan_to_freq(ds->pinned_chan);
		}
	} else if (sta_chan != 0U) {
		/*
		 * STA associated: strictly 1 channel per dwell!
		 * 4-slot weighted cycle: [primary, primary, alt_5g, ch6] so primary social
		 * channel (e.g. ch 149) gets 50% of windows, alt 5 GHz (ch 44) 25%, ch 6 25%.
		 */
		uint8_t alt5 = (primary_social_chan == VAYU_AWDL_F47_CHAN_149) ?
		    VAYU_AWDL_F47_CHAN_44 : VAYU_AWDL_F47_CHAN_149;
		uint8_t seq[4];
		seq[0] = primary_social_chan;
		seq[1] = primary_social_chan;
		seq[2] = alt5;
		seq[3] = VAYU_AWDL_F47_CHAN_6;

		for (uint32_t k = 0U; k < 4U; k++) {
			uint8_t cand = seq[(ds->cycle_idx + k) & 3U];
			if (cand != sta_chan &&
			    vayu_awdl_f47_dwell_chan_permitted(cand, allow_149, allow_44)) {
				freqs_out[n++] = vayu_awdl_f47_chan_to_freq(cand);
				ds->cycle_idx = (ds->cycle_idx + k + 1U) & 3U;
				break;
			}
		}
	} else {
		/* STA idle: burst up to 3 permitted social channels (primary first) */
		uint8_t order[3];
		if (primary_social_chan == VAYU_AWDL_F47_CHAN_44) {
			order[0] = VAYU_AWDL_F47_CHAN_44;
			order[1] = VAYU_AWDL_F47_CHAN_149;
			order[2] = VAYU_AWDL_F47_CHAN_6;
		} else if (primary_social_chan == VAYU_AWDL_F47_CHAN_6) {
			order[0] = VAYU_AWDL_F47_CHAN_6;
			order[1] = VAYU_AWDL_F47_CHAN_149;
			order[2] = VAYU_AWDL_F47_CHAN_44;
		} else {
			order[0] = VAYU_AWDL_F47_CHAN_149;
			order[1] = VAYU_AWDL_F47_CHAN_44;
			order[2] = VAYU_AWDL_F47_CHAN_6;
		}
		for (uint32_t k = 0U; k < 3U && n < VAYU_AWDL_F47_DWELL_MAX_CHANS; k++) {
			if (vayu_awdl_f47_dwell_chan_permitted(order[k], allow_149, allow_44)) {
				freqs_out[n++] = vayu_awdl_f47_chan_to_freq(order[k]);
			}
		}
	}

	if (n == 0U) {
		return false;
	}
	ds->in_flight = true;
	ds->foreign_active = false;
	ds->foreign_freq = 0U;
	ds->req_nfreqs = n;
	for (uint32_t i = 0U; i < n; i++) {
		ds->req_freqs[i] = freqs_out[i];
	}
	ds->start_ms = now_ms;
	ds->tx_sent_in_dwell = 0U;
	ds->dwells_req++;
	*nfreqs_out = n;
	return true;
}

static inline void
vayu_awdl_f47_dwell_abort_send_fail(struct vayu_awdl_f47_dwell_sched *ds, uint64_t now_ms)
{
	if (ds == NULL) {
		return;
	}
	ds->in_flight = false;
	ds->foreign_active = false;
	ds->foreign_freq = 0U;
	ds->last_done_ms = now_ms;
	ds->dwells_fail++;
	ds->backoff_ms = ds->backoff_ms * 2U;
	if (ds->backoff_ms > VAYU_AWDL_F47_DWELL_MAX_BACKOFF_MS) {
		ds->backoff_ms = VAYU_AWDL_F47_DWELL_MAX_BACKOFF_MS;
	}
}

/*
 * Handle a WMI_SCAN_EVENT (0x3001) for scan_id == VAYU_AWDL_F47_SCAN_ID (0xa047).
 * Returns true if the event belonged to AWDL (consumed), false if it belongs to iOS scan (0xa001).
 * Sets *tx_freq_out to the tuned foreign frequency (> 0) when WCN3990 enters FOREIGN_CHANNEL
 * for the first time in this dwell so the caller (on the STA poll thread) can transmit an
 * on-channel AWDL PSF/MIF Action frame.
 */
static inline bool
vayu_awdl_f47_dwell_on_scan_event(struct vayu_awdl_f47_dwell_sched *ds,
    uint32_t ev, uint32_t reason, uint32_t freq, uint32_t scan_id,
    uint64_t now_ms, uint16_t *tx_freq_out)
{
	if (tx_freq_out != NULL) {
		*tx_freq_out = 0U;
	}
	if (ds == NULL || scan_id != VAYU_AWDL_F47_SCAN_ID) {
		return false;
	}
	if (ev == VAYU_AWDL_F47_SCAN_EV_FOREIGN) {
		ds->foreign_active = true;
		ds->foreign_freq = (uint16_t)freq;
		ds->foreign_hits++;
		if (ds->tx_sent_in_dwell == 0U && freq >= 2412U && freq <= 5885U) {
			ds->tx_sent_in_dwell++;
			ds->offchan_tx_triggers++;
			if (tx_freq_out != NULL) {
				*tx_freq_out = (uint16_t)freq;
			}
		}
		return true;
	}
	if (ev == VAYU_AWDL_F47_SCAN_EV_FOREIGN_EXIT || ev == VAYU_AWDL_F47_SCAN_EV_BSS_CHANNEL) {
		ds->foreign_active = false;
		ds->foreign_freq = 0U;
		return true;
	}
	if (ev == VAYU_AWDL_F47_SCAN_EV_COMPLETED ||
	    ev == VAYU_AWDL_F47_SCAN_EV_START_FAILED ||
	    ev == VAYU_AWDL_F47_SCAN_EV_DEQUEUED ||
	    ev == VAYU_AWDL_F47_SCAN_EV_PREEMPTED) {
		ds->in_flight = false;
		ds->foreign_active = false;
		ds->foreign_freq = 0U;
		ds->last_done_ms = now_ms;
		if (ev == VAYU_AWDL_F47_SCAN_EV_COMPLETED && reason == 0U) {
			ds->dwells_ok++;
			ds->backoff_ms = ds->interval_ms;
		} else {
			ds->dwells_fail++;
			ds->backoff_ms = ds->backoff_ms * 2U;
			if (ds->backoff_ms > VAYU_AWDL_F47_DWELL_MAX_BACKOFF_MS) {
				ds->backoff_ms = VAYU_AWDL_F47_DWELL_MAX_BACKOFF_MS;
			}
		}
		return true;
	}
	return true;
}

/*
 * Build a WCN3990 WMI_START_SCAN_CMDID (0x3001) passive dwell command for AWDL discovery.
 * Wire layout matches vayu_wifi_scan.c scan_start_send() (ath10k wmi-tlv.c) byte-for-byte,
 * using isolated scan_id = 0xa047, passive dwell = dwell_ms (20..80 ms), low priority,
 * short rest window, and broadcast BSSID filter.
 * Returns total message length in bytes, or 0 on error.
 */
static inline uint32_t
vayu_awdl_f47_build_dwell_scan_cmd(uint8_t *buf, uint32_t cap,
    uint32_t vdev_id, const uint16_t *freqs, uint32_t nfreqs, uint32_t dwell_ms)
{
	uint8_t *p, *c;
	uint32_t i, need, max_scan_ms;

	if (buf == NULL || freqs == NULL || nfreqs == 0U ||
	    nfreqs > VAYU_AWDL_F47_DWELL_MAX_CHANS || dwell_ms == 0U) {
		return 0U;
	}
	need = 4U + 4U + 100U + 4U + nfreqs * 4U + 4U + 4U + 8U + 4U;
	if (cap < need) {
		return 0U;
	}
	memset(buf, 0, need);
	max_scan_ms = dwell_ms * nfreqs + 300U;

	(void)vayu_awdl_f47_put32(buf, VAYU_AWDL_F47_WMI_CMD_START_SCAN);
	c = vayu_awdl_f47_put_tlv(buf + 4U, VAYU_AWDL_F47_TAG_START_SCAN_CMD, 100U);
	c = vayu_awdl_f47_put32(c, VAYU_AWDL_F47_SCAN_ID);
	c = vayu_awdl_f47_put32(c, VAYU_AWDL_F47_SCAN_REQ_ID);
	c = vayu_awdl_f47_put32(c, vdev_id);
	c = vayu_awdl_f47_put32(c, 1U);         /* priority low (never preempts STA) */
	c = vayu_awdl_f47_put32(c,
	    VAYU_AWDL_F47_SCAN_EV_STARTED | VAYU_AWDL_F47_SCAN_EV_COMPLETED |
	    VAYU_AWDL_F47_SCAN_EV_BSS_CHANNEL | VAYU_AWDL_F47_SCAN_EV_FOREIGN |
	    VAYU_AWDL_F47_SCAN_EV_FOREIGN_EXIT | VAYU_AWDL_F47_SCAN_EV_DEQUEUED);
	c = vayu_awdl_f47_put32(c, dwell_ms);   /* dwell_time_active */
	c = vayu_awdl_f47_put32(c, dwell_ms);   /* dwell_time_passive */
	c = vayu_awdl_f47_put32(c, 50U);        /* min_rest_time */
	c = vayu_awdl_f47_put32(c, 100U);       /* max_rest_time */
	c = vayu_awdl_f47_put32(c, 0U);         /* repeat_probe_time */
	c = vayu_awdl_f47_put32(c, 0U);         /* probe_spacing_time */
	c = vayu_awdl_f47_put32(c, 0U);         /* idle_time */
	c = vayu_awdl_f47_put32(c, max_scan_ms);
	c = vayu_awdl_f47_put32(c, 5U);         /* probe_delay */
	c = vayu_awdl_f47_put32(c,
	    (VAYU_AWDL_F47_SCAN_PASSIVE | VAYU_AWDL_F47_SCAN_CHAN_STAT) ^
	    VAYU_AWDL_F47_SCAN_FILTER_PROBE_REQ);
	c = vayu_awdl_f47_put32(c, 0U);         /* burst_duration */
	c = vayu_awdl_f47_put32(c, nfreqs);     /* num_chan */
	c = vayu_awdl_f47_put32(c, 1U);         /* num_bssid */
	c = vayu_awdl_f47_put32(c, 0U);         /* num_ssids (passive, no probe req) */
	c = vayu_awdl_f47_put32(c, 0U);         /* ie_len */
	c = vayu_awdl_f47_put32(c, 0U);         /* n_probes (passive) */
	p = c + 16U;                            /* mac_addr (8) + mac_mask (8): zero */

	c = vayu_awdl_f47_put_tlv(p, VAYU_AWDL_F47_TAG_ARRAY_UINT32, (uint16_t)(nfreqs * 4U));
	for (i = 0U; i < nfreqs; i++) {
		c = vayu_awdl_f47_put32(c, freqs[i]);
	}
	p = vayu_awdl_f47_put_tlv(c, VAYU_AWDL_F47_TAG_ARRAY_FIXED_STRUCT, 0U);   /* ssids */
	c = vayu_awdl_f47_put_tlv(p, VAYU_AWDL_F47_TAG_ARRAY_FIXED_STRUCT, 8U);   /* bssids */
	for (i = 0U; i < 6U; i++) {
		c[i] = 0xffU;                   /* broadcast BSSID filter */
	}
	p = vayu_awdl_f47_put_tlv(c + 8U, VAYU_AWDL_F47_TAG_ARRAY_BYTE, 0U);      /* ie */
	return (uint32_t)(p - buf);
}

#endif /* _SYS_VAYU_AWDL_F47_LOGIC_H_ */
