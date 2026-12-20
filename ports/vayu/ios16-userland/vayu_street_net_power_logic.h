/*
 * vayu_street_net_power_logic.h — Pure C11 state machines for HakiOS iOS 16.5 (vayu / SM8150)
 * Round f41-04: Street Wi-Fi Link-Loss, Cellular Failover, Voice/CSFB, and Street Power Budget.
 *
 * Freestanding / XNU kernel / Objective-C userland / host test safe:
 *   - zero dynamic allocations, zero external I/O, zero secrets logged.
 *   - every new behavior is strictly opt-in (default OFF = 0) behind:
 *       vayu_wifi_linkloss=1
 *       vayu_cell_failover=1
 *       vayu_voice_f41=1
 *       vayu_i16_power_save=1
 */
#ifndef _VAYU_STREET_NET_POWER_LOGIC_H_
#define _VAYU_STREET_NET_POWER_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 0. Common Opt-In Boot-Arg Resolution (strict default OFF = 0, =0 wins)
 * ============================================================================ */

static inline uint32_t
vayu_f41_resolve_flag(uint32_t umbrella_on, bool has_explicit, uint32_t explicit_val)
{
	if (has_explicit) {
		return explicit_val != 0U ? 1U : 0U;
	}
	return umbrella_on != 0U ? 1U : 0U;
}

static inline uint32_t
vayu_f41_resolve_u32(uint32_t base_val, uint32_t gate_on, uint32_t gate_val,
    bool has_explicit, uint32_t explicit_val)
{
	if (has_explicit) {
		return explicit_val;
	}
	return gate_on != 0U ? gate_val : base_val;
}

/* ============================================================================
 * 1. Wi-Fi Link-Loss / Beacon-Miss State Machine (vayu_wifi_linkloss=1)
 * ============================================================================ */

#define VAYU_F41_WMI_EV_VDEV_STOPPED         0x5002U
#define VAYU_F41_WMI_EV_PEER_STA_KICKOUT     0x6001U
#define VAYU_F41_WMI_EV_ROAM                 0xb001U

/* ath10k wmi-tlv.h enum wmi_roam_reason */
#define VAYU_F41_ROAM_REASON_BMISS           1U
#define VAYU_F41_ROAM_REASON_BEACON_MISS     2U
#define VAYU_F41_ROAM_REASON_LOW_RSSI        3U
#define VAYU_F41_ROAM_REASON_SUITABLE_AP     4U
#define VAYU_F41_ROAM_REASON_DEAUTH          5U
#define VAYU_F41_ROAM_REASON_HO_FAILED       6U

/* WMI-TLV VDEV_SET_PARAM (0x5008) / TAG 0x5f for WCN3990 BMISS thresholds */
#define VAYU_F41_WMI_CMD_VDEV_SET_PARAM      0x5008U
#define VAYU_F41_WMI_TAG_VDEV_SET_PARAM      0x5fU
#define VAYU_F41_WMI_VDEV_SET_PARAM_LEN      20U  /* 4 cmd + 4 tlv hdr + 12 payload */
/* ath10k wmi-tlv.h enum wmi_tlv_vdev_param */
#define VAYU_F41_VDEV_PARAM_BMISS_FIRST_BCNT 0x2cU
#define VAYU_F41_VDEV_PARAM_BMISS_FINAL_BCNT 0x2dU

#define VAYU_F41_WIFI_TX_FAIL_THRESH         8U
#define VAYU_F41_WIFI_TX_FAIL_SILENCE_MS     3000ULL
#define VAYU_F41_WIFI_SILENCE_MIN_MS         8000U
#define VAYU_F41_WIFI_SILENCE_MAX_MS         20000U
#define VAYU_F41_WIFI_UNPROVEN_CAP_MS        24000U
#define VAYU_F41_WIFI_BMISS_FIRST_DEFAULT    10U  /* ~1.0 s at 100 TU */
#define VAYU_F41_WIFI_BMISS_FINAL_DEFAULT    25U  /* ~2.5 s at 100 TU */

/*
 * Returns true ONLY for 802.11 unicast STA data frames (vdev 0, ToDS=1, FromDS=0,
 * Addr3 destination MAC bit 0 == 0).
 * Multicast/broadcast frames (ARP ff:ff:..., mDNS 01:00:5e:..., IPv6 ND 33:33:...)
 * MUST NOT reset tx_consec_fail or refresh rc.last_ms because WCN3990 firmware
 * completes them with HTT status=0 even when out of AP range.
 */
static inline bool
vayu_f41_tx_is_sta_unicast(uint32_t vdev, const uint8_t *frame, uint32_t len)
{
	uint8_t ds;

	if (vdev != 0U || frame == NULL || len < 24U) {
		return false;
	}
	/* 802.11 Frame Control byte 0: type bits [3:2] == 2 (Data = 0x08) */
	if ((frame[0] & 0x0cU) != 0x08U) {
		return false;
	}
	/* Frame Control byte 1: ToDS (bit 0) = 1, FromDS (bit 1) = 0 */
	ds = frame[1] & 0x03U;
	if (ds != 0x01U) {
		return false;
	}
	/* In ToDS=1/FromDS=0 frames: Addr1=BSSID (f+4), Addr2=SA (f+10), Addr3=DA (f+16).
	 * Group/broadcast bit is bit 0 of first octet of Addr3 (and Addr1 must be unicast). */
	if ((frame[4] & 0x01U) != 0U) {
		return false;
	}
	if ((frame[16] & 0x01U) != 0U) {
		return false;
	}
	return true;
}

static inline bool
vayu_f41_mac_eq(const uint8_t a[6], const uint8_t b[6])
{
	if (a == NULL || b == NULL) {
		return false;
	}
	return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] &&
	       a[3] == b[3] && a[4] == b[4] && a[5] == b[5];
}

/*
 * Filters WMI disconnect events strictly to STA vdev 0 / associated AP BSSID.
 * Returns true if the event means STA vdev 0 lost its AP link.
 */
static inline bool
vayu_f41_wmi_event_is_sta_disconnect(uint32_t event_id, uint32_t vdev_id, uint32_t reason,
    const uint8_t *peer_mac, const uint8_t sta_bssid[6], uint32_t *out_reason)
{
	if (out_reason != NULL) {
		*out_reason = 0U;
	}
	switch (event_id) {
	case VAYU_F41_WMI_EV_VDEV_STOPPED:
		if (vdev_id != 0U) {
			return false; /* Do not let ap1 (vdev 1) stop kill STA en0 */
		}
		if (out_reason != NULL) {
			*out_reason = 3U;
		}
		return true;

	case VAYU_F41_WMI_EV_PEER_STA_KICKOUT:
		/* Only kickout matching STA's associated BSSID (if provided) */
		if (peer_mac != NULL && sta_bssid != NULL && !vayu_f41_mac_eq(peer_mac, sta_bssid)) {
			return false;
		}
		if (out_reason != NULL) {
			*out_reason = 4U;
		}
		return true;

	case VAYU_F41_WMI_EV_ROAM:
		if (vdev_id != 0U) {
			return false;
		}
		if (reason == VAYU_F41_ROAM_REASON_BMISS ||
		    reason == VAYU_F41_ROAM_REASON_BEACON_MISS ||
		    reason == VAYU_F41_ROAM_REASON_DEAUTH ||
		    reason == VAYU_F41_ROAM_REASON_HO_FAILED) {
			if (out_reason != NULL) {
				*out_reason = 4U;
			}
			return true;
		}
		return false;

	default:
		return false;
	}
}

/*
 * Builds a 20-byte WMI-TLV VDEV_SET_PARAM command (little-endian).
 * Returns 20 on success, 0 if buffer is too small or NULL.
 */
static inline uint32_t
vayu_f41_wifi_build_vdev_set_param(uint8_t *buf, uint32_t cap,
    uint32_t vdev_id, uint32_t param_id, uint32_t param_val)
{
	if (buf == NULL || cap < VAYU_F41_WMI_VDEV_SET_PARAM_LEN) {
		return 0U;
	}
	/* WMI command header (4 B): CMD_VDEV_SET_PARAM = 0x5008 */
	buf[0] = (uint8_t)(VAYU_F41_WMI_CMD_VDEV_SET_PARAM & 0xffU);
	buf[1] = (uint8_t)((VAYU_F41_WMI_CMD_VDEV_SET_PARAM >> 8) & 0xffU);
	buf[2] = (uint8_t)((VAYU_F41_WMI_CMD_VDEV_SET_PARAM >> 16) & 0xffU);
	buf[3] = (uint8_t)((VAYU_F41_WMI_CMD_VDEV_SET_PARAM >> 24) & 0xffU);
	/* TLV header (4 B): length=12 (u16 LE), tag=0x5f (u16 LE) */
	buf[4] = 12U;
	buf[5] = 0U;
	buf[6] = (uint8_t)(VAYU_F41_WMI_TAG_VDEV_SET_PARAM & 0xffU);
	buf[7] = (uint8_t)((VAYU_F41_WMI_TAG_VDEV_SET_PARAM >> 8) & 0xffU);
	/* Payload (12 B): vdev_id, param_id, param_val (u32 LE each) */
	buf[8]  = (uint8_t)(vdev_id & 0xffU);
	buf[9]  = (uint8_t)((vdev_id >> 8) & 0xffU);
	buf[10] = (uint8_t)((vdev_id >> 16) & 0xffU);
	buf[11] = (uint8_t)((vdev_id >> 24) & 0xffU);
	buf[12] = (uint8_t)(param_id & 0xffU);
	buf[13] = (uint8_t)((param_id >> 8) & 0xffU);
	buf[14] = (uint8_t)((param_id >> 16) & 0xffU);
	buf[15] = (uint8_t)((param_id >> 24) & 0xffU);
	buf[16] = (uint8_t)(param_val & 0xffU);
	buf[17] = (uint8_t)((param_val >> 8) & 0xffU);
	buf[18] = (uint8_t)((param_val >> 16) & 0xffU);
	buf[19] = (uint8_t)((param_val >> 24) & 0xffU);
	return VAYU_F41_WMI_VDEV_SET_PARAM_LEN;
}

enum vayu_f41_wifi_loss_cause {
	VAYU_F41_WIFI_LOSS_NONE = 0,
	VAYU_F41_WIFI_LOSS_AP_LEFT = 1,
	VAYU_F41_WIFI_LOSS_TX_FAIL = 2,
	VAYU_F41_WIFI_LOSS_SILENCE = 3,
};

struct vayu_f41_wifi_link_actions {
	enum vayu_f41_wifi_loss_cause cause;
	bool drop_link;
	bool clear_iff_running;
	bool emit_kev_dl_link_off;
	bool flush_en0_route_and_ip;
	bool emit_a80211_link_lost;
	bool reassert_cell_default;
};

static inline uint32_t
vayu_f41_wifi_silence_limit_ms(uint32_t bintval_tu, bool proven)
{
	uint32_t tu = bintval_tu != 0U ? bintval_tu : 100U;
	uint32_t ms = (tu * 1024U) / 1000U * 5U;

	if (ms < VAYU_F41_WIFI_SILENCE_MIN_MS) {
		ms = VAYU_F41_WIFI_SILENCE_MIN_MS;
	}
	if (ms > VAYU_F41_WIFI_SILENCE_MAX_MS) {
		ms = VAYU_F41_WIFI_SILENCE_MAX_MS;
	}
	if (!proven) {
		uint32_t unproven = ms * 3U;
		return unproven > VAYU_F41_WIFI_UNPROVEN_CAP_MS ? VAYU_F41_WIFI_UNPROVEN_CAP_MS : unproven;
	}
	return ms;
}

static inline struct vayu_f41_wifi_link_actions
vayu_f41_wifi_link_eval(bool linkloss_en, bool linked, bool ap_left,
    uint32_t unicast_tx_consec_fail, uint64_t now_ms, uint64_t last_unicast_heard_ms,
    uint32_t bintval_tu, bool proven)
{
	struct vayu_f41_wifi_link_actions act = { 0 };
	uint64_t elapsed;
	uint32_t limit_ms;

	if (!linked) {
		return act;
	}
	elapsed = (now_ms >= last_unicast_heard_ms) ? (now_ms - last_unicast_heard_ms) : 0ULL;
	if (ap_left) {
		act.cause = VAYU_F41_WIFI_LOSS_AP_LEFT;
	} else if (linkloss_en && unicast_tx_consec_fail >= VAYU_F41_WIFI_TX_FAIL_THRESH &&
	    elapsed >= VAYU_F41_WIFI_TX_FAIL_SILENCE_MS) {
		act.cause = VAYU_F41_WIFI_LOSS_TX_FAIL;
	} else if (linkloss_en) {
		limit_ms = vayu_f41_wifi_silence_limit_ms(bintval_tu, proven);
		if (elapsed >= (uint64_t)limit_ms) {
			act.cause = VAYU_F41_WIFI_LOSS_SILENCE;
		}
	}

	if (act.cause != VAYU_F41_WIFI_LOSS_NONE) {
		act.drop_link = true;
		act.emit_kev_dl_link_off = true;
		if (linkloss_en) {
			act.clear_iff_running = true;
			act.flush_en0_route_and_ip = true;
			act.emit_a80211_link_lost = true;
			act.reassert_cell_default = true;
		}
	}
	return act;
}

/*
 * Computes whether IFF_RUNNING should be set on a hakios.net.c interface.
 * When linkloss_en=1, IFF_RUNNING requires BOTH IFF_UP and physical link_up.
 */
static inline bool
vayu_f41_ifnet_should_run(bool linkloss_en, bool iff_up, bool link_up)
{
	if (!linkloss_en) {
		return iff_up;
	}
	return iff_up && link_up;
}

/* ============================================================================
 * 2. Cellular <-> Wi-Fi Route & DNS Failover FSM (vayu_cell_failover=1)
 * ============================================================================ */

enum vayu_f41_prim_if {
	VAYU_F41_PRIM_NONE = 0,
	VAYU_F41_PRIM_EN0  = 1,
	VAYU_F41_PRIM_EN2  = 2,
	VAYU_F41_PRIM_PDP  = 3,
	VAYU_F41_PRIM_OTHER = 4,
};

enum vayu_f41_rank {
	VAYU_F41_RANK_LAST    = 0,
	VAYU_F41_RANK_DEFAULT = 1,
	VAYU_F41_RANK_FIRST   = 2,
};

struct vayu_f41_failover_decision {
	enum vayu_f41_rank target_rank;
	bool force_republish;
	bool use_fallback_dns;
	bool stale_private_dns_detected;
};

/* Host-order IPv4 check for RFC1918 + link-local 169.254/16 (stale Wi-Fi router DNS). */
static inline bool
vayu_f41_ipv4_is_private(uint32_t ip_host)
{
	uint32_t a = (ip_host >> 24) & 0xffU;
	uint32_t b = (ip_host >> 16) & 0xffU;

	if (a == 10U) {
		return true; /* 10.0.0.0/8 */
	}
	if (a == 172U && b >= 16U && b <= 31U) {
		return true; /* 172.16.0.0/12 */
	}
	if (a == 192U && b == 168U) {
		return true; /* 192.168.0.0/16 */
	}
	if (a == 169U && b == 254U) {
		return true; /* 169.254.0.0/16 */
	}
	if (a == 127U || a == 0U) {
		return true;
	}
	return false;
}

/* Parse dotted-quad IPv4 into host-order uint32_t; returns false on malformed input. */
static inline bool
vayu_f41_parse_ipv4_host(const char *s, uint32_t *out_host)
{
	uint32_t parts[4] = { 0, 0, 0, 0 };
	uint32_t idx = 0, digits = 0;

	if (s == NULL || *s == '\0') {
		return false;
	}
	for (; *s != '\0'; s++) {
		if (*s >= '0' && *s <= '9') {
			parts[idx] = parts[idx] * 10U + (uint32_t)(*s - '0');
			if (parts[idx] > 255U) {
				return false;
			}
			digits++;
		} else if (*s == '.') {
			if (digits == 0U || idx >= 3U) {
				return false;
			}
			idx++;
			digits = 0U;
		} else {
			return false;
		}
	}
	if (idx != 3U || digits == 0U) {
		return false;
	}
	if (out_host != NULL) {
		*out_host = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
	}
	return true;
}

/*
 * Kernel route eviction check in vayu_cell_net.c when reasserting 0.0.0.0/0 for pdp_ip0.
 * Never evicts an actively linked Wi-Fi en0 route; DOES evict a stale en0 route when
 * Wi-Fi is down, or a stale en2 USB route when vayu_en2_isolate=1.
 */
static inline bool
vayu_f41_cell_should_evict_default(bool failover_en, bool rt_is_pdp,
    bool rt_is_en0, bool rt_is_en2, bool wifi_linked, bool en2_isolated)
{
	if (rt_is_pdp) {
		return true;
	}
	if (!failover_en) {
		return false;
	}
	if (rt_is_en0 && !wifi_linked) {
		return true;
	}
	if (rt_is_en2 && en2_isolated) {
		return true;
	}
	return false;
}

/*
 * Userland configd (net_test.m) failover evaluator for pdp_ip0.
 */
static inline struct vayu_f41_failover_decision
vayu_f41_cell_failover_eval(bool failover_en, enum vayu_f41_rank cur_rank,
    enum vayu_f41_prim_if cur_primary, bool en0_link_active, bool en0_has_ip,
    bool wifi_sta_linked, uint32_t global_dns_count, bool global_dns_all_private,
    uint32_t cell_dns_count)
{
	struct vayu_f41_failover_decision d;
	bool en0_healthy;

	d.target_rank = cur_rank;
	d.force_republish = false;
	d.use_fallback_dns = (cell_dns_count == 0U);
	d.stale_private_dns_detected = false;

	en0_healthy = failover_en
	    ? (en0_link_active && en0_has_ip && wifi_sta_linked)
	    : (en0_link_active && en0_has_ip);

	if (!en0_healthy) {
		enum vayu_f41_rank want = failover_en ? VAYU_F41_RANK_FIRST : VAYU_F41_RANK_DEFAULT;
		if (cur_rank != want || cur_primary != VAYU_F41_PRIM_PDP) {
			d.target_rank = want;
			d.force_republish = true;
		}
		if (failover_en && (global_dns_count == 0U || global_dns_all_private)) {
			d.stale_private_dns_detected = (global_dns_count > 0U && global_dns_all_private);
			d.force_republish = true;
		}
	} else {
		if (cur_rank != VAYU_F41_RANK_LAST) {
			d.target_rank = VAYU_F41_RANK_LAST;
			d.force_republish = true;
		}
	}
	return d;
}

/* ============================================================================
 * 3. QMI Voice Call & CSFB State Machine (vayu_voice_f41=1)
 * ============================================================================ */

#define VAYU_F41_VOICE_REPLY_BASE_MS         5000U
#define VAYU_F41_VOICE_DIAL_CSFB_MS          15000U
#define VAYU_F41_VOICE_DIAL_GRACE_MS         12000U

/* Match bsd/sys/vayu_voice.h state/type/mode constants */
#define VAYU_F41_VC_STATE_ORIGINATION        1U
#define VAYU_F41_VC_STATE_INCOMING           2U
#define VAYU_F41_VC_STATE_CONVERSATION       3U
#define VAYU_F41_VC_STATE_CC_IN_PROGRESS     4U
#define VAYU_F41_VC_STATE_ALERTING           5U
#define VAYU_F41_VC_STATE_HOLD               6U
#define VAYU_F41_VC_STATE_WAITING            7U
#define VAYU_F41_VC_STATE_DISCONNECTING      8U
#define VAYU_F41_VC_STATE_END                9U
#define VAYU_F41_VC_STATE_SETUP              10U

#define VAYU_F41_VC_TYPE_VOICE               0x00U
#define VAYU_F41_VC_TYPE_VOICE_IP            0x02U

#define VAYU_F41_VC_MODE_GSM                 0x02U
#define VAYU_F41_VC_MODE_UMTS                0x03U
#define VAYU_F41_VC_MODE_LTE                 0x04U

static inline uint32_t
vayu_f41_voice_dial_timeout_ms(bool voice_f41)
{
	return voice_f41 ? VAYU_F41_VOICE_DIAL_CSFB_MS : VAYU_F41_VOICE_REPLY_BASE_MS;
}

/*
 * Selects q6voice audio path (2 = VoLTE "default volte voice", 3 = CS "default modem voice").
 * During CSFB origination on LTE (call_type_arg == 1 / CS voice), modem initially reports
 * mode=LTE before falling back to UMTS/GSM; starting q6voice in CS mode (3) avoids a
 * 2-5 s failed VoLTE session bring-up unless call_type is explicitly VOICE_IP.
 */
static inline uint32_t
vayu_f41_voice_select_audio_path(bool voice_f41, uint8_t call_state, uint8_t call_mode,
    uint8_t call_type, uint32_t call_type_arg)
{
	if (call_type == VAYU_F41_VC_TYPE_VOICE_IP) {
		return 2U;
	}
	if (voice_f41 && call_type_arg == 1U) {
		/* Explicit CS dial (vayu_call_type=1): always use CS path 3 unless VOICE_IP */
		return 3U;
	}
	if (voice_f41 && call_mode == VAYU_F41_VC_MODE_LTE &&
	    call_state != VAYU_F41_VC_STATE_CONVERSATION &&
	    call_type == VAYU_F41_VC_TYPE_VOICE) {
		return 3U;
	}
	return (call_mode == VAYU_F41_VC_MODE_LTE) ? 2U : 3U;
}

/*
 * Fixes P0 race in apphangd.m voice_poll_start():
 * Returns true ONLY when it is genuinely safe to end the UI call on record.calls == 0.
 * During outgoing DIALING, allows up to grace_ms (12000 ms) for QMI DIAL_CALL + CSFB
 * unless explicit_dial_err is true.
 */
static inline bool
vayu_f41_voice_poll_should_end_call(bool voice_f41, bool call_up, bool outgoing,
    bool status_is_dialing, uint64_t now_ms, uint64_t dial_started_ms,
    uint32_t record_calls, bool explicit_dial_err)
{
	if (!call_up || record_calls != 0U) {
		return false;
	}
	if (!voice_f41) {
		return true;
	}
	if (explicit_dial_err) {
		return true;
	}
	if (outgoing && status_is_dialing) {
		uint64_t elapsed = (now_ms >= dial_started_ms) ? (now_ms - dial_started_ms) : 0ULL;
		if (elapsed < (uint64_t)VAYU_F41_VOICE_DIAL_GRACE_MS) {
			return false;
		}
	}
	return true;
}

/*
 * CS-detach recovery helper for vayu_cell.c:
 * Resets retry budget on cs_attach_state == 1 (attached) so outdoor handoffs never
 * exhaust the lifetime counter; triggers NAS SSP (CS+PS) when cs_attach_state == 2.
 */
struct vayu_f41_cs_attach_result {
	bool send_nas_ssp;
	bool reset_counter;
};

static inline struct vayu_f41_cs_attach_result
vayu_f41_voice_cs_attach_step(bool enabled, bool registered, uint8_t cs_attach_state,
    uint32_t sent_count, uint32_t max_tries, uint64_t now_ms, uint64_t next_ms)
{
	struct vayu_f41_cs_attach_result r = { false, false };

	if (!enabled || !registered) {
		return r;
	}
	if (cs_attach_state == 1U) {
		if (sent_count > 0U) {
			r.reset_counter = true;
		}
		return r;
	}
	if (cs_attach_state == 2U && sent_count < max_tries && now_ms >= next_ms) {
		r.send_nas_ssp = true;
	}
	return r;
}

/*
 * Dial string sanitizer (fixes ctshimd.m stripping leading '+' on +7... E.164 numbers!).
 * Preserves leading '+' (only at index 0), digits '0'-'9', and if allow_keys, '*' and '#'.
 * Never emits secrets; returns output length (0 if invalid/empty).
 */
static inline size_t
vayu_f41_voice_sanitize_dial(const char *in, char *out, size_t out_cap, bool allow_keys)
{
	size_t w = 0;

	if (in == NULL || out == NULL || out_cap < 2U) {
		if (out != NULL && out_cap > 0U) {
			out[0] = '\0';
		}
		return 0U;
	}
	for (size_t i = 0; in[i] != '\0' && w + 1U < out_cap; i++) {
		char c = in[i];
		if (c >= '0' && c <= '9') {
			out[w++] = c;
		} else if (c == '+' && w == 0U) {
			out[w++] = c;
		} else if (allow_keys && (c == '*' || c == '#')) {
			out[w++] = c;
		}
	}
	out[w] = '\0';
	/* A bare "+" with no digits is invalid */
	if (w == 1U && out[0] == '+') {
		out[0] = '\0';
		return 0U;
	}
	return w;
}

/* ============================================================================
 * 4. Street Power & Thermal Budget (vayu_i16_power_save=1)
 * ============================================================================ */

struct vayu_f41_power_profile {
	/* GPU */
	bool gpu_idle_en;
	uint32_t gpu_idle_ms;
	uint32_t gpu_idle_speed;        /* 1 = 257 MHz */
	uint32_t gpu_poll_sleep_ms;     /* 100 ms screen-on, 1000 ms screen-off idle */
	bool gpu_allow_cold_idle;       /* idle even if gpu_last_submit == 0 after 10 s */
	/* CPU / L3 / DDR */
	bool l3_low_en;                 /* 300 MHz rest row */
	uint32_t ddr_off_vote;          /* 4096 screen-off after 90 s warmup */
	uint32_t touch_boost_pct;       /* 75% vs 100% */
	uint32_t touch_boost_ms;        /* 300 ms vs 1200 ms */
	uint32_t ui_floor;              /* 0 vs 1 */
	/* Display & Touch */
	bool display_off_intf;          /* stop INTF1 on display off */
	uint32_t touch_off_hz;          /* 5 Hz pocket touch scan */
	/* Kernel poll intervals (ms) */
	uint32_t glink_sleep_ms;        /* 1 -> 10 (on) / 25 (off) after 90 s warmup */
	uint32_t ipa_sleep_ms;          /* 2 -> 20 (on) / 50 (off) */
	uint32_t wifi_htc_sleep_ms;     /* 1 -> 20 (on) / 50 (off & unlinked) */
	uint32_t usb_sleep_ms;          /* 5 (VBUS=1) / 200 (VBUS=0) */
	uint32_t nfc_idle_ms;           /* 50 ms */
	/* Radios & Modem */
	bool wifi_ps_en;
	bool wifi_out_save_en;
	bool awdl_pause;
	uint32_t wifi_reconn_wait_ms;   /* backoff 2..30 s on, 180 s screen-off */
	uint32_t voice_poll_idle_s;     /* 60 s when 0 calls */
};

static inline uint32_t
vayu_f41_wifi_reconn_backoff_ms(bool out_save_en, bool display_off, uint32_t tries)
{
	uint32_t ms = 2000U;

	if (out_save_en && display_off) {
		return 180000U;
	}
	if (tries >= 6U) {
		return 30000U;
	}
	for (uint32_t t = tries; t > 1U && ms < 30000U; t--) {
		ms *= 2U;
	}
	return ms > 30000U ? 30000U : ms;
}

static inline struct vayu_f41_power_profile
vayu_f41_power_compute(bool power_save_en, bool display_off, bool wifi_linked,
    bool vbus_present, uint64_t uptime_ms, uint32_t idle_passes, uint32_t reconn_tries)
{
	struct vayu_f41_power_profile p;

	if (!power_save_en) {
		p.gpu_idle_en = false;
		p.gpu_idle_ms = 500U;
		p.gpu_idle_speed = 1U;
		p.gpu_poll_sleep_ms = 100U;
		p.gpu_allow_cold_idle = false;
		p.l3_low_en = false;
		p.ddr_off_vote = 0U;
		p.touch_boost_pct = 100U;
		p.touch_boost_ms = 1200U;
		p.ui_floor = 1U;
		p.display_off_intf = false;
		p.touch_off_hz = 0U;
		p.glink_sleep_ms = 1U;
		p.ipa_sleep_ms = 2U;
		p.wifi_htc_sleep_ms = 1U;
		p.usb_sleep_ms = 5U;
		p.nfc_idle_ms = 2U;
		p.wifi_ps_en = false;
		p.wifi_out_save_en = false;
		p.awdl_pause = false;
		p.wifi_reconn_wait_ms = 30000U;
		p.voice_poll_idle_s = 5U;
		return p;
	}

	p.gpu_idle_en = true;
	p.gpu_idle_ms = 400U;
	p.gpu_idle_speed = 1U;
	p.gpu_poll_sleep_ms = display_off ? 1000U : 100U;
	p.gpu_allow_cold_idle = (uptime_ms >= 10000ULL);
	p.l3_low_en = true;
	p.ddr_off_vote = (uptime_ms >= 90000ULL) ? 4096U : 0U;
	p.touch_boost_pct = 75U;
	p.touch_boost_ms = 300U;
	p.ui_floor = 0U;
	p.display_off_intf = true;
	p.touch_off_hz = 5U;

	/* Adaptive poll intervals with boot warmup safety */
	if (uptime_ms >= 90000ULL && idle_passes >= 100U) {
		p.glink_sleep_ms = display_off ? 25U : 10U;
	} else {
		p.glink_sleep_ms = 1U;
	}
	if (idle_passes >= 25U) {
		p.ipa_sleep_ms = display_off ? 50U : 20U;
	} else {
		p.ipa_sleep_ms = 2U;
	}
	p.wifi_htc_sleep_ms = (display_off && !wifi_linked) ? 50U : 20U;
	p.usb_sleep_ms = vbus_present ? 5U : 200U;
	p.nfc_idle_ms = 50U;

	p.wifi_ps_en = true;
	p.wifi_out_save_en = true;
	p.awdl_pause = display_off;
	p.wifi_reconn_wait_ms = vayu_f41_wifi_reconn_backoff_ms(true, display_off, reconn_tries);
	p.voice_poll_idle_s = 60U;
	return p;
}

/*
 * Computes combined periodic kernel thread wakeups/sec for power budget validation:
 * 2x GLINK (ADSP + MPSS) + IPA + Wi-Fi HTC + USB + NFC + GPU idle thread.
 */
static inline uint32_t
vayu_f41_power_est_wakeups_per_sec(const struct vayu_f41_power_profile *p)
{
	uint32_t w = 0U;

	if (p == NULL) {
		return 0U;
	}
	w += (p->glink_sleep_ms > 0U) ? (2000U / p->glink_sleep_ms) : 2000U;
	w += (p->ipa_sleep_ms > 0U) ? (1000U / p->ipa_sleep_ms) : 500U;
	w += (p->wifi_htc_sleep_ms > 0U) ? (1000U / p->wifi_htc_sleep_ms) : 1000U;
	w += (p->usb_sleep_ms > 0U) ? (1000U / p->usb_sleep_ms) : 200U;
	w += (p->nfc_idle_ms > 0U) ? (1000U / p->nfc_idle_ms) : 500U;
	w += (p->gpu_poll_sleep_ms > 0U) ? (1000U / p->gpu_poll_sleep_ms) : 10U;
	return w;
}

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_STREET_NET_POWER_LOGIC_H_ */
