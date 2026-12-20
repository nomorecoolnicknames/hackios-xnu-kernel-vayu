/*
 * vayu_f42_03_logic.h — Pure C11 logic for HakiOS iOS 16.5 (vayu / SM8150)
 * Track F42-03:
 *   1. IPA runtime status banner formatting & vayu_ipa_flt_lift opt-in resolution
 *   2. VoLTE vs MegaFon CSFB q6voice audio path selection & vayu_voice_f41 flag resolution
 *   3. apphangd explicit dial error + modem rejection detection (fixes 12 s stuck-dial wait)
 *   4. Hotspot bootpd / MobileInternetSharing runtime re-enable FSM & XML disabled.plist helper
 *
 * Freestanding / XNU kernel / Objective-C userland / host test safe:
 *   - zero dynamic allocations, zero stdio/stdlib dependencies, zero secrets.
 *   - every new behavior is strictly opt-in (default OFF = 0) with explicit =0 override precedence.
 */
#ifndef _VAYU_F42_03_LOGIC_H_
#define _VAYU_F42_03_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 0. Freestanding Small Buffer Helpers (no libc snprintf required)
 * ============================================================================ */

static inline size_t
vayu_f42_append_str(char *dst, size_t cap, size_t pos, const char *src)
{
	if (dst == NULL || cap == 0U || src == NULL) {
		return pos;
	}
	while (*src != '\0' && pos + 1U < cap) {
		dst[pos++] = *src++;
	}
	dst[pos < cap ? pos : cap - 1U] = '\0';
	return pos;
}

static inline size_t
vayu_f42_append_bit(char *dst, size_t cap, size_t pos, bool val)
{
	if (dst == NULL || cap == 0U) {
		return pos;
	}
	if (pos + 1U < cap) {
		dst[pos++] = val ? '1' : '0';
	}
	dst[pos < cap ? pos : cap - 1U] = '\0';
	return pos;
}

static inline size_t
vayu_f42_cstrlen(const char *s)
{
	size_t n = 0U;

	if (s == NULL) {
		return 0U;
	}
	while (s[n] != '\0') {
		n++;
	}
	return n;
}

static inline bool
vayu_f42_mem_eq(const char *a, const char *b, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

/* ============================================================================
 * 1. IPA Runtime Status Banner & flt_lift Policy (vayu_ipa_data.c)
 * ============================================================================ */

/*
 * Resolves effective flt_lift (0 or 1):
 *   - Explicit vayu_ipa_flt_lift=0 or =1 ALWAYS wins (values > 1 clamp to 0).
 *   - Otherwise, when vayu_cell_failover=1 (opt-in, default 0), enable flt_lift=1
 *     so an unexpected optional vendor QMI filter message never permanently poisons
 *     ready=false / filter_failed=true.
 *   - Default when both unset is 0 (fail-closed preserved).
 */
static inline uint32_t
vayu_f42_ipa_resolve_flt_lift(uint32_t cell_failover, bool has_explicit_flt_lift,
    uint32_t explicit_flt_lift)
{
	if (has_explicit_flt_lift) {
		return explicit_flt_lift == 1U ? 1U : 0U;
	}
	return cell_failover != 0U ? 1U : 0U;
}

/*
 * Returns true iff vayu_ipa_data_filter_error() should poison filter_failed=true, ready=false.
 */
static inline bool
vayu_f42_ipa_filter_error_should_poison(uint32_t flt_lift)
{
	return flt_lift != 1U;
}

/*
 * Formats an accurate, runtime-truthful IPA GSI/tables READY banner reporting
 * filter_accept, vendor_acks, flt_lift, and filter_failed.
 * Returns number of bytes written (excluding NUL), or 0 if buf==NULL || cap==0.
 */
static inline size_t
vayu_f42_ipa_format_banner(bool filter_accept, bool vendor_acks, bool flt_lift,
    bool filter_failed, char *buf, size_t cap)
{
	size_t pos = 0U;

	if (buf == NULL || cap == 0U) {
		return 0U;
	}
	buf[0] = '\0';

	pos = vayu_f42_append_str(buf, cap, pos, "vayu-ipa-data: GSI/tables READY; ");
	if (filter_failed) {
		pos = vayu_f42_append_str(buf, cap, pos, "filter_failed=1 (data closed: ");
	} else if (filter_accept && vendor_acks) {
		pos = vayu_f42_append_str(buf, cap, pos, "runtime modem filter rules ACCEPTED (");
	} else if (flt_lift) {
		pos = vayu_f42_append_str(buf, cap, pos, "runtime modem filter fail-closed LIFTED (");
	} else {
		pos = vayu_f42_append_str(buf, cap, pos, "runtime modem filter rules fail closed (");
	}

	pos = vayu_f42_append_str(buf, cap, pos, "filter_accept=");
	pos = vayu_f42_append_bit(buf, cap, pos, filter_accept);
	pos = vayu_f42_append_str(buf, cap, pos, " vendor_acks=");
	pos = vayu_f42_append_bit(buf, cap, pos, vendor_acks);
	pos = vayu_f42_append_str(buf, cap, pos, " flt_lift=");
	pos = vayu_f42_append_bit(buf, cap, pos, flt_lift);
	if (!filter_failed) {
		pos = vayu_f42_append_str(buf, cap, pos, " filter_failed=");
		pos = vayu_f42_append_bit(buf, cap, pos, false);
	}
	pos = vayu_f42_append_str(buf, cap, pos, ")\n");
	return pos;
}

/* ============================================================================
 * 2. VoLTE vs CSFB Audio Path Selection & vayu_voice_f41 Wiring
 * ============================================================================ */

#define VAYU_F42_VC_STATE_ORIGINATION    1U
#define VAYU_F42_VC_STATE_INCOMING       2U
#define VAYU_F42_VC_STATE_CONVERSATION   3U
#define VAYU_F42_VC_STATE_CC_IN_PROGRESS 4U
#define VAYU_F42_VC_STATE_ALERTING       5U
#define VAYU_F42_VC_STATE_HOLD           6U
#define VAYU_F42_VC_STATE_WAITING        7U
#define VAYU_F42_VC_STATE_DISCONNECTING  8U
#define VAYU_F42_VC_STATE_END            9U
#define VAYU_F42_VC_STATE_SETUP          10U

#define VAYU_F42_VC_TYPE_VOICE           0x00U
#define VAYU_F42_VC_TYPE_VOICE_IP        0x02U

#define VAYU_F42_VC_MODE_GSM             0x02U
#define VAYU_F42_VC_MODE_UMTS            0x03U
#define VAYU_F42_VC_MODE_LTE             0x04U

#define VAYU_F42_Q6VOICE_PATH_VOLTE      2U
#define VAYU_F42_Q6VOICE_PATH_CS         3U

/*
 * Selects q6voice path (2 = VoLTE "default volte voice", 3 = CS "default modem voice").
 *
 * Fixes R42-02 regression in vayu_f41_voice_select_audio_path():
 *   - NEVER forces CS path 3 if call_type == VOICE_IP (0x02) OR genuine VoLTE is active
 *     (volte_active == true, or call_mode == LTE in CONVERSATION / HOLD), even when
 *     vayu_call_type=1 is set in boot-args.
 *   - Keeps CS path 3 for MegaFon CSFB:
 *       * whenever call_mode != LTE (GSM/UMTS/unknown) and call_type != VOICE_IP
 *       * during pre-conversation setup/origination on LTE when voice_f41=1 and
 *         call_type != VOICE_IP and call_type_arg != 2 (explicit VoLTE dial).
 *   - When voice_f41 == false, preserves base behavior: (mode == LTE || type == VOICE_IP) ? 2 : 3.
 */
static inline uint32_t
vayu_f42_voice_select_audio_path(bool voice_f41, uint8_t call_state, uint8_t call_mode,
    uint8_t call_type, uint32_t call_type_arg, bool volte_active)
{
	if (call_type == VAYU_F42_VC_TYPE_VOICE_IP || volte_active) {
		return VAYU_F42_Q6VOICE_PATH_VOLTE;
	}
	if (!voice_f41) {
		return (call_mode == VAYU_F42_VC_MODE_LTE)
		    ? VAYU_F42_Q6VOICE_PATH_VOLTE
		    : VAYU_F42_Q6VOICE_PATH_CS;
	}
	if (call_mode != VAYU_F42_VC_MODE_LTE) {
		return VAYU_F42_Q6VOICE_PATH_CS;
	}
	/* Genuine active VoLTE call on LTE (did not fall back to UMTS/GSM) */
	if (call_state == VAYU_F42_VC_STATE_CONVERSATION ||
	    call_state == VAYU_F42_VC_STATE_HOLD) {
		return VAYU_F42_Q6VOICE_PATH_VOLTE;
	}
	/* Explicit VoLTE dial (vayu_call_type=2) on LTE */
	if (call_type_arg == 2U) {
		return VAYU_F42_Q6VOICE_PATH_VOLTE;
	}
	/* CSFB setup/origination/alerting on LTE with non-VOICE_IP call -> CS path 3 */
	return VAYU_F42_Q6VOICE_PATH_CS;
}

/*
 * Resolves vayu_audio.c voice call flags under vayu_voice_f41=1 with explicit =0 overrides.
 */
struct vayu_f42_audio_voice_flags {
	uint32_t call_mic_share;
	uint32_t call_route_arg;
	uint32_t call_route_fb;
	uint32_t call_audio_fast_stop;
};

static inline struct vayu_f42_audio_voice_flags
vayu_f42_audio_resolve_voice_flags(uint32_t f37, uint32_t f38, uint32_t f39,
    uint32_t nf15, uint32_t cfix, uint32_t voice_f41,
    bool has_mic_share, uint32_t exp_mic_share,
    bool has_route, uint32_t exp_route,
    bool has_route_fb, uint32_t exp_route_fb,
    bool has_calls_fix, uint32_t exp_calls_fix)
{
	struct vayu_f42_audio_voice_flags out;
	bool mic_def = (f37 != 0U || f38 != 0U || f39 != 0U || cfix != 0U || voice_f41 != 0U);
	bool route_def = (nf15 != 0U || voice_f41 != 0U);
	bool fast_stop_def = (f38 != 0U || voice_f41 != 0U);

	out.call_mic_share = has_mic_share ? (exp_mic_share != 0U ? 1U : 0U) : (mic_def ? 1U : 0U);
	out.call_route_arg = has_route ? exp_route : (route_def ? 1U : 0U);
	out.call_route_fb = has_route_fb ? exp_route_fb : (route_def ? 1U : 0U);
	out.call_audio_fast_stop = has_calls_fix ? (exp_calls_fix != 0U ? 1U : 0U) : (fast_stop_def ? 1U : 0U);
	return out;
}

/*
 * Resolves vayu_voice.c route_fix_arg (default 1 under vayu_voice_f41=1, explicit =0 wins).
 */
static inline uint32_t
vayu_f42_voice_resolve_route_fix(uint32_t voice_f41, bool has_explicit, uint32_t explicit_val)
{
	if (has_explicit) {
		return explicit_val != 0U ? 1U : 0U;
	}
	return voice_f41 != 0U ? 1U : 0U;
}

/* ============================================================================
 * 3. apphangd Explicit Dial Error & CSFB Grace Window (apphangd.m)
 * ============================================================================ */

#define VAYU_F42_VOICE_DIAL_GRACE_MS     12000ULL

/*
 * Returns true if the outgoing dial has an explicit rejection/termination signal so
 * voice_poll_start() does NOT sit waiting 12 s in TU_CALL_STATUS_DIALING:
 *   1. dial_write_err: native_dial() failed writing "dial <num>" to /dev/vayu-voice.
 *   2. saw_modem_call: modem ALREADY reported >=1 call for this dial and later dropped to 0.
 *   3. have_dial_gen && cur_record_gen != dial_record_gen: kernel vayu_voice.c bumped
 *      record_generation (e.g. QMI DIAL_CALL refusal / empty post-dial report) with 0 calls.
 */
static inline bool
vayu_f42_apphang_is_explicit_dial_err(bool dial_write_err, bool saw_modem_call,
    bool have_dial_gen, uint32_t dial_record_gen, uint32_t cur_record_gen)
{
	if (dial_write_err || saw_modem_call) {
		return true;
	}
	if (have_dial_gen && cur_record_gen != dial_record_gen) {
		return true;
	}
	return false;
}

static inline bool
vayu_f42_apphang_should_end_call(bool voice_f41, bool call_up, bool outgoing,
    bool status_is_dialing, uint64_t now_ms, uint64_t dial_started_ms,
    uint32_t record_calls, bool dial_write_err, bool saw_modem_call,
    bool have_dial_gen, uint32_t dial_record_gen, uint32_t cur_record_gen)
{
	if (!call_up || record_calls != 0U) {
		return false;
	}
	if (!voice_f41) {
		return true;
	}
	if (vayu_f42_apphang_is_explicit_dial_err(dial_write_err, saw_modem_call,
	    have_dial_gen, dial_record_gen, cur_record_gen)) {
		return true;
	}
	if (outgoing && status_is_dialing) {
		uint64_t elapsed = (now_ms >= dial_started_ms) ? (now_ms - dial_started_ms) : 0ULL;
		if (elapsed < VAYU_F42_VOICE_DIAL_GRACE_MS) {
			return false;
		}
	}
	return true;
}

/* ============================================================================
 * 4. Hotspot bootpd / MobileInternetSharing Runtime Re-Enable FSM (ctshimd.m)
 * ============================================================================ */

#define VAYU_F42_BOOTPD_COOLDOWN_MS      10000ULL

struct vayu_f42_bootpd_guard {
	uint64_t last_reenable_ms;
	uint32_t reenable_count;
	bool     have_reenabled;
	bool     last_asserted;
	bool     last_wan_ready;
	bool     last_bridge_up;
};

struct vayu_f42_bootpd_actions {
	bool clear_disabled_plists;     /* Clear <true/> -> <false/> in disabled.plist + disabled.501.plist */
	bool enable_launchd_domains;    /* launchctl enable system/ + user/501/ for bootpd + MobileInternetSharing */
	bool ensure_ip_forwarding;      /* Ensure net.inet.ip.forwarding = 1 */
	bool kickstart_bootpd;          /* launchctl kickstart -p system/com.apple.bootpd if bridge UP & !bootpd */
};

static inline void
vayu_f42_bootpd_guard_init(struct vayu_f42_bootpd_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->last_reenable_ms = 0ULL;
	g->reenable_count = 0U;
	g->have_reenabled = false;
	g->last_asserted = false;
	g->last_wan_ready = false;
	g->last_bridge_up = false;
}

/*
 * Evaluates runtime hotspot DHCP recovery actions when tethering asserts with WAN UP.
 * Strictly gated behind hotspot_fix_en (vayu_hotspot_fix=1 / vayu_f38=1 / vayu_f41_conn=1).
 *
 * Triggers immediately on:
 *   - rising edge of asserted while wan_ready is true
 *   - rising edge of wan_ready while asserted is true
 *   - rising edge of bridge_up while asserted && wan_ready && !bootpd_running
 * Steady-state recovery (e.g., launchd logged "user/501: Disabling service com.apple.bootpd"
 * mid-session, or bootpd died while bridge100 is up) is rate-limited to once per 10 s.
 */
static inline struct vayu_f42_bootpd_actions
vayu_f42_bootpd_guard_step(struct vayu_f42_bootpd_guard *g, bool hotspot_fix_en,
    bool asserted, bool wan_ready, bool bridge_up, bool bootpd_running,
    bool disabled_on_disk, uint64_t now_ms)
{
	struct vayu_f42_bootpd_actions act = { false, false, false, false };

	if (g == NULL) {
		return act;
	}
	if (!hotspot_fix_en) {
		g->last_asserted = asserted;
		g->last_wan_ready = wan_ready;
		g->last_bridge_up = bridge_up;
		return act;
	}

	bool assert_rise = asserted && !g->last_asserted;
	bool wan_rise = wan_ready && !g->last_wan_ready;
	bool bridge_rise = bridge_up && !g->last_bridge_up;

	g->last_asserted = asserted;
	g->last_wan_ready = wan_ready;
	g->last_bridge_up = bridge_up;

	if (!asserted || !wan_ready) {
		return act;
	}

	bool cooldown_ok = !g->have_reenabled ||
	    (now_ms >= g->last_reenable_ms && (now_ms - g->last_reenable_ms) >= VAYU_F42_BOOTPD_COOLDOWN_MS);
	bool edge_trigger = assert_rise || wan_rise || (bridge_rise && !bootpd_running);
	bool steady_need = disabled_on_disk || (bridge_up && !bootpd_running);

	if (edge_trigger || (steady_need && cooldown_ok)) {
		act.clear_disabled_plists = true;
		act.enable_launchd_domains = true;
		act.ensure_ip_forwarding = true;
		act.kickstart_bootpd = (bridge_up && !bootpd_running);
		g->last_reenable_ms = now_ms;
		g->have_reenabled = true;
		g->reenable_count++;
	}
	return act;
}

/*
 * Freestanding XML disabled.plist sanitizer for com.apple.bootpd / com.apple.MobileInternetSharing.
 * Replaces the <true/> immediately following <key>LABEL</key> (skipping ASCII whitespace)
 * with <false/>, leaving every other byte identical.
 *
 * Return codes:
 *   VAYU_F42_PLIST_CLEARED         ( 1): found <true/> and rewrote to <false/> in out
 *   VAYU_F42_PLIST_ALREADY_ENABLED ( 0): label absent or already <false/> (no write needed)
 *   VAYU_F42_PLIST_ERR             (-1): invalid args, binary plist (bplist00), or out_cap too small
 */
#define VAYU_F42_PLIST_CLEARED          1
#define VAYU_F42_PLIST_ALREADY_ENABLED  0
#define VAYU_F42_PLIST_ERR             (-1)

static inline int
vayu_f42_plist_clear_disabled_buf(const char *in, size_t in_len, const char *label,
    char *out, size_t out_cap, size_t *out_len)
{
	static const char pfx[] = "<key>";
	static const char sfx[] = "</key>";
	static const char tok_true[] = "<true/>";
	static const char tok_false[] = "<false/>";
	size_t label_len;
	size_t needle_len;
	size_t key_end = 0U;
	bool found_key = false;

	if (out_len != NULL) {
		*out_len = 0U;
	}
	if (in == NULL || label == NULL || out == NULL || in_len == 0U) {
		return VAYU_F42_PLIST_ERR;
	}
	label_len = vayu_f42_cstrlen(label);
	if (label_len == 0U || label_len > 128U) {
		return VAYU_F42_PLIST_ERR;
	}
	/* Reject binary plists safely (must not corrupt bplist00) */
	if (in_len >= 8U && vayu_f42_mem_eq(in, "bplist00", 8U)) {
		return VAYU_F42_PLIST_ERR;
	}

	needle_len = 5U + label_len + 6U;
	if (in_len < needle_len) {
		return VAYU_F42_PLIST_ALREADY_ENABLED;
	}
	for (size_t i = 0U; i + needle_len <= in_len; i++) {
		if (vayu_f42_mem_eq(in + i, pfx, 5U) &&
		    vayu_f42_mem_eq(in + i + 5U, label, label_len) &&
		    vayu_f42_mem_eq(in + i + 5U + label_len, sfx, 6U)) {
			key_end = i + needle_len;
			found_key = true;
			break;
		}
	}
	if (!found_key) {
		return VAYU_F42_PLIST_ALREADY_ENABLED;
	}

	/* Skip whitespace only between </key> and the boolean value token */
	size_t pos = key_end;
	while (pos < in_len &&
	    (in[pos] == ' ' || in[pos] == '\t' || in[pos] == '\r' || in[pos] == '\n')) {
		pos++;
	}
	if (pos + 8U <= in_len && vayu_f42_mem_eq(in + pos, tok_false, 8U)) {
		return VAYU_F42_PLIST_ALREADY_ENABLED;
	}
	if (pos + 7U > in_len || !vayu_f42_mem_eq(in + pos, tok_true, 7U)) {
		/* Not a boolean <true/> value (e.g. unexpected tag or nested dict) -> fail safe */
		return VAYU_F42_PLIST_ERR;
	}

	/* Replacing "<true/>" (7 B) with "<false/>" (8 B) increases length by +1 B */
	size_t new_len = in_len + 1U;
	if (new_len > out_cap) {
		return VAYU_F42_PLIST_ERR;
	}
	for (size_t i = 0U; i < pos; i++) {
		out[i] = in[i];
	}
	for (size_t i = 0U; i < 8U; i++) {
		out[pos + i] = tok_false[i];
	}
	for (size_t i = pos + 7U; i < in_len; i++) {
		out[i + 1U] = in[i];
	}
	if (out_len != NULL) {
		*out_len = new_len;
	}
	return VAYU_F42_PLIST_CLEARED;
}

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_F42_03_LOGIC_H_ */
