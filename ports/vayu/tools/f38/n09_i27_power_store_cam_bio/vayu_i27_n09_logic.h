/*
 * vayu_i27_n09_logic.h -- Pure C11 policy & safety logic for iOS 27 (xnu12377, f38)
 *                         Power/Thermal, App Store/WeatherKit (arm64e), Camera/Torch/Mic, Touch ID.
 *
 * Strictly opt-in: every feature defaults to OFF (0) unless enabled via explicit boot-arg or
 * the umbrella flag `vayu_i27_f38=1` (with any explicit `flag=0` overriding the umbrella).
 *
 * Pure C11 (<stdbool.h>, <stddef.h>, <stdint.h>, <stdlib.h>, <string.h> only) so the exact same
 * logic compiles in kernel/userland and in the host unit test `test_n09_i27.c` (-Wall -Wextra -Werror).
 */
#ifndef VAYU_I27_N09_LOGIC_H
#define VAYU_I27_N09_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- Constants --------------------------------------------------------------------------------- */

#define VAYU_N09_BOOTARGS_CAP        8192u      /* Safe for ~3900 B vayu cmdlines + NUL */
#define VAYU_N09_WARMUP_SEC          90ULL      /* f37b boot warmup before GLINK/DDR backoff */
#define VAYU_N09_WARMUP_US           (VAYU_N09_WARMUP_SEC * 1000000ULL)
#define VAYU_N09_WARMUP_NS           (VAYU_N09_WARMUP_SEC * 1000000000ULL)
#define VAYU_N09_IDLE_PASSES_MIN     100u       /* Consecutive idle ticks before GLINK/DDR backoff */
#define VAYU_N09_L3_UP_HYST_MS       500u       /* L3 raise hysteresis (down immediate, up after 500 ms) */
#define VAYU_N09_DDR_VOTE_DEFAULT    4096u      /* f37b safe screen-off DDR vote (MC0/SH0) */
#define VAYU_N09_DDR_VOTE_MAX        0x3fffu
#define VAYU_N09_GLINK_ON_DEFAULT    10u        /* ms when display on & idle */
#define VAYU_N09_GLINK_OFF_MIN       25u        /* ms floor when display off & idle */
#define VAYU_N09_GLINK_MS_MAX        50u
#define VAYU_N09_CHG_SDP_CAP_MA      500u       /* USB 2.0 SDP current cap */
#define VAYU_N09_FP_AUTH_GUARD_US    700000ULL  /* 700 ms power-button suppress window on Touch ID IRQ */
#define VAYU_N09_FP_MAGIC            0x31504656u /* "VFP1" (matches libhakios.bio.dylib / vayu_fp.h) */
#define VAYU_N09_FP_VERSION          1u

/* PM8150B APSD_RESULT_STATUS (USBIN 0x1308) bits */
#define VAYU_N09_APSD_SDP            (1u << 0)
#define VAYU_N09_APSD_CDP            (1u << 2)
#define VAYU_N09_APSD_DCP            (1u << 3)

/* ---- Boot-arg parser (exact token match, last occurrence wins) --------------------------------- */

static inline bool
vayu_n09_bootarg_u32(const char *bootargs, const char *name, uint32_t *out)
{
	if (bootargs == NULL || name == NULL || name[0] == '\0') {
		return false;
	}
	size_t nlen = strlen(name);
	const char *p = bootargs;
	bool found = false;
	uint32_t val = 0;

	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen <= nlen + 1 || tok[nlen] != '=' || memcmp(tok, name, nlen) != 0) {
			continue;
		}
		char buf[32];
		size_t vlen = tlen - nlen - 1;
		if (vlen == 0 || vlen >= sizeof(buf)) {
			continue;
		}
		memcpy(buf, tok + nlen + 1, vlen);
		buf[vlen] = '\0';
		char *end = NULL;
		unsigned long parsed = strtoul(buf, &end, 0);
		if (end == buf || *end != '\0') {
			continue;
		}
		found = true;
		val = (uint32_t)parsed;
	}
	if (found && out != NULL) {
		*out = val;
	}
	return found;
}

/* Resolve an opt-in u32 flag: defaults to 0; umbrella `vayu_i27_f38=1` supplies `umbrella_default`,
 * and an explicit `name=N` (including `name=0`) always overrides the umbrella. */
static inline uint32_t
vayu_n09_resolve_flag(const char *bootargs, const char *name, uint32_t umbrella_default)
{
	uint32_t umb = 0;
	uint32_t val = 0;

	if (vayu_n09_bootarg_u32(bootargs, "vayu_i27_f38", &umb) && umb != 0) {
		val = umbrella_default;
	}
	(void)vayu_n09_bootarg_u32(bootargs, name, &val);
	return val;
}

/* ---- Module 1: Power & Thermal (f37b port for i27_k, compatible with vayu_cpufreq_f33_logic.h) - */

struct vayu_n09_power_cfg {
	uint32_t l3_low;             /* vayu_l3_low=1 */
	uint32_t l3_hyst;            /* vayu_l3_hyst=1 */
	uint32_t ddr_off_vote;       /* vayu_ddr_off_vote=4096 (0 = off) */
	uint32_t glink_idle_ms;      /* vayu_glink_idle_ms=10 (0 = off, max 50) */
	uint32_t chg_sdp_cap;        /* vayu_chg_sdp_cap=1 */
	uint32_t cpu_suspend;        /* cpu_suspend=2 (explicit only, never forced by umbrella) */
};

static inline void
vayu_n09_power_cfg_parse(const char *bootargs, struct vayu_n09_power_cfg *cfg)
{
	cfg->l3_low = vayu_n09_resolve_flag(bootargs, "vayu_l3_low", 1u) != 0 ? 1u : 0u;
	cfg->l3_hyst = vayu_n09_resolve_flag(bootargs, "vayu_l3_hyst", 1u) != 0 ? 1u : 0u;
	cfg->ddr_off_vote = vayu_n09_resolve_flag(bootargs, "vayu_ddr_off_vote", VAYU_N09_DDR_VOTE_DEFAULT);
	if (cfg->ddr_off_vote > VAYU_N09_DDR_VOTE_MAX) {
		cfg->ddr_off_vote = VAYU_N09_DDR_VOTE_MAX;
	}
	cfg->glink_idle_ms = vayu_n09_resolve_flag(bootargs, "vayu_glink_idle_ms", VAYU_N09_GLINK_ON_DEFAULT);
	if (cfg->glink_idle_ms > VAYU_N09_GLINK_MS_MAX) {
		cfg->glink_idle_ms = VAYU_N09_GLINK_MS_MAX;
	}
	cfg->chg_sdp_cap = vayu_n09_resolve_flag(bootargs, "vayu_chg_sdp_cap", 1u) != 0 ? 1u : 0u;
	cfg->cpu_suspend = 0;
	(void)vayu_n09_bootarg_u32(bootargs, "cpu_suspend", &cfg->cpu_suspend);
}

/* L3 hysteresis state machine: step-down immediate, step-up to `top_row` waits 500 ms. */
struct vayu_n09_l3_state {
	uint32_t written_row;
	uint32_t top_row;
	uint32_t pending_row;
	uint64_t pending_since_ns;
	bool pending_valid;
};

static inline bool
vayu_n09_l3_should_write(struct vayu_n09_l3_state *st, uint32_t want_row, uint64_t now_ns, bool hyst_on)
{
	if (st == NULL || want_row == st->written_row) {
		if (st != NULL) {
			st->pending_valid = false;
		}
		return false;
	}
	if (hyst_on && want_row == st->top_row) {
		if (!st->pending_valid || st->pending_row != want_row) {
			st->pending_row = want_row;
			st->pending_since_ns = now_ns;
			st->pending_valid = true;
			return false;
		}
		if (now_ns < st->pending_since_ns ||
		    now_ns - st->pending_since_ns < (uint64_t)VAYU_N09_L3_UP_HYST_MS * 1000000ULL) {
			return false;
		}
	}
	st->written_row = want_row;
	st->pending_valid = false;
	return true;
}

/* DDR screen-off bandwidth vote decision (MC0/SH0).
 * Protects:
 *   1) boot warmup: uptime_ns >= 90s
 *   2) idle settle: idle_passes >= 100
 *   3) active camera DMA/IFE-lite: !camera_streaming
 *   4) f33 busy/compile/wake floor override: !cf33_screen_overridden
 */
struct vayu_n09_ddr_in {
	bool ready;
	bool screen_hold;
	bool camera_streaming;
	bool cf33_screen_overridden;
	uint64_t uptime_ns;
	uint32_t idle_passes;
	uint32_t active_vote;
	uint32_t off_vote;
};

static inline uint32_t
vayu_n09_ddr_target_vote(const struct vayu_n09_ddr_in *in)
{
	if (in == NULL || !in->ready || in->off_vote == 0 || in->off_vote >= in->active_vote) {
		return in != NULL ? in->active_vote : 0u;
	}
	bool allow_drop = in->screen_hold &&
	    !in->camera_streaming &&
	    !in->cf33_screen_overridden &&
	    in->uptime_ns >= VAYU_N09_WARMUP_NS &&
	    in->idle_passes >= VAYU_N09_IDLE_PASSES_MIN;
	return allow_drop ? in->off_vote : in->active_vote;
}

/* GLINK polling interval in microseconds (1000 us active, backed off after 90s + 100 idle passes). */
static inline uint32_t
vayu_n09_glink_sleep_us(uint32_t glink_idle_ms, uint32_t idle_passes, uint64_t uptime_us, bool display_off)
{
	if (glink_idle_ms <= 1u || idle_passes < VAYU_N09_IDLE_PASSES_MIN || uptime_us < VAYU_N09_WARMUP_US) {
		return 1000u;
	}
	uint32_t ms = glink_idle_ms > VAYU_N09_GLINK_MS_MAX ? VAYU_N09_GLINK_MS_MAX : glink_idle_ms;
	if (display_off && ms < VAYU_N09_GLINK_OFF_MIN) {
		ms = VAYU_N09_GLINK_OFF_MIN;
	}
	return ms * 1000u;
}

/* PM8150B charger SDP cap: true when pure USB 2.0 SDP must stay capped at 500 mA. */
static inline bool
vayu_n09_chg_is_pure_sdp(uint8_t apsd)
{
	return (apsd & VAYU_N09_APSD_SDP) != 0 &&
	       (apsd & (VAYU_N09_APSD_CDP | VAYU_N09_APSD_DCP)) == 0;
}

static inline uint32_t
vayu_n09_chg_effective_ma(uint32_t max_ma, uint8_t apsd, bool sdp_cap_on)
{
	if (sdp_cap_on && vayu_n09_chg_is_pure_sdp(apsd) && max_ma > VAYU_N09_CHG_SDP_CAP_MA) {
		return VAYU_N09_CHG_SDP_CAP_MA;
	}
	return max_ma;
}

/* ---- Module 2: App Store + Apple ID + WeatherKit (arm64e PAC & process gating) ----------------- */

static inline bool
vayu_n09_str_eq(const char *a, const char *b)
{
	return a != NULL && b != NULL && strcmp(a, b) == 0;
}

static inline bool
vayu_n09_str_contains_ci(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL || needle[0] == '\0') {
		return false;
	}
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p != '\0'; p++) {
		size_t i = 0;
		while (i < nlen && p[i] != '\0') {
			char a = p[i];
			char b = needle[i];
			if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
			if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
			if (a != b) break;
			i++;
		}
		if (i == nlen) {
			return true;
		}
	}
	return false;
}

/* Guard against injecting Mescal / Apple ID / Weather shims into fairplayd.H2 (would deadlock/conflict). */
static inline bool
vayu_n09_is_fairplay_daemon(const char *prog)
{
	return vayu_n09_str_eq(prog, "fairplayd.H2") ||
	       vayu_n09_str_eq(prog, "fairplaydeviceidentityd");
}

static inline bool
vayu_n09_weather_mescal_target(const char *prog, bool allow_all)
{
	if (prog == NULL || vayu_n09_is_fairplay_daemon(prog)) {
		return false;
	}
	if (allow_all) {
		return true;
	}
	return vayu_n09_str_contains_ci(prog, "weather");
}

/* ---- Module 3: Camera + Torch + Mic (idle-after-start fix, OV8856 clamping, runtime hook match)  */

/* Compute effective idle age (ms) after session start. When start_idle_fix is enabled, last_read_ms
 * is refreshed to start_done_ms so a slow sensor bring-up (> idle_limit_ms) cannot immediately stop
 * the session with 0 frames made. */
static inline bool
vayu_n09_cam_session_timed_out(uint64_t now_ms, uint64_t pre_start_ms, uint64_t start_done_ms,
    uint64_t last_read_ms, uint64_t idle_limit_ms, bool start_idle_fix)
{
	uint64_t ref = last_read_ms;
	if (start_idle_fix) {
		if (start_done_ms > ref) {
			ref = start_done_ms;
		}
	} else {
		if (pre_start_ms > ref) {
			ref = pre_start_ms;
		}
	}
	return now_ms > ref && (now_ms - ref) > idle_limit_ms;
}

/* OV8856 (vayu_cam_uw_fix=1) exposure & gain clamping:
 *   exposure registers 0x3500..0x3502 take lines << 4 (20-bit, 16ths of a line), max = vts - 16
 *   gain registers 0x3508..0x3509 take linear gain, unity = 0x100, ceiling = 0x400 (4x). */
static inline void
vayu_n09_ov8856_clamp(uint32_t vts, uint32_t req_lines, uint32_t req_gain,
    uint32_t *out_lines, uint32_t *out_exp20, uint32_t *out_gain)
{
	uint32_t margin = 16u;
	uint32_t most = vts > margin ? vts - margin : vts;
	uint32_t lines = req_lines;
	if (lines < 4u) lines = 4u;
	if (most >= 4u && lines > most) lines = most;
	uint32_t gain = req_gain;
	if (gain < 0x100u) gain = 0x100u;
	if (gain > 0x400u) gain = 0x400u;
	if (out_lines != NULL) *out_lines = lines;
	if (out_exp20 != NULL) *out_exp20 = (lines << 4) & 0xfffffu;
	if (out_gain != NULL) *out_gain = gain;
}

/* Pure runtime FigFlashlight caller check (replaces 20F66 hardcoded PC ranges via dladdr symbol name). */
static inline bool
vayu_n09_is_flashlight_symbol(const char *sname)
{
	if (sname == NULL || sname[0] == '\0') {
		return false;
	}
	return vayu_n09_str_contains_ci(sname, "flashlight");
}

/* ---- Module 4: Touch ID (f37b AKS BFU + button guard + VAYU_FP_INFO ABI bridge) ---------------- */

struct vayu_n09_aks_boot_out {
	bool locked;
	bool unlocked_once;
	bool notify_state;
};

/* MiniAppleKeyStore boot state when a passcode is set:
 * Always boots locked=true; when bio_bfu_ok && bio_unlock_on, sets BOTH unlocked_once AND
 * notify_state (f37b fix so SpringBoard permits Touch ID unlock after reboot). */
static inline void
vayu_n09_aks_boot_state(bool has_passcode, bool bio_unlock_on, bool bio_bfu_ok,
    struct vayu_n09_aks_boot_out *out)
{
	if (!has_passcode) {
		out->locked = false;
		out->unlocked_once = true;
		out->notify_state = false;
		return;
	}
	out->locked = true;
	out->unlocked_once = (bio_bfu_ok && bio_unlock_on);
	out->notify_state = out->unlocked_once;
}

/* Power-button suppression during Touch ID enroll (btn_guard>=1) and 700 ms auth window (btn_guard>=2). */
static inline bool
vayu_n09_fp_btn_suppressed(uint32_t btn_guard, uint64_t now_us,
    uint64_t enroll_until_us, uint64_t auth_until_us)
{
	if (btn_guard == 0) {
		return false;
	}
	if (enroll_until_us != 0 && now_us < enroll_until_us) {
		return true;
	}
	if (btn_guard >= 2u && auth_until_us != 0 && now_us < auth_until_us) {
		return true;
	}
	return false;
}

/* i16/i27 Touch ID ABI bridge struct (matches libhakios.bio.dylib bio_mesa_status()). */
struct vayu_n09_fp_info_abi {
	uint32_t magic;
	uint32_t version;
	uint32_t level;
	uint32_t ready;
	uint32_t flags;
	uint32_t max_fingers;
	uint32_t enrolled;
	uint32_t sample_bytes;
	uint64_t transfers;
	uint64_t faults;
	uint32_t chip_id;
	uint32_t ta_version;
	char     detail[64];
};

static inline void
vayu_n09_fp_fill_info_abi(struct vayu_n09_fp_info_abi *info, uint32_t level, bool se_ready,
    bool ta_ready, bool irq_poll, uint64_t transfers)
{
	memset(info, 0, sizeof(*info));
	info->magic = VAYU_N09_FP_MAGIC;
	info->version = VAYU_N09_FP_VERSION;
	info->level = level;
	info->ready = se_ready ? 1u : 0u;
	info->flags = (se_ready ? 0x1u : 0u) | (ta_ready ? 0x2u : 0u) |
	    ((se_ready && ta_ready) ? 0x4u : 0u) | (irq_poll ? 0x8u : 0u);
	info->max_fingers = 5u;
	info->transfers = transfers;
}

#endif /* VAYU_I27_N09_LOGIC_H */
