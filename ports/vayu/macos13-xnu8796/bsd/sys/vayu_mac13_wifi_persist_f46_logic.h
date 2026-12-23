/*
 * vayu_mac13_wifi_persist_f46_logic.h -- Pure C11 long-run Wi-Fi en0 & awdl0 persistence logic
 * for macOS 13.4 on POCO X3 Pro (vayu, SM8150 / WCN3990).
 *
 * Strictly opt-in behind boot-arg `vayu_wifi_persist=1` (default 0 = exact legacy behavior).
 * Compiles cleanly in both XNU kernel (-DKERNEL) and host C11 userspace (-Wpedantic -Werror).
 *
 * Zero secrets, zero hardware MMIO, zero kernel dependencies.
 */
#ifndef VAYU_MAC13_WIFI_PERSIST_F46_LOGIC_H
#define VAYU_MAC13_WIFI_PERSIST_F46_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Default firmware-wait window (seconds) when vayu_wifi_persist=1 and vayu_modem_fw_wait is 0. */
#define VAYU_WIFI_PERSIST_DEFAULT_FW_WAIT_S         30U
#define VAYU_WIFI_PERSIST_MAX_FW_WAIT_S             600U

/* Periodic status heartbeat cadence (seconds) while modem/Wi-Fi stay up persistently. */
#define VAYU_WIFI_PERSIST_HEARTBEAT_S               3600U

/* Minimum boot-time WLFW reattach attempts when vayu_wifi_persist=1. */
#define VAYU_WIFI_PERSIST_BOOT_REATTACH_MIN         3U
#define VAYU_WIFI_PERSIST_BOOT_REATTACH_MAX         3U

/* Rolling PFR / SMP2P crash recovery policy for multi-hour / multi-day uptime. */
#define VAYU_WIFI_PERSIST_RECOVER_MAX_WINDOW        8U
#define VAYU_WIFI_PERSIST_HEALTHY_RESET_MS          300000ULL   /* 5 min healthy resets window */
#define VAYU_WIFI_PERSIST_RECOVER_BACKOFF_BASE_MS   1000U
#define VAYU_WIFI_PERSIST_RECOVER_BACKOFF_MAX_MS    15000U

typedef struct vayu_f46_recover_state {
	bool     persist;
	uint32_t base_max;        /* legacy vayu_wifi_recover cap when persist == false */
	uint32_t total_runs;      /* lifetime recovery attempts executed */
	uint32_t window_runs;     /* consecutive failures within current unhealthy window */
	uint64_t ready_since_ms;  /* timestamp when CE/HTC/WMI last entered healthy READY */
} vayu_f46_recover_state_t;

/*
 * Modem step_link() listen loop continuation decision.
 *
 * Root cause F46-04: mac-f12/tree/bsd/dev/vayu_modem.c:328 looped `for (s = 1; s <= listen_s; s++)`
 * with `vayu_modem_listen=3600` (1 hour) and no persistent-listen gate. At T=3600s, the loop
 * exited with `modem_fatal == false`, skipped `if (modem_fatal && keep_wifi != 0)` (:359), and
 * unconditionally ran `vayu_wifi_stop()` (:364), `vayu_qrtr_detach()` (:369), `vayu_glink_down()`
 * (:402), and `vayu_pas_stop(&mpss)` (:405).
 *
 * With `persist == true` (vayu_wifi_persist=1) or `modem_keep == true` (vayu_modem_keep=1), the
 * listen loop continues indefinitely until `quiesced` (reboot/shutdown) or MPSS FATAL.
 * With both false, behavior is bit-identical to legacy `elapsed_s <= listen_s`.
 */
static inline bool
vayu_f46_modem_listen_should_continue(bool persist, bool modem_keep, bool quiesced,
    uint32_t elapsed_s, uint32_t listen_s)
{
	if (quiesced) {
		return false;
	}
	if (persist || modem_keep) {
		return true;
	}
	return elapsed_s <= listen_s;
}

/*
 * Hourly heartbeat log predicate while persistent listen is active.
 */
static inline bool
vayu_f46_modem_should_log_heartbeat(bool persist, bool modem_keep, uint32_t elapsed_s)
{
	if (!persist && !modem_keep) {
		return false;
	}
	return elapsed_s != 0U && (elapsed_s % VAYU_WIFI_PERSIST_HEARTBEAT_S) == 0U;
}

/*
 * Effective firmware wait (seconds) before vayu_modem.c step_up() calls vayu_pas_load(&mpss).
 *
 * mac-f12/tree/bsd/dev/vayu_modem.c lacked `vayu_modem_fw_wait` even though mac13_f44_cmdline.txt
 * passes `fw_part=1 vayu_modem_fw_wait=30`. Without waiting for `fw/modem.mdt`, a UFS mount race
 * causes `vayu_pas_load()` to fail immediately so neither `en0` nor `awdl0` ever attaches.
 *
 * When `persist == false` and `parsed_fw_wait_s == 0`, returns 0 (exact legacy behavior).
 * When `persist == true` and `parsed_fw_wait_s == 0`, defaults to 30 s.
 * Any non-zero `parsed_fw_wait_s` is clamped to [0, 600].
 */
static inline uint32_t
vayu_f46_modem_effective_fw_wait_s(bool persist, uint32_t parsed_fw_wait_s)
{
	uint32_t eff = parsed_fw_wait_s;

	if (eff > VAYU_WIFI_PERSIST_MAX_FW_WAIT_S) {
		eff = VAYU_WIFI_PERSIST_MAX_FW_WAIT_S;
	}
	if (persist && eff == 0U) {
		eff = VAYU_WIFI_PERSIST_DEFAULT_FW_WAIT_S;
	}
	return eff;
}

/*
 * Decide whether step_link() leaves vayu-wifi + QRTR running on exit.
 * Always stops cleanly on `quiesced` (reboot/shutdown).
 */
static inline bool
vayu_f46_modem_should_keep_wifi(bool persist, bool modem_fatal, bool keep_wifi_arg, bool quiesced)
{
	if (quiesced) {
		return false;
	}
	(void)persist;
	return modem_fatal && keep_wifi_arg;
}

/*
 * Decide whether modem_thread() should tear down GLINK + MPSS (vayu_glink_down / vayu_pas_stop)
 * after step_link() returns.
 *
 * In legacy mac-f12 vayu_modem.c:401-406, even when step_link() honored `vayu_modem_keep_wifi=1`,
 * modem_thread() unconditionally called vayu_glink_down() and vayu_pas_stop(&mpss) right after,
 * pulling the rug out from under the running WLAN/QRTR transport.
 *
 * With `persist == true` and `left_wifi_running == true` (and not `quiesced`), skip MPSS/GLINK
 * teardown so the WLAN data path stays alive. On `quiesced` (reboot), always tear down cleanly.
 */
static inline bool
vayu_f46_modem_should_teardown_mpss(bool persist, bool left_wifi_running, bool quiesced)
{
	if (quiesced) {
		return true;
	}
	if (persist && left_wifi_running) {
		return false;
	}
	return true;
}

/*
 * Boot-time WLFW reattach budget when initial FW_READY fails before en0/awdl0 attach.
 */
static inline uint32_t
vayu_f46_recover_effective_reattach(bool persist, uint32_t parsed_reattach)
{
	uint32_t eff = parsed_reattach;

	if (eff > VAYU_WIFI_PERSIST_BOOT_REATTACH_MAX) {
		eff = VAYU_WIFI_PERSIST_BOOT_REATTACH_MAX;
	}
	if (persist && eff < VAYU_WIFI_PERSIST_BOOT_REATTACH_MIN) {
		eff = VAYU_WIFI_PERSIST_BOOT_REATTACH_MIN;
	}
	return eff;
}

/*
 * Initialize K29 PFR / SMP2P crash recovery state.
 */
static inline void
vayu_f46_recover_init(vayu_f46_recover_state_t *st, bool persist, uint32_t base_max)
{
	if (st == NULL) {
		return;
	}
	st->persist = persist;
	st->base_max = base_max;
	st->total_runs = 0U;
	st->window_runs = 0U;
	st->ready_since_ms = 0ULL;
}

/*
 * Record the timestamp when CE/HTC/WMI entered healthy READY state.
 */
static inline void
vayu_f46_recover_note_ready(vayu_f46_recover_state_t *st, uint64_t ready_ms)
{
	if (st == NULL) {
		return;
	}
	st->ready_since_ms = ready_ms;
}

/*
 * Compute bounded exponential backoff (ms) for consecutive PFR recoveries under persist mode.
 */
static inline uint32_t
vayu_f46_recover_backoff_ms(uint32_t window_runs)
{
	uint32_t shift = window_runs > 4U ? 4U : window_runs;
	uint32_t ms = VAYU_WIFI_PERSIST_RECOVER_BACKOFF_BASE_MS << shift;

	if (ms > VAYU_WIFI_PERSIST_RECOVER_BACKOFF_MAX_MS) {
		ms = VAYU_WIFI_PERSIST_RECOVER_BACKOFF_MAX_MS;
	}
	return ms;
}

/*
 * Decide whether wlfw_thread() should attempt another K29 recovery after a PFR / SMP2P crash.
 *
 * - Legacy (`persist == false`): permits recovery iff `total_runs < base_max` (backoff = 0).
 * - Persistent (`persist == true`):
 *     * If the firmware instance stayed healthy for >= 5 minutes (VAYU_WIFI_PERSIST_HEALTHY_RESET_MS)
 *       since `ready_since_ms`, resets `window_runs = 0` so sporadic PFRs over 6h-24h+ runs never
 *       exhaust a fixed boot-time counter.
 *     * Caps consecutive crash-loop attempts at `VAYU_WIFI_PERSIST_RECOVER_MAX_WINDOW` (8) with
 *       bounded exponential backoff (1s -> 2s -> 4s -> 8s -> 15s).
 *
 * Note: Call `vayu_f46_recover_commit()` only when a recovery attempt actually restarts the sequence
 * (or fails after waiting for a new server), matching vayu_wifi.c's `wifi_recover_runs++`.
 */
static inline bool
vayu_f46_recover_decide(vayu_f46_recover_state_t *st, uint64_t now_ms, bool stopping,
    bool has_fault, uint32_t *backoff_ms_out)
{
	if (backoff_ms_out != NULL) {
		*backoff_ms_out = 0U;
	}
	if (st == NULL || stopping || !has_fault) {
		return false;
	}
	if (!st->persist) {
		return st->base_max != 0U && st->total_runs < st->base_max;
	}
	if (st->ready_since_ms != 0ULL && now_ms >= st->ready_since_ms &&
	    (now_ms - st->ready_since_ms) >= VAYU_WIFI_PERSIST_HEALTHY_RESET_MS) {
		st->window_runs = 0U;
	}
	if (st->window_runs >= VAYU_WIFI_PERSIST_RECOVER_MAX_WINDOW) {
		return false;
	}
	if (backoff_ms_out != NULL) {
		*backoff_ms_out = vayu_f46_recover_backoff_ms(st->window_runs);
	}
	return true;
}

static inline void
vayu_f46_recover_commit(vayu_f46_recover_state_t *st)
{
	if (st == NULL) {
		return;
	}
	st->total_runs++;
	st->window_runs++;
	st->ready_since_ms = 0ULL;
}

/*
 * Decide whether `vayu_awdl_iface_delete()` should perform `ifnet_detach(awdl0)`.
 *
 * Under `vayu_wifi_persist=1` (`persist == true`), refuse spurious userspace VIRTUAL_IF_DELETE
 * requests while the radio is not shutting down, preventing `awdl0` from vanishing permanently
 * from `ifconfig -a` across transient radio resets or idle sweeps.
 * When `persist == false`, returns true (exact legacy behavior).
 */
static inline bool
vayu_f46_awdl_should_allow_delete(bool persist, bool radio_stopping)
{
	if (!persist) {
		return true;
	}
	return radio_stopping;
}

/*
 * Decide whether `vayu_awdl_iface_create()` needs to re-arm `awdl.up` and restart the AirDrop
 * presence heartbeat when `awdl0` is already attached (e.g., after a K29 PFR recovery where
 * `vayu_awdl_reset()` set `awdl.up = false` and stopped the heartbeat, while `awdl.attached`
 * remained true).
 */
static inline bool
vayu_f46_awdl_reattach_needs_rearm(bool persist, bool already_attached, bool currently_up)
{
	return persist && already_attached && !currently_up;
}

#endif /* VAYU_MAC13_WIFI_PERSIST_F46_LOGIC_H */
