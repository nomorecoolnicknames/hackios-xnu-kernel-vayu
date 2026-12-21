/*
 * vayu_i27_outdoor_f45_logic.h — Pure C11 freestanding state machines for HakiOS iOS 27
 * (XNU 12377 / POCO X3 Pro, vayu / SM8150) — Track F45-09.
 *
 * Ports the proven f41-04 / f37 outdoor fixes cleanly to vayu-shared behind three
 * strictly opt-in (default OFF = 0) boot-args:
 *   1. vayu_wifi_linkloss=1   (Wi-Fi unicast-only TX slot tracking, IFF_RUNNING sync,
 *                              en0 route/IPv4 flush under dhcp=2, WMI disconnect filtering,
 *                              BMISS vdev params 10/25, silence/TX-fail link loss)
 *   2. vayu_cell27_outdoor=1  (pdp_ip0 stale en0/en2 default-route eviction when en0 is down,
 *                              WDS sub_done reset, WDS 0x0022 DISCONNECTED auto-reconnect,
 *                              DATA_FAILED 10s PSS recovery, voice 15s CSFB dial timeout +
 *                              timeout verify, NAS cs_attach_state == 2 CS+PS re-attach)
 *   3. vayu_i27_power_save=1  (safe opt-in GPU idle 257 MHz / 400 ms / screen-off 1 Hz poll,
 *                              L3 low row 0, USB unplugged 200 ms, Wi-Fi PS + AWDL pause +
 *                              HTC/GLINK/IPA/NFC/voice idle poll backoff, display_off_intf +
 *                              touch_off_hz=5, screen-off cpufreq busy_floor relaxation;
 *                              ZERO PMIC writes)
 *
 * Freestanding / XNU kernel / host C11 ASan+UBSan safe:
 *   - zero libc stdio/stdlib/string dependencies, zero dynamic allocations,
 *     zero mutable globals, zero secrets.
 */
#ifndef _VAYU_I27_OUTDOOR_F45_LOGIC_H_
#define _VAYU_I27_OUTDOOR_F45_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 0. Freestanding Micro-Helpers & Boot-Arg Resolution (default OFF = 0)
 * ============================================================================ */

static inline bool
vayu_f45_out_str_eq(const char *a, const char *b)
{
	size_t i = 0U;

	if (a == NULL || b == NULL) {
		return false;
	}
	while (a[i] != '\0' && b[i] != '\0') {
		if (a[i] != b[i]) {
			return false;
		}
		i++;
	}
	return a[i] == b[i];
}

static inline uint32_t
vayu_f45_resolve_flag(uint32_t umbrella_on, bool has_explicit, uint32_t explicit_val)
{
	if (has_explicit) {
		return explicit_val != 0U ? 1U : 0U;
	}
	return umbrella_on != 0U ? 1U : 0U;
}

static inline uint32_t
vayu_f45_out_resolve_u32(uint32_t base_val, uint32_t gate_on, uint32_t gate_val,
    bool has_explicit, uint32_t explicit_val)
{
	if (has_explicit) {
		return explicit_val;
	}
	return gate_on != 0U ? gate_val : base_val;
}

/* ============================================================================
 * 1. Wi-Fi Link-Loss & Beacon-Miss State Machine (vayu_wifi_linkloss=1)
 * ============================================================================ */

#define VAYU_F45_WMI_EV_VDEV_STOPPED         0x5002U
#define VAYU_F45_WMI_EV_PEER_STA_KICKOUT     0x6001U
#define VAYU_F45_WMI_EV_ROAM                 0xb001U

/* ath10k wmi-tlv.h enum wmi_roam_reason */
#define VAYU_F45_ROAM_REASON_BMISS           1U
#define VAYU_F45_ROAM_REASON_BEACON_MISS     2U
#define VAYU_F45_ROAM_REASON_LOW_RSSI        3U
#define VAYU_F45_ROAM_REASON_SUITABLE_AP     4U
#define VAYU_F45_ROAM_REASON_DEAUTH          5U
#define VAYU_F45_ROAM_REASON_HO_FAILED       6U

/* WMI-TLV VDEV_SET_PARAM (0x5008) / TAG 0x5f for WCN3990 BMISS thresholds */
#define VAYU_F45_WMI_CMD_VDEV_SET_PARAM      0x5008U
#define VAYU_F45_WMI_TAG_VDEV_SET_PARAM      0x5fU
#define VAYU_F45_WMI_VDEV_SET_PARAM_LEN      20U  /* 4 cmd + 4 tlv hdr + 12 payload */
#define VAYU_F45_VDEV_PARAM_BMISS_FIRST_BCNT 0x2cU
#define VAYU_F45_VDEV_PARAM_BMISS_FINAL_BCNT 0x2dU

#define VAYU_F45_WIFI_TX_FAIL_THRESH         8U
#define VAYU_F45_WIFI_TX_FAIL_SILENCE_MS     3000ULL
#define VAYU_F45_WIFI_SILENCE_MIN_MS         8000U
#define VAYU_F45_WIFI_SILENCE_MAX_MS         20000U
#define VAYU_F45_WIFI_UNPROVEN_CAP_MS        24000U
#define VAYU_F45_WIFI_BMISS_FIRST_DEFAULT    10U  /* ~1.0 s at 100 TU */
#define VAYU_F45_WIFI_BMISS_FINAL_DEFAULT    25U  /* ~2.5 s at 100 TU */

/*
 * Returns true ONLY for 802.11 unicast STA data frames (vdev 0, ToDS=1, FromDS=0,
 * unicast Addr1 BSSID, unicast Addr3 DA).
 * Broadcast/multicast frames (ARP ff:ff:..., mDNS 01:00:5e:..., IPv6 ND 33:33:...)
 * MUST NOT reset tx_consec_fail or refresh STA liveness because WCN3990 completes
 * group-addressed TX with HTT status=0 even out of AP range.
 */
static inline bool
vayu_f45_tx_is_sta_unicast(uint32_t vdev, const uint8_t *frame, uint32_t len)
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
	/* ToDS=1/FromDS=0: Addr1=BSSID (f+4), Addr2=SA (f+10), Addr3=DA (f+16). */
	if ((frame[4] & 0x01U) != 0U) {
		return false;
	}
	if ((frame[16] & 0x01U) != 0U) {
		return false;
	}
	return true;
}

static inline bool
vayu_f45_mac_eq(const uint8_t a[6], const uint8_t b[6])
{
	if (a == NULL || b == NULL) {
		return false;
	}
	return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] &&
	       a[3] == b[3] && a[4] == b[4] && a[5] == b[5];
}

/*
 * Filters WMI disconnect events strictly to STA vdev 0 / associated AP BSSID.
 * SoftAP (vdev 1) stop or foreign peer kickout MUST NOT drop STA en0.
 */
static inline bool
vayu_f45_wmi_event_is_sta_disconnect(uint32_t event_id, uint32_t vdev_id, uint32_t reason,
    const uint8_t *peer_mac, const uint8_t sta_bssid[6], uint32_t *out_reason)
{
	if (out_reason != NULL) {
		*out_reason = 0U;
	}
	switch (event_id) {
	case VAYU_F45_WMI_EV_VDEV_STOPPED:
		if (vdev_id != 0U) {
			return false;
		}
		if (out_reason != NULL) {
			*out_reason = 3U;
		}
		return true;

	case VAYU_F45_WMI_EV_PEER_STA_KICKOUT:
		if (peer_mac != NULL && sta_bssid != NULL && !vayu_f45_mac_eq(peer_mac, sta_bssid)) {
			return false;
		}
		if (out_reason != NULL) {
			*out_reason = 4U;
		}
		return true;

	case VAYU_F45_WMI_EV_ROAM:
		if (vdev_id != 0U) {
			return false;
		}
		if (reason == VAYU_F45_ROAM_REASON_BMISS ||
		    reason == VAYU_F45_ROAM_REASON_BEACON_MISS ||
		    reason == VAYU_F45_ROAM_REASON_DEAUTH ||
		    reason == VAYU_F45_ROAM_REASON_HO_FAILED) {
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
 * Returns 20 on success, 0 if buffer is NULL or smaller than 20 bytes.
 */
static inline uint32_t
vayu_f45_wifi_build_vdev_set_param(uint8_t *buf, uint32_t cap,
    uint32_t vdev_id, uint32_t param_id, uint32_t param_val)
{
	if (buf == NULL || cap < VAYU_F45_WMI_VDEV_SET_PARAM_LEN) {
		return 0U;
	}
	/* WMI command header (4 B): CMD_VDEV_SET_PARAM = 0x5008 */
	buf[0] = (uint8_t)(VAYU_F45_WMI_CMD_VDEV_SET_PARAM & 0xffU);
	buf[1] = (uint8_t)((VAYU_F45_WMI_CMD_VDEV_SET_PARAM >> 8) & 0xffU);
	buf[2] = (uint8_t)((VAYU_F45_WMI_CMD_VDEV_SET_PARAM >> 16) & 0xffU);
	buf[3] = (uint8_t)((VAYU_F45_WMI_CMD_VDEV_SET_PARAM >> 24) & 0xffU);
	/* TLV header (4 B): length=12 (u16 LE), tag=0x5f (u16 LE) */
	buf[4] = 12U;
	buf[5] = 0U;
	buf[6] = (uint8_t)(VAYU_F45_WMI_TAG_VDEV_SET_PARAM & 0xffU);
	buf[7] = (uint8_t)((VAYU_F45_WMI_TAG_VDEV_SET_PARAM >> 8) & 0xffU);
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
	return VAYU_F45_WMI_VDEV_SET_PARAM_LEN;
}

enum vayu_f45_wifi_loss_cause {
	VAYU_F45_WIFI_LOSS_NONE = 0,
	VAYU_F45_WIFI_LOSS_AP_LEFT = 1,
	VAYU_F45_WIFI_LOSS_TX_FAIL = 2,
	VAYU_F45_WIFI_LOSS_SILENCE = 3,
};

struct vayu_f45_wifi_link_actions {
	enum vayu_f45_wifi_loss_cause cause;
	bool drop_link;
	bool clear_iff_running;
	bool emit_kev_dl_link_off;
	bool flush_en0_route_and_ip;
	bool emit_sta_lost;
	bool reassert_cell_default;
};

static inline uint32_t
vayu_f45_wifi_silence_limit_ms(uint32_t bintval_tu, bool proven)
{
	uint32_t tu = bintval_tu != 0U ? bintval_tu : 100U;
	uint32_t ms = (tu * 1024U) / 1000U * 5U;

	if (ms < VAYU_F45_WIFI_SILENCE_MIN_MS) {
		ms = VAYU_F45_WIFI_SILENCE_MIN_MS;
	}
	if (ms > VAYU_F45_WIFI_SILENCE_MAX_MS) {
		ms = VAYU_F45_WIFI_SILENCE_MAX_MS;
	}
	if (!proven) {
		uint32_t unproven = ms * 3U;
		return unproven > VAYU_F45_WIFI_UNPROVEN_CAP_MS ? VAYU_F45_WIFI_UNPROVEN_CAP_MS : unproven;
	}
	return ms;
}

static inline struct vayu_f45_wifi_link_actions
vayu_f45_wifi_link_eval(bool linkloss_en, bool linked, bool ap_left,
    uint32_t unicast_tx_consec_fail, uint64_t now_ms, uint64_t last_unicast_heard_ms,
    uint32_t bintval_tu, bool proven)
{
	struct vayu_f45_wifi_link_actions act = {
		.cause = VAYU_F45_WIFI_LOSS_NONE,
		.drop_link = false,
		.clear_iff_running = false,
		.emit_kev_dl_link_off = false,
		.flush_en0_route_and_ip = false,
		.emit_sta_lost = false,
		.reassert_cell_default = false,
	};
	uint64_t elapsed;
	uint32_t limit_ms;

	if (!linked) {
		return act;
	}
	elapsed = (now_ms >= last_unicast_heard_ms) ? (now_ms - last_unicast_heard_ms) : 0ULL;
	if (ap_left) {
		act.cause = VAYU_F45_WIFI_LOSS_AP_LEFT;
	} else if (linkloss_en && unicast_tx_consec_fail >= VAYU_F45_WIFI_TX_FAIL_THRESH &&
	    elapsed >= VAYU_F45_WIFI_TX_FAIL_SILENCE_MS) {
		act.cause = VAYU_F45_WIFI_LOSS_TX_FAIL;
	} else if (linkloss_en) {
		limit_ms = vayu_f45_wifi_silence_limit_ms(bintval_tu, proven);
		if (elapsed >= (uint64_t)limit_ms) {
			act.cause = VAYU_F45_WIFI_LOSS_SILENCE;
		}
	}

	if (act.cause != VAYU_F45_WIFI_LOSS_NONE) {
		act.drop_link = true;
		act.emit_kev_dl_link_off = true;
		if (linkloss_en) {
			act.clear_iff_running = true;
			act.flush_en0_route_and_ip = true;
			act.emit_sta_lost = true;
			act.reassert_cell_default = true;
		}
	}
	return act;
}

/*
 * Computes whether IFF_RUNNING should be set on a wireless hakios.net.c interface.
 * When linkloss_en=1, IFF_RUNNING requires BOTH IFF_UP and physical link_up.
 */
static inline bool
vayu_f45_ifnet_should_run(bool linkloss_en, bool iff_up, bool link_up)
{
	if (!linkloss_en) {
		return iff_up;
	}
	return iff_up && link_up;
}

/* ============================================================================
 * 2. Cellular Outdoor Failover & Voice CSFB (vayu_cell27_outdoor=1)
 * ============================================================================ */

enum vayu_f45_route_action {
	VAYU_F45_ROUTE_NONE = 0,
	VAYU_F45_ROUTE_KEEP_OTHER_IF = 1,
	VAYU_F45_ROUTE_ADD_ONLY = 2,
	VAYU_F45_ROUTE_REPLACE_OURS = 3,
	VAYU_F45_ROUTE_EVICT_STALE_AND_ADD = 4,
};

/*
 * Default-route policy for vayu_cell_net.c:
 *   - Never hijacks an actively linked Wi-Fi en0 default route.
 *   - Under outdoor_en=1, evicts a stale en0 default route when !wifi_linked,
 *     or a stale en2 USB default route when en2_isolated (never breaking 10.11.0.0/24).
 *   - Under outdoor_en=0, strictly preserves F43-06's KEEP_OTHER_IF behavior.
 */
static inline enum vayu_f45_route_action
vayu_f45_cell_outdoor_route_plan(bool outdoor_en, bool default_route_enabled,
    bool session_up, bool fully_configured, uint32_t gateway,
    bool has_existing_default, const char *existing_ifname, const char *our_ifname,
    bool wifi_linked, bool en2_isolated)
{
	if (!default_route_enabled || !session_up || !fully_configured || gateway == 0U ||
	    our_ifname == NULL || our_ifname[0] == '\0') {
		return VAYU_F45_ROUTE_NONE;
	}
	if (!has_existing_default) {
		return VAYU_F45_ROUTE_ADD_ONLY;
	}
	if (existing_ifname != NULL && vayu_f45_out_str_eq(existing_ifname, our_ifname)) {
		return VAYU_F45_ROUTE_REPLACE_OURS;
	}
	if (outdoor_en && existing_ifname != NULL) {
		if (vayu_f45_out_str_eq(existing_ifname, "en0") && !wifi_linked) {
			return VAYU_F45_ROUTE_EVICT_STALE_AND_ADD;
		}
		if (vayu_f45_out_str_eq(existing_ifname, "en2") && en2_isolated) {
			return VAYU_F45_ROUTE_EVICT_STALE_AND_ADD;
		}
	}
	return VAYU_F45_ROUTE_KEEP_OTHER_IF;
}

/* WDS 0x0022 PKT_SRVC_STATUS_IND auto-reconnect predicate (vayu_cell_session.inc). */
#define VAYU_F45_WDS_IND_PKT_SRVC_STATUS     0x0022U
#define VAYU_F45_WDS_STATUS_DISCONNECTED     1U
#define VAYU_F45_WDS_STATUS_CONNECTED        2U

static inline bool
vayu_f45_wds_ind_should_reconnect(bool outdoor_en, bool decoded, uint16_t msg_id,
    uint32_t valid_mask, uint8_t status, bool stage_is_up, bool cleanup, bool stop)
{
	if (!outdoor_en || !decoded) {
		return false;
	}
	return msg_id == VAYU_F45_WDS_IND_PKT_SRVC_STATUS &&
	    (valid_mask & 1U) != 0U &&
	    status == VAYU_F45_WDS_STATUS_DISCONNECTED &&
	    stage_is_up && !cleanup && !stop;
}

/* DATA_FAILED periodic recovery action (vayu_cell_data.c). */
enum vayu_f45_data_failed_action {
	VAYU_F45_DATA_REC_NONE = 0,
	VAYU_F45_DATA_REC_RESTART_DPM_2S = 1,
	VAYU_F45_DATA_REC_ADOPT_SETTINGS_NOW = 2,
	VAYU_F45_DATA_REC_RETRY_10S = 3,
};

static inline enum vayu_f45_data_failed_action
vayu_f45_cell_data_failed_decide(bool outdoor_en, bool stop, bool wds_there,
    int pss_ret, bool pss_status_valid, uint8_t pss_status)
{
	if (!outdoor_en || stop || !wds_there) {
		return VAYU_F45_DATA_REC_NONE;
	}
	if (pss_ret == 0 && pss_status_valid) {
		if (pss_status == VAYU_F45_WDS_STATUS_DISCONNECTED) {
			return VAYU_F45_DATA_REC_RESTART_DPM_2S;
		}
		if (pss_status == VAYU_F45_WDS_STATUS_CONNECTED) {
			return VAYU_F45_DATA_REC_ADOPT_SETTINGS_NOW;
		}
	}
	return VAYU_F45_DATA_REC_RETRY_10S;
}

/* Voice CSFB 15 s DIAL_CALL timeout (vayu_voice.c). */
#define VAYU_F45_VOICE_REPLY_BASE_MS         5000U
#define VAYU_F45_VOICE_DIAL_CSFB_MS          15000U

static inline uint32_t
vayu_f45_voice_dial_timeout_ms(bool cell_outdoor_en)
{
	return cell_outdoor_en ? VAYU_F45_VOICE_DIAL_CSFB_MS : VAYU_F45_VOICE_REPLY_BASE_MS;
}

/* NAS CS-detach (cs_attach_state == 2) recovery step (vayu_cell.c). */
#define VAYU_F45_CS_REATTACH_MAX_TRIES       5U
#define VAYU_F45_CS_REATTACH_COOLDOWN_MS     60000ULL

struct vayu_f45_cs_attach_result {
	bool send_nas_ssp;
	bool reset_counter;
};

static inline struct vayu_f45_cs_attach_result
vayu_f45_voice_cs_attach_step(bool enabled, bool registered, uint8_t cs_attach_state,
    uint32_t sent_count, uint32_t max_tries, uint64_t now_ms, uint64_t next_ms)
{
	struct vayu_f45_cs_attach_result r = { false, false };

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

/* ============================================================================
 * 3. Safe Idle Power-Save Profile (vayu_i27_power_save=1, ZERO PMIC writes)
 * ============================================================================ */

/*
 * Screen-off cpufreq busy_floor relaxation (vayu_cpufreq.c):
 * Under vayu_i27_power_save=1, while governor.screen_hold is active and no display-wake
 * boost is in flight, background daemons must NOT lift Kryo 485 cores out of screen-off
 * slowest rows via cpufreq_busy_floor=1500.
 */
static inline bool
vayu_f45_cpufreq_should_relax_screen_off_floor(bool power_save_en,
    bool screen_hold, bool wake_active)
{
	return power_save_en && screen_hold && !wake_active;
}

static inline uint32_t
vayu_f45_gpu_idle_poll_ms(bool power_save_en, bool display_off, bool at_idle_speed)
{
	if (power_save_en && display_off && at_idle_speed) {
		return 1000U;
	}
	return 100U;
}

struct vayu_f45_power_profile {
	bool gpu_idle_en;
	uint32_t gpu_idle_ms;
	uint32_t gpu_idle_speed;        /* 1 = 257 MHz */
	uint32_t gpu_poll_sleep_ms;     /* 100 ms on, 1000 ms screen-off idle */
	bool gpu_allow_cold_idle;       /* idle even if gpu_last_submit == 0 after 10 s */
	bool l3_low_en;                 /* L3 rest row 0 (300 MHz) */
	bool screen_off_cpufreq_en;     /* cpufreq_screen_off=1 */
	bool screen_off_floor_relax;    /* suppress busy_floor during screen_hold */
	uint32_t touch_boost_pct;       /* 75% vs 100% */
	uint32_t thermal_idle_tick_ms;  /* 1000 ms screen-off cool sensor poll */
	bool display_off_intf;          /* stop INTF1 while display off */
	uint32_t touch_off_hz;          /* 5 Hz pocket touch scan */
	uint32_t glink_sleep_ms;        /* 1 -> 10 (on) / 25 (off) after 90 s warmup */
	uint32_t ipa_sleep_ms;          /* 2 -> 20 (on) / 50 (off) */
	uint32_t wifi_htc_sleep_ms;     /* 1 -> 20 (on) / 50 (off & unlinked) */
	uint32_t usb_sleep_ms;          /* 5 (VBUS=1) / 200 (VBUS=0) */
	uint32_t nfc_idle_ms;           /* 50 ms */
	bool wifi_ps_en;                /* keep STA power-save enabled (skip ps_off) */
	bool awdl_pause;                /* pause AWDL PSF while display off */
	uint32_t voice_poll_idle_s;     /* 60 s when 0 calls */
};

static inline struct vayu_f45_power_profile
vayu_f45_power_compute(bool power_save_en, bool display_off, bool wifi_linked,
    bool vbus_present, uint64_t uptime_ms, uint32_t idle_passes)
{
	struct vayu_f45_power_profile p;

	if (!power_save_en) {
		p.gpu_idle_en = false;
		p.gpu_idle_ms = 500U;
		p.gpu_idle_speed = 1U;
		p.gpu_poll_sleep_ms = 100U;
		p.gpu_allow_cold_idle = false;
		p.l3_low_en = false;
		p.screen_off_cpufreq_en = false;
		p.screen_off_floor_relax = false;
		p.touch_boost_pct = 100U;
		p.thermal_idle_tick_ms = 0U;
		p.display_off_intf = false;
		p.touch_off_hz = 0U;
		p.glink_sleep_ms = 1U;
		p.ipa_sleep_ms = 2U;
		p.wifi_htc_sleep_ms = 1U;
		p.usb_sleep_ms = 5U;
		p.nfc_idle_ms = 2U;
		p.wifi_ps_en = false;
		p.awdl_pause = false;
		p.voice_poll_idle_s = 5U;
		return p;
	}

	p.gpu_idle_en = true;
	p.gpu_idle_ms = 400U;
	p.gpu_idle_speed = 1U;
	p.gpu_poll_sleep_ms = vayu_f45_gpu_idle_poll_ms(true, display_off, true);
	p.gpu_allow_cold_idle = (uptime_ms >= 10000ULL);
	p.l3_low_en = true;
	p.screen_off_cpufreq_en = true;
	p.screen_off_floor_relax = display_off;
	p.touch_boost_pct = 75U;
	p.thermal_idle_tick_ms = 1000U;
	p.display_off_intf = true;
	p.touch_off_hz = 5U;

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
	p.awdl_pause = display_off;
	p.voice_poll_idle_s = 60U;
	return p;
}

static inline uint32_t
vayu_f45_power_est_wakeups_per_sec(const struct vayu_f45_power_profile *p)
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

#endif /* _VAYU_I27_OUTDOOR_F45_LOGIC_H_ */
