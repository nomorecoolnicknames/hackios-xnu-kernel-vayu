/*
 * vayu_mac_f38_logic.h -- Pure-C11 policy & state-machine helpers for macOS 13.4 HakiOS (f38, vayu SM8150).
 *
 * Strictly opt-in: without vayu_mac_f38=1 or an individual flag, every policy evaluates to 0 / legacy
 * behaviour. Hardware-writing flags (specifically vayu_chg_enable=1) are NEVER auto-enabled by the
 * umbrella vayu_mac_f38=1 flag; only protective caps (vayu_chg_sdp_cap=1) are armed by the umbrella.
 *
 * Zero kernel/Apple headers: compiles identically in XNU C, macOS ObjC userland, and host C11 tests.
 */
#ifndef _VAYU_MAC_F38_LOGIC_H_
#define _VAYU_MAC_F38_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- Boot-arg parser (pure C, last-occurrence wins) ------------------------------------------- */

static inline bool
vayu_f38_parse_u32(const char *bootargs, const char *name, uint32_t *out)
{
	if (bootargs == NULL || name == NULL || name[0] == '\0') {
		return false;
	}
	size_t nlen = strlen(name);
	const char *p = bootargs;
	bool found = false;
	uint32_t val = 0;

	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\n') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n') {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen <= nlen + 1 || tok[nlen] != '=') {
			continue;
		}
		if (memcmp(tok, name, nlen) != 0) {
			continue;
		}
		const char *vp = tok + nlen + 1;
		size_t vlen = tlen - nlen - 1;
		if (vlen == 0 || vlen > 10) {
			continue;
		}
		uint64_t acc = 0;
		bool ok = true;
		for (size_t i = 0; i < vlen; i++) {
			if (vp[i] < '0' || vp[i] > '9') {
				ok = false;
				break;
			}
			acc = acc * 10u + (uint64_t)(vp[i] - '0');
			if (acc > UINT32_MAX) {
				ok = false;
				break;
			}
		}
		if (ok) {
			val = (uint32_t)acc;
			found = true;
		}
	}
	if (found && out != NULL) {
		*out = val;
	}
	return found;
}

typedef struct {
	/* Umbrella */
	uint32_t umbrella;              /* vayu_mac_f38=1 */
	/* USB self-heal (f37b) */
	uint32_t usb_stable;            /* vayu_usb_stable=1 */
	uint32_t usb_idle_ms;           /* vayu_usb_idle_ms (default 5, plugged) */
	uint32_t usb_unplugged_ms;      /* vayu_usb_unplugged_ms (200 when VBUS absent) */
	/* Power / Thermal (f37b) */
	uint32_t cpu_suspend;           /* cpu_suspend=2 (XNU idle cmdline; never mutated here) */
	uint32_t l3_low;                /* vayu_l3_low=1 */
	uint32_t l3_hyst;               /* vayu_l3_hyst=1 */
	uint32_t ddr_off_vote;          /* vayu_ddr_off_vote=4096 */
	uint32_t glink_idle_ms;         /* vayu_glink_idle_ms=10 */
	uint32_t touch_boost_fix;       /* cpufreq_touch_boost_fix=1 */
	uint32_t chg_enable;            /* vayu_chg_enable=1 (EXPLICIT ONLY! Never set by umbrella) */
	uint32_t chg_sdp_cap;           /* vayu_chg_sdp_cap=1 (protective 500 mA cap on SDP) */
	uint32_t gpu_idle;              /* vayu_gpu_idle=1 */
	/* Wi-Fi + BT + AirDrop */
	uint32_t wifi_roam_fix;         /* vayu_wifi_roam_fix=1 */
	uint32_t wifi_reconn;           /* vayu_wifi_reconn=1 */
	uint32_t wifi_ps;               /* vayu_wifi_ps=1 */
	uint32_t wifi_out_save;         /* vayu_wifi_out_save=1 */
	uint32_t wifi_poll_idle_ms;     /* vayu_wifi_poll_idle_ms=20 */
	uint32_t wifi_awdl;             /* vayu_wifi_awdl=1 */
	uint32_t bt_adv_bridge;         /* vayu_bt_adv_bridge=1 */
	/* Metal / 120 Hz */
	uint32_t gpu_fair_ms;           /* vayu_gpu_fair_ms=30 */
	uint32_t gpu_sel_flush;         /* vayu_gpu_sel_flush=1 */
	uint32_t metal_neon_blur;       /* vayu_metal_neon_blur=1 */
	uint32_t fps_fix2;              /* vayu_fps_fix2=1 */
	/* Camera + App Store */
	uint32_t cam_idle_fix;          /* vayu_cam_idle_fix=1 */
	uint32_t mac_cmio;              /* vayu_mac_cmio=1 */
	uint32_t sapd;                  /* sapd=2 */
} vayu_mac_f38_cfg;

static inline void
vayu_mac_f38_resolve(const char *bootargs, vayu_mac_f38_cfg *cfg)
{
	uint32_t v = 0;

	memset(cfg, 0, sizeof(*cfg));
	cfg->usb_idle_ms = 5;

	if (vayu_f38_parse_u32(bootargs, "vayu_mac_f38", &v) && v != 0) {
		cfg->umbrella = 1;
		/* Safe software/policy defaults armed by vayu_mac_f38=1 (all individually overridable) */
		cfg->usb_stable = 1;
		cfg->usb_idle_ms = 5;           /* f37b: ALWAYS 5 ms while plugged */
		cfg->usb_unplugged_ms = 200;    /* f37b: 200 ms strictly when !vbus */
		cfg->l3_low = 1;
		cfg->l3_hyst = 1;
		cfg->ddr_off_vote = 4096;
		cfg->glink_idle_ms = 10;
		cfg->touch_boost_fix = 1;
		cfg->chg_sdp_cap = 1;           /* protective cap only; NEVER enables vayu_chg_enable! */
		cfg->gpu_idle = 1;
		cfg->wifi_roam_fix = 1;
		cfg->wifi_reconn = 1;
		cfg->wifi_ps = 1;
		cfg->wifi_out_save = 1;
		cfg->wifi_poll_idle_ms = 20;
		cfg->wifi_awdl = 1;
		cfg->bt_adv_bridge = 1;
		cfg->gpu_fair_ms = 30;
		cfg->gpu_sel_flush = 1;
		cfg->metal_neon_blur = 1;
		cfg->fps_fix2 = 1;
		cfg->cam_idle_fix = 1;
		cfg->mac_cmio = 1;
	}

	/* Individual overrides (explicit =0 disables even when vayu_mac_f38=1) */
	if (vayu_f38_parse_u32(bootargs, "vayu_usb_stable", &v)) cfg->usb_stable = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_usb_idle_ms", &v)) {
		if (v < 5) v = 5;
		if (v > 200) v = 200;
		cfg->usb_idle_ms = v;
	}
	if (vayu_f38_parse_u32(bootargs, "vayu_usb_unplugged_ms", &v)) {
		if (v > 500) v = 500;
		cfg->usb_unplugged_ms = v;
	}
	if (vayu_f38_parse_u32(bootargs, "cpu_suspend", &v)) cfg->cpu_suspend = v;
	if (vayu_f38_parse_u32(bootargs, "vayu_l3_low", &v)) cfg->l3_low = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_l3_hyst", &v)) cfg->l3_hyst = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_ddr_off_vote", &v)) cfg->ddr_off_vote = v;
	if (vayu_f38_parse_u32(bootargs, "vayu_glink_idle_ms", &v)) cfg->glink_idle_ms = v > 50 ? 50 : v;
	if (vayu_f38_parse_u32(bootargs, "cpufreq_touch_boost_fix", &v)) cfg->touch_boost_fix = v != 0 ? 1u : 0u;
	/* SAFETY INVARIANT: PMIC writes require explicit vayu_chg_enable=1 */
	if (vayu_f38_parse_u32(bootargs, "vayu_chg_enable", &v)) cfg->chg_enable = (v == 1) ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_chg_sdp_cap", &v)) cfg->chg_sdp_cap = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_gpu_idle", &v)) cfg->gpu_idle = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_wifi_roam_fix", &v)) cfg->wifi_roam_fix = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_wifi_reconn", &v)) cfg->wifi_reconn = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_wifi_ps", &v)) cfg->wifi_ps = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_wifi_out_save", &v)) cfg->wifi_out_save = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_wifi_poll_idle_ms", &v)) cfg->wifi_poll_idle_ms = v > 100 ? 100 : v;
	if (vayu_f38_parse_u32(bootargs, "vayu_wifi_awdl", &v)) cfg->wifi_awdl = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_bt_adv_bridge", &v)) cfg->bt_adv_bridge = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_gpu_fair_ms", &v)) cfg->gpu_fair_ms = v > 200 ? 200 : v;
	if (vayu_f38_parse_u32(bootargs, "vayu_gpu_sel_flush", &v)) cfg->gpu_sel_flush = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_metal_neon_blur", &v)) cfg->metal_neon_blur = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_fps_fix2", &v)) cfg->fps_fix2 = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_cam_idle_fix", &v)) cfg->cam_idle_fix = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "vayu_mac_cmio", &v)) cfg->mac_cmio = v != 0 ? 1u : 0u;
	if (vayu_f38_parse_u32(bootargs, "sapd", &v)) cfg->sapd = v;
}

/* ---- 1. USB self-heal (f37b) ------------------------------------------------------------------ */

static inline uint32_t
vayu_mac_usb_poll_ms(uint32_t event_count, uint32_t quiet_ticks, bool usb_stable,
    bool recovery_armed, bool vbus_present, uint32_t idle_ms, uint32_t unplugged_ms)
{
	uint32_t interval;

	if (idle_ms < 5) idle_ms = 5;
	interval = (event_count != 0 || quiet_ticks < 1000 || (usb_stable && recovery_armed)) ? 1u : idle_ms;
	/* f37b invariant: deep unplugged poll ONLY when VBUS is strictly absent */
	if (event_count == 0 && quiet_ticks >= 1000 && unplugged_ms > interval &&
	    !recovery_armed && !vbus_present) {
		interval = unplugged_ms;
	}
	return interval;
}

typedef enum {
	VAYU_USB_REC_OK = 0,            /* addressed && configured: healthy */
	VAYU_USB_REC_ARM = 1,           /* addressed && !configured (e.g. host error -71) or halted */
	VAYU_USB_REC_DISARM_NO_VBUS = 2,/* cable removed: disarm quietly */
	VAYU_USB_REC_RESET = 3,         /* deadline elapsed with VBUS present: detach + CSFTRST */
	VAYU_USB_REC_WAIT = 4,          /* armed, waiting for grace deadline */
} vayu_usb_rec_action;

static inline vayu_usb_rec_action
vayu_mac_usb_recovery_step(bool addressed, bool configured, bool halted_while_running,
    bool armed, bool deadline_reached, bool vbus_present, uint32_t tries, uint32_t max_tries)
{
	if (addressed && configured) {
		return VAYU_USB_REC_OK;
	}
	if (!armed) {
		if ((addressed && !configured) || halted_while_running) {
			return VAYU_USB_REC_ARM;
		}
		return VAYU_USB_REC_WAIT;
	}
	if (!deadline_reached) {
		return VAYU_USB_REC_WAIT;
	}
	if (!vbus_present) {
		return VAYU_USB_REC_DISARM_NO_VBUS;
	}
	if (tries >= max_tries) {
		return VAYU_USB_REC_DISARM_NO_VBUS;
	}
	return VAYU_USB_REC_RESET;
}

/* ---- 2. Power / Thermal (f37b) ---------------------------------------------------------------- */

#define VAYU_F38_WARMUP_US      (90ULL * 1000000ULL)
#define VAYU_F38_WARMUP_NS      (90ULL * 1000000000ULL)
#define VAYU_F38_GLINK_PASSES   100U
#define VAYU_F38_L3_HYST_MS     500U
#define VAYU_F38_SDP_CAP_MA     500U

static inline uint32_t
vayu_mac_glink_sleep_us(uint32_t glink_idle_ms, uint32_t idle_passes, uint64_t uptime_us, bool display_off)
{
	if (glink_idle_ms > 50) {
		glink_idle_ms = 50;
	}
	if (glink_idle_ms > 1 && idle_passes >= VAYU_F38_GLINK_PASSES && uptime_us >= VAYU_F38_WARMUP_US) {
		uint32_t ms = glink_idle_ms;
		if (display_off && ms < 25) {
			ms = 25;
		}
		return ms * 1000u;
	}
	return 1000u;
}

static inline uint32_t
vayu_mac_ddr_target_vote(bool screen_hold, uint64_t uptime_ns, uint32_t active_vote, uint32_t off_vote)
{
	if (off_vote == 0 || off_vote >= active_vote) {
		return active_vote;
	}
	if (screen_hold && uptime_ns >= VAYU_F38_WARMUP_NS) {
		return off_vote;
	}
	return active_vote;
}

typedef struct {
	uint32_t written;
	uint32_t top;
	uint32_t pending_row;
	uint64_t pending_since_ns;
	bool pending_valid;
} vayu_l3_hyst_state;

/* Returns true if L3 OSM register should be written to `row`. Down happens immediately; up waits 500 ms. */
static inline bool
vayu_mac_l3_hyst_should_write(vayu_l3_hyst_state *st, uint32_t row, bool hyst_on, uint64_t now_ns)
{
	if (row == st->written) {
		st->pending_valid = false;
		return false;
	}
	if (hyst_on && row == st->top) {
		if (!st->pending_valid || st->pending_row != row) {
			st->pending_row = row;
			st->pending_since_ns = now_ns;
			st->pending_valid = true;
			return false;
		}
		if (now_ns < st->pending_since_ns ||
		    now_ns - st->pending_since_ns < (uint64_t)VAYU_F38_L3_HYST_MS * 1000000ULL) {
			return false;
		}
	}
	st->written = row;
	st->pending_valid = false;
	return true;
}

/* Touch boost hold: compares idle_abs (19.2 MHz ticks) against hold converted to 19.2 MHz ticks when fix=true. */
static inline bool
vayu_mac_touch_boost_active(uint64_t idle_ticks, uint32_t hold_ms, bool boost_fix, uint64_t ticks_per_sec)
{
	if (idle_ticks == 0) {
		return true;
	}
	if (idle_ticks == ~0ULL) {
		return false;
	}
	if (boost_fix) {
		uint64_t hold_ticks = ((uint64_t)hold_ms * ticks_per_sec) / 1000ULL;
		return idle_ticks < hold_ticks;
	}
	/* Legacy buggy behaviour (compares ticks against nanoseconds, ~52x too long on 19.2 MHz) */
	return idle_ticks < (uint64_t)hold_ms * 1000000ULL;
}

/* Charger input limit with vayu_chg_sdp_cap=1: pure SDP (apsd bit 0, no CDP bit 2 / DCP bit 3) capped at 500 mA. */
static inline uint32_t
vayu_mac_chg_target_ma(uint32_t max_ma, uint8_t apsd, bool sdp_cap)
{
	bool is_pure_sdp = ((apsd & 0x01u) != 0) && ((apsd & 0x0cu) == 0);

	if (sdp_cap && is_pure_sdp && max_ma > VAYU_F38_SDP_CAP_MA) {
		return VAYU_F38_SDP_CAP_MA;
	}
	return max_ma;
}

/* ---- 3. Wi-Fi roaming / reconnect ------------------------------------------------------------- */

static inline bool
vayu_mac_wifi_tx_dead(bool linked, bool roam_fix, uint32_t consec_fail, uint64_t now_ms, uint64_t last_rx_ms)
{
	return linked && roam_fix && consec_fail >= 8u && now_ms >= last_rx_ms + 3000ULL;
}

static inline uint32_t
vayu_mac_wifi_reconn_wait_ms(bool out_save, bool display_off)
{
	return (out_save && display_off) ? 180000u : 30000u;
}

/* ---- 4. Camera cam_fake_last_read idle fix ---------------------------------------------------- */

static inline bool
vayu_mac_cam_idle_expired(uint64_t now_ms, uint64_t last_read_ms, uint64_t idle_limit_ms, bool idle_fix)
{
	if (idle_fix) {
		return now_ms > last_read_ms && (now_ms - last_read_ms) > idle_limit_ms;
	}
	/* Legacy unchecked subtraction */
	return (now_ms - last_read_ms) > idle_limit_ms;
}

/* ---- 5. macOS 13.4 App Store (sapd=2) compat policy ------------------------------------------- */

typedef struct {
	int sapd;
	int buy;
	int compat;     /* On macOS 13.4: 0 by default so iOS externalVersionId resolver never triggers */
	int keychain;
	int stdq;
} vayu_mac_sapd_policy_t;

static inline vayu_mac_sapd_policy_t
vayu_mac_sapd_policy(const char *bootargs, bool is_macos)
{
	vayu_mac_sapd_policy_t pol;
	uint32_t v = 0;

	memset(&pol, 0, sizeof(pol));
	if (!vayu_f38_parse_u32(bootargs, "sapd", &v) || v == 0) {
		return pol;
	}
	pol.sapd = 1;
	pol.buy = (v >= 2) ? 1 : 0;
	if (vayu_f38_parse_u32(bootargs, "sapd_buy", &v)) {
		pol.buy = v != 0 ? 1 : 0;
	}
	if (pol.buy) {
		/* macOS 13.4 apps must NOT use iOS-16 externalVersionId downgrades unless explicitly forced */
		pol.compat = is_macos ? 0 : 1;
		pol.keychain = 1;
		pol.stdq = 1;
		if (vayu_f38_parse_u32(bootargs, "sapd_compat", &v)) pol.compat = v != 0 ? 1 : 0;
		if (vayu_f38_parse_u32(bootargs, "sapd_keychain", &v)) pol.keychain = v != 0 ? 1 : 0;
		if (vayu_f38_parse_u32(bootargs, "sapd_stdq", &v)) pol.stdq = v != 0 ? 1 : 0;
	}
	return pol;
}

#endif /* _VAYU_MAC_F38_LOGIC_H_ */
