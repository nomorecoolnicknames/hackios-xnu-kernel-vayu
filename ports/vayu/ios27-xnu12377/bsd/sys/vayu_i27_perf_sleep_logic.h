/*
 * vayu_i27_perf_sleep_logic.h -- Pure C11/C++17 shared logic for Round F41-06 + F42-04
 * (POCO X3 Pro vayu, SM8150, XNU-12377 / iOS 27):
 *
 *   1. fb_flip / fb_zero Safety Arbiter      (vayu_fb_flip_safe=1, default 0)
 *   2. Calm27 v2/F42-04 Exit-Pacing Damper   (vayu_calm27=2 or vayu_calm27_f41=1, default 0)
 *        - Paces BOTH fatal crash signals (WIFSIGNALED) AND rapid non-zero WIFEXITED loops
 *          (>= 4 exits with WEXITSTATUS(rv) != 0 in 30s, e.g. exit(1) / exit(78) EX_CONFIG)
 *        - Raises VAYU_CALM27_MAX_SLEEPERS from 8 -> 32 (VAYU_CALM27_SLOTS = 64)
 *        - Updates preboot disable table to 16 verified loopers (0 bogus .appex entries)
 *        - Expands protected daemon list (38 + ReplayKitAngel, vayu_lockdown_bridge, rapportd,
 *          mediaplaybackd, videocodecd, assetsd, photolibraryd, lockdownd, afcd, usbmuxd, etc.)
 *   3. Sleep/Wake + Demand-Sleep Guard       (vayu_sleep_f41=1, default 0)
 *   4. vayu_vsync Pause/Resume & CPUFreq     (vayu_sleep_f41=1, default 0)
 *   5. Adreno 640 Turbo v2 Safety Invariants (vayu_metal_turbo=1 hardened)
 *
 * Zero kernel-only dependencies: shared directly by XNU kernel files, HakiosMetal,
 * and host ASan+UBSan unit tests (test_f41_06.c / test_f42_04.c).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_I27_PERF_SLEEP_LOGIC_H
#define VAYU_I27_PERF_SLEEP_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * 1. Framebuffer fb_flip / fb_zero Safety Arbiter (vayu_fb_flip_safe=1)
 * ========================================================================= */

#define VAYU_FB_STALE_FENCE_MAX     8u
#define VAYU_FB_CONTIG_4GB_LIMIT    (4ULL << 30)

static inline bool
vayu_fb_flip_should_enable(bool fb_flip_arg, bool fb_zero_on, bool contig_default, bool fb_flip_safe)
{
    if (!fb_flip_arg) {
        return false;
    }
    if (fb_flip_safe && fb_zero_on && contig_default) {
        return false;
    }
    return true;
}

static inline bool
vayu_fb_flip_needs_wc_prime(bool fb_flip_safe)
{
    return !fb_flip_safe;
}

static inline bool
vayu_fb_mdp_can_flush(bool display_off, bool intf_stopped)
{
    return !display_off && !intf_stopped;
}

enum vayu_fb_scanout_owner {
    VAYU_SCANOUT_BOOT = 0,
    VAYU_SCANOUT_ZERO = 1,
    VAYU_SCANOUT_FLIP = 2
};

struct vayu_fb_scanout_state {
    enum vayu_fb_scanout_owner owner;
    bool     zshown;
    bool     flip_shown;
    bool     zero_enabled;
    bool     flip_enabled;
    uint32_t zstale;
    uint32_t flip_stale;
    uint32_t flip_front;
    uint32_t unscanout_calls;
};

static inline void
vayu_fb_scanout_init(struct vayu_fb_scanout_state *st, bool zero_en, bool flip_en)
{
    if (st == NULL) return;
    memset(st, 0, sizeof(*st));
    st->owner = VAYU_SCANOUT_BOOT;
    st->zero_enabled = zero_en;
    st->flip_enabled = flip_en;
}

static inline bool
vayu_fb_scanout_invariant_ok(const struct vayu_fb_scanout_state *st)
{
    if (st == NULL) return false;
    if (st->zshown && st->flip_shown) return false;
    if (st->owner == VAYU_SCANOUT_BOOT && (st->zshown || st->flip_shown)) return false;
    if (st->owner == VAYU_SCANOUT_ZERO && (!st->zshown || st->flip_shown)) return false;
    if (st->owner == VAYU_SCANOUT_FLIP && (st->zshown || !st->flip_shown)) return false;
    return true;
}

static inline void
vayu_fb_scanout_take_zero(struct vayu_fb_scanout_state *st)
{
    if (st == NULL) return;
    st->owner = VAYU_SCANOUT_ZERO;
    st->zshown = true;
    st->flip_shown = false;
    st->zstale = 0;
}

static inline bool
vayu_fb_scanout_take_flip(struct vayu_fb_scanout_state *st)
{
    if (st == NULL || !st->flip_enabled || st->zshown) {
        return false;
    }
    st->flip_front ^= 1u;
    st->owner = VAYU_SCANOUT_FLIP;
    st->flip_shown = true;
    st->zshown = false;
    st->flip_stale = 0;
    return true;
}

static inline bool
vayu_fb_scanout_note_gpu_stale(struct vayu_fb_scanout_state *st, bool is_flip)
{
    if (st == NULL) return false;
    if (is_flip) {
        st->flip_stale++;
        if (st->flip_stale >= VAYU_FB_STALE_FENCE_MAX) {
            st->flip_enabled = false;
            st->flip_stale = 0;
            return true;
        }
    } else {
        st->zstale++;
        if (st->zstale >= VAYU_FB_STALE_FENCE_MAX) {
            st->zero_enabled = false;
            st->zstale = 0;
            return true;
        }
    }
    return false;
}

static inline bool
vayu_fb_scanout_quiesce(struct vayu_fb_scanout_state *st, bool intf_running)
{
    bool needed;
    if (st == NULL) return false;
    needed = (st->zshown || st->flip_shown);
    st->owner = VAYU_SCANOUT_BOOT;
    st->zshown = false;
    st->flip_shown = false;
    if (needed && intf_running) {
        st->unscanout_calls++;
        return true;
    }
    return false;
}

/* =========================================================================
 * 2. Calm27 v2/F42-04 Exit-Pacing Damper (vayu_calm27=2 / vayu_calm27_f41=1)
 * ========================================================================= */

#define VAYU_CALM27_F42_04          1u
#define VAYU_CALM27_SLOTS           64u /* F42-04: 64 slots avoids eviction under 32 concurrent sleepers */
#define VAYU_CALM27_WINDOW_NS       (30ULL * 1000000000ULL)
#define VAYU_CALM27_THRESHOLD       4u
#define VAYU_CALM27_HOLD_B1_MS      5000u
#define VAYU_CALM27_HOLD_B2_MS      10000u
#define VAYU_CALM27_HOLD_B3_MS      15000u
#define VAYU_CALM27_MAX_HOLD_MS     15000u
#define VAYU_CALM27_MAX_SLEEPERS    32u /* F42-04: raised from 8 -> 32 so 9th..32nd loopers are paced */
#define VAYU_CALM27_COMM_LEN        16u
#define VAYU_CALM27_ENOEXEC         8

enum vayu_calm27_mode {
    VAYU_CALM27_OFF            = 0,
    VAYU_CALM27_LEGACY_ENOEXEC = 1, /* vayu_calm27=1 alone (legacy behavior) */
    VAYU_CALM27_EXIT_PACE      = 2  /* vayu_calm27=2 or vayu_calm27_f41=1: ZERO ENOEXEC spin! */
};

enum vayu_calm27_exit_kind {
    VAYU_CALM27_EXIT_IGNORE       = 0,
    VAYU_CALM27_EXIT_CRASH_SIGNAL = 1, /* WIFSIGNALED && fatal crash signal */
    VAYU_CALM27_EXIT_NONZERO_CODE = 2  /* WIFEXITED && WEXITSTATUS != 0 (e.g. exit(1) / exit(78)) */
};

/* Fatal signals that indicate a crash-looping daemon (matches vayu_proclog.c) */
#define VAYU_SIG_ILL    4
#define VAYU_SIG_TRAP   5
#define VAYU_SIG_ABRT   6
#define VAYU_SIG_FPE    8
#define VAYU_SIG_BUS    10
#define VAYU_SIG_SEGV   11

static inline enum vayu_calm27_mode
vayu_calm27_resolve_mode(bool vayu27_on, uint32_t calm27_arg, uint32_t calm27_f41_arg)
{
    if (!vayu27_on) {
        return VAYU_CALM27_OFF;
    }
    if (calm27_f41_arg != 0u || calm27_arg >= 2u) {
        return VAYU_CALM27_EXIT_PACE;
    }
    if (calm27_arg == 1u) {
        return VAYU_CALM27_LEGACY_ENOEXEC;
    }
    return VAYU_CALM27_OFF;
}

/*
 * kern_memorystatus.c Jetsam floor protection stays 100% ACTIVE for BOTH
 * vayu_calm27=1 AND vayu_calm27=2 / vayu_calm27_f41=1!
 */
static inline bool
vayu_calm27_jetsam_active(enum vayu_calm27_mode mode)
{
    return mode != VAYU_CALM27_OFF;
}

/*
 * CRITICAL FIX FOR LAUNCHD 159.8% CPU SPIN:
 * In VAYU_CALM27_EXIT_PACE mode, vayu_calm27_check_spawn() MUST NEVER return
 * ENOEXEC to /sbin/launchd! Always returns 0.
 */
static inline int
vayu_calm27_spawn_errno(enum vayu_calm27_mode mode, bool in_cooldown)
{
    if (mode == VAYU_CALM27_LEGACY_ENOEXEC && in_cooldown) {
        return VAYU_CALM27_ENOEXEC;
    }
    return 0;
}

static inline bool
vayu_calm27_is_crash_signal(int sig)
{
    return sig == VAYU_SIG_TRAP || sig == VAYU_SIG_ABRT || sig == VAYU_SIG_SEGV ||
           sig == VAYU_SIG_BUS  || sig == VAYU_SIG_ILL  || sig == VAYU_SIG_FPE;
}

/*
 * Classify a BSD/XNU wait status `rv` (matches <sys/wait.h> WIFEXITED/WEXITSTATUS/WIFSIGNALED/WTERMSIG):
 *   - WIFEXITED(rv) && WEXITSTATUS(rv) != 0 -> VAYU_CALM27_EXIT_NONZERO_CODE (paces exit(1)/exit(78) loops!)
 *   - WIFSIGNALED(rv) && crash signal       -> VAYU_CALM27_EXIT_CRASH_SIGNAL
 *   - exit(0), SIGKILL/SIGTERM, stopped     -> VAYU_CALM27_EXIT_IGNORE
 */
static inline enum vayu_calm27_exit_kind
vayu_calm27_classify_wait_status(int rv, int *out_code)
{
    int wstatus = rv & 0x7f;
    if (out_code != NULL) *out_code = 0;
    if (wstatus == 0) {
        int code = (rv >> 8) & 0xff;
        if (out_code != NULL) *out_code = code;
        return (code != 0) ? VAYU_CALM27_EXIT_NONZERO_CODE : VAYU_CALM27_EXIT_IGNORE;
    }
    if (wstatus != 0x7f) {
        if (out_code != NULL) *out_code = wstatus;
        return vayu_calm27_is_crash_signal(wstatus) ? VAYU_CALM27_EXIT_CRASH_SIGNAL
                                                    : VAYU_CALM27_EXIT_IGNORE;
    }
    return VAYU_CALM27_EXIT_IGNORE;
}

/*
 * Known dead iOS 27 background crash/jetsam/amplification loopers disabled pre-PID-1
 * in launchd.plist AND disabled.plist / disabled.501.plist by vayu_launchd_merge.
 * (F42-04: removed 2 bogus .appex entries; added terminusd, aonsensed, deviceaccessd,
 * IOMFB_FDR_Loader, ReportCrash, ReportCrash.Root, ReportCrashService.)
 */
struct vayu_calm27_disable_entry {
    const char *label;
    const char *plist_key;
    const char *comm_prefix;
};

static inline size_t
vayu_calm27_preboot_disable_count(void)
{
    return 16u;
}

static inline const struct vayu_calm27_disable_entry *
vayu_calm27_preboot_disable_get(size_t idx)
{
    static const struct vayu_calm27_disable_entry entries[16] = {
        { "com.apple.fileindexerd",
          "/System/Library/LaunchDaemons/com.apple.fileindexerd.plist",
          "fileindexerd" },
        { "com.apple.linkd",
          "/System/Library/LaunchDaemons/com.apple.linkd.plist",
          "linkd" },
        { "com.apple.icloudmailagent",
          "/System/Library/LaunchDaemons/com.apple.icloudmailagent.plist",
          "icloudmailagent" },
        { "com.apple.duetexpertd",
          "/System/Library/LaunchDaemons/com.apple.duetexpertd.plist",
          "duetexpertd" },
        { "com.apple.suggestd",
          "/System/Library/LaunchDaemons/com.apple.suggestd.plist",
          "suggestd" },
        { "com.apple.proactiveeventtrackerd",
          "/System/Library/LaunchDaemons/com.apple.proactiveeventtrackerd.plist",
          "proactiveeventtr" },
        { "com.apple.siriknowledged",
          "/System/Library/LaunchDaemons/com.apple.siriknowledged.plist",
          "siriknowledged" },
        { "com.apple.parsec-fbf",
          "/System/Library/LaunchDaemons/com.apple.parsec-fbf.plist",
          "parsec-fbf" },
        { "com.apple.triald",
          "/System/Library/LaunchDaemons/com.apple.triald.plist",
          "triald" },
        { "com.apple.terminusd",
          "/System/Library/LaunchDaemons/com.apple.terminusd.plist",
          "terminusd" },
        { "com.apple.aonsensed",
          "/System/Library/LaunchDaemons/com.apple.aonsensed.plist",
          "aonsensed" },
        { "com.apple.deviceaccessd",
          "/System/Library/LaunchDaemons/com.apple.deviceaccessd.plist",
          "deviceaccessd" },
        { "com.apple.IOMFB_FDR_Loader",
          "/System/Library/LaunchDaemons/com.apple.IOMFB_FDR_Loader.plist",
          "IOMFB_FDR_Loader" },
        { "com.apple.ReportCrash",
          "/System/Library/LaunchDaemons/com.apple.ReportCrash.plist",
          "ReportCrash" },
        { "com.apple.ReportCrash.Root",
          "/System/Library/LaunchDaemons/com.apple.ReportCrash.Root.plist",
          "ReportCrash" },
        { "com.apple.ReportCrashService",
          "/System/Library/LaunchDaemons/com.apple.ReportCrashService.plist",
          "ReportCrashServi" },
    };
    if (idx >= 16u) {
        return NULL;
    }
    return &entries[idx];
}

/* Interactive & critical system daemons that MUST NEVER be throttled or disabled. */
static inline bool
vayu_calm27_is_protected(const char *comm)
{
    static const char *const protected_comms[] = {
        "launchd", "SpringBoard", "backboardd", "Preferences", "sweetd",
        "mediaserverd", "audiomxd", "bluetoothd", "wifid", "securityd",
        "lsd", "installd", "MobileSafari", "AppStore", "Camera", "Photos",
        "MiRemote", "vayu_irsend", "sh", "bash", "zsh", "cfprefsd",
        "runningboardd", "assertiond", "usernoted", "chronod", "WindowServer",
        "iconservicesagen", "WidgetRenderer_D", "mDNSResponder", "configd",
        "nfcd", "sharingd", "rapportd", /* F42_09_CALM27_RAPPORTD */ "CommCenter", "coreaudiod", "biometrickitd",
        "replayd", "mobileassetd",
        /* F42-04 extended core/media/USB/overlay protection */
        "ReplayKitAngel", "vayu_lockdown_br", "rapportd", "mediaplaybackd",
        "videocodecd", "assetsd", "photolibraryd", "lockdownd", "afcd",
        "usbmuxd", "PosterBoard", "keybagd", "vayu_screenrec",
        "VTEncoderXPCServ", "VTDecoderXPCServ"
    };
    size_t i;
    if (comm == NULL || comm[0] == '\0') {
        return true;
    }
    if (strncmp(comm, "WidgetRenderer", 14u) == 0) {
        return true;
    }
    for (i = 0; i < sizeof(protected_comms) / sizeof(protected_comms[0]); i++) {
        if (strncmp(comm, protected_comms[i], VAYU_CALM27_COMM_LEN) == 0) {
            return true;
        }
    }
    return false;
}

/* Compile/runtime safety invariant: disabled preboot list must NEVER overlap protected list. */
static inline bool
vayu_calm27_lists_disjoint(void)
{
    size_t i, n = vayu_calm27_preboot_disable_count();
    for (i = 0; i < n; i++) {
        const struct vayu_calm27_disable_entry *e = vayu_calm27_preboot_disable_get(i);
        if (e == NULL || vayu_calm27_is_protected(e->comm_prefix)) {
            return false;
        }
    }
    return true;
}

struct vayu_calm27_slot {
    char     name[VAYU_CALM27_COMM_LEN + 1];
    uint64_t window_start_ns;
    uint64_t cooldown_until_ns;
    uint32_t crashes;
    uint32_t bursts;
    uint32_t paced_exits;
    uint32_t nonzero_exits;
};

struct vayu_calm27_tracker {
    struct vayu_calm27_slot slots[VAYU_CALM27_SLOTS];
    uint32_t active_sleepers;
    uint32_t total_paced;
    uint32_t total_nonzero_paced;
    uint32_t capped_skips;
};

static inline void
vayu_calm27_tracker_init(struct vayu_calm27_tracker *tr)
{
    if (tr == NULL) return;
    memset(tr, 0, sizeof(*tr));
}

/*
 * F42-04: Full wait-status exit pacer called in vayu_calm27_on_exit() inside the DYING
 * CHILD's own thread (kern_exit.c proc_prepareexit, zero locks held, preemptible) BEFORE
 * NOTE_EXIT/SIGCHLD reaches /sbin/launchd.
 *
 * Paces BOTH:
 *   - Fatal crash signals (WIFSIGNALED && vayu_calm27_is_crash_signal)
 *   - Rapid non-zero normal exits (WIFEXITED && WEXITSTATUS(rv) != 0, e.g. exit(1), exit(78))
 *
 * Never paces protected daemons, clean exit(0), SIGKILL/SIGTERM, or stopped processes.
 * Returns milliseconds to sleep via IOSleep(hold_ms) in the dying child's thread (0 = no sleep).
 */
static inline uint32_t
vayu_calm27_record_exit_status(struct vayu_calm27_tracker *tr, enum vayu_calm27_mode mode,
                               const char *comm, int rv, uint64_t now_ns, bool can_sleep,
                               uint32_t *out_bursts, enum vayu_calm27_exit_kind *out_kind,
                               int *out_code)
{
    int idx = -1, oldest = 0;
    uint64_t oldest_ts = ~0ULL;
    uint32_t hold_ms = 0u;
    enum vayu_calm27_exit_kind kind;
    int code = 0;
    size_t i;

    if (out_bursts != NULL) *out_bursts = 0u;
    if (out_kind != NULL) *out_kind = VAYU_CALM27_EXIT_IGNORE;
    if (out_code != NULL) *out_code = 0;

    if (tr == NULL || mode != VAYU_CALM27_EXIT_PACE || comm == NULL || comm[0] == '\0') {
        return 0u;
    }
    kind = vayu_calm27_classify_wait_status(rv, &code);
    if (out_kind != NULL) *out_kind = kind;
    if (out_code != NULL) *out_code = code;

    if (kind == VAYU_CALM27_EXIT_IGNORE || vayu_calm27_is_protected(comm)) {
        return 0u;
    }

    for (i = 0; i < VAYU_CALM27_SLOTS; i++) {
        if (tr->slots[i].name[0] != '\0' &&
            strncmp(tr->slots[i].name, comm, VAYU_CALM27_COMM_LEN) == 0) {
            idx = (int)i;
            break;
        }
        if (tr->slots[i].name[0] == '\0' && idx < 0) {
            idx = (int)i;
        }
        if (tr->slots[i].window_start_ns < oldest_ts) {
            oldest_ts = tr->slots[i].window_start_ns;
            oldest = (int)i;
        }
    }
    if (idx < 0) {
        idx = oldest;
        memset(&tr->slots[idx], 0, sizeof(tr->slots[idx]));
    }
    if (tr->slots[idx].name[0] == '\0') {
        size_t n = strlen(comm);
        if (n > VAYU_CALM27_COMM_LEN) n = VAYU_CALM27_COMM_LEN;
        memcpy(tr->slots[idx].name, comm, n);
        tr->slots[idx].name[n] = '\0';
        tr->slots[idx].window_start_ns = now_ns;
    } else if (now_ns < tr->slots[idx].window_start_ns ||
               (now_ns - tr->slots[idx].window_start_ns) > VAYU_CALM27_WINDOW_NS) {
        tr->slots[idx].window_start_ns = now_ns;
        tr->slots[idx].crashes = 0u;
    }

    tr->slots[idx].crashes++;
    if (kind == VAYU_CALM27_EXIT_NONZERO_CODE) {
        tr->slots[idx].nonzero_exits++;
    }
    if (tr->slots[idx].crashes >= VAYU_CALM27_THRESHOLD) {
        tr->slots[idx].bursts++;
        tr->slots[idx].crashes = 0u;
        hold_ms = (tr->slots[idx].bursts == 1u) ? VAYU_CALM27_HOLD_B1_MS :
                  (tr->slots[idx].bursts == 2u) ? VAYU_CALM27_HOLD_B2_MS :
                                                  VAYU_CALM27_HOLD_B3_MS;
        if (hold_ms > VAYU_CALM27_MAX_HOLD_MS) {
            hold_ms = VAYU_CALM27_MAX_HOLD_MS;
        }
        if (out_bursts != NULL) *out_bursts = tr->slots[idx].bursts;

        if (!can_sleep || tr->active_sleepers >= VAYU_CALM27_MAX_SLEEPERS) {
            tr->capped_skips++;
            return 0u;
        }
        tr->slots[idx].paced_exits++;
        tr->total_paced++;
        if (kind == VAYU_CALM27_EXIT_NONZERO_CODE) {
            tr->total_nonzero_paced++;
        }
        return hold_ms;
    }
    return 0u;
}

/* Backwards-compatible signal-only wrapper (preserved for F41 callers/tests). */
static inline uint32_t
vayu_calm27_record_exit(struct vayu_calm27_tracker *tr, enum vayu_calm27_mode mode,
                        const char *comm, int sig, uint64_t now_ns, bool can_sleep,
                        uint32_t *out_bursts)
{
    if (sig <= 0 || sig >= 0x7f) {
        if (out_bursts != NULL) *out_bursts = 0u;
        return 0u;
    }
    return vayu_calm27_record_exit_status(tr, mode, comm, sig, now_ns, can_sleep,
                                          out_bursts, NULL, NULL);
}

/* =========================================================================
 * 3. Sleep/Wake & Demand-Sleep Guard + vayu_vsync Pause/Resume (vayu_sleep_f41=1)
 * ========================================================================= */

#define VAYU_PM_ASSERT_CPU_BIT                  (1ULL << 0)
#define VAYU_PM_ASSERT_PREVENT_IDLE_SLEEP_BIT   (1ULL << 9)

static inline uint64_t
vayu_sleep_pm_assertion_bits(bool nosleep_arg, bool sleep_f41_arg)
{
    uint64_t bits = 0ULL;
    if (nosleep_arg) {
        bits |= VAYU_PM_ASSERT_PREVENT_IDLE_SLEEP_BIT;
    }
    if (sleep_f41_arg) {
        bits |= VAYU_PM_ASSERT_PREVENT_IDLE_SLEEP_BIT | VAYU_PM_ASSERT_CPU_BIT;
    }
    return bits;
}

static inline uint32_t
vayu_sleep_kernel_refuse_backoff_ms(bool sleep_f41_arg, uint32_t consecutive_refusals)
{
    uint32_t ms;
    if (!sleep_f41_arg) {
        return 0u;
    }
    if (consecutive_refusals <= 1u) {
        return 50u;
    }
    ms = consecutive_refusals * 50u;
    return ms > 500u ? 500u : ms;
}

enum vayu_wake_step {
    VAYU_WAKE_NONE         = 0,
    VAYU_WAKE_INTF_START   = 1,
    VAYU_WAKE_VSYNC_RESUME = 2,
    VAYU_WAKE_FB_PRESENT   = 3,
    VAYU_WAKE_WLED_ON      = 4,
    VAYU_WAKE_CPUFREQ      = 5
};

struct vayu_wake_plan {
    bool                should_wake;
    uint32_t            count;
    enum vayu_wake_step steps[5];
};

static inline struct vayu_wake_plan
vayu_plan_display_wake(bool wake27_on, bool display_off, bool intf_stopped, bool has_wled)
{
    struct vayu_wake_plan p;
    memset(&p, 0, sizeof(p));
    if (!wake27_on || (!display_off && !intf_stopped)) {
        return p;
    }
    p.should_wake = true;
    p.steps[p.count++] = VAYU_WAKE_INTF_START;
    p.steps[p.count++] = VAYU_WAKE_VSYNC_RESUME;
    p.steps[p.count++] = VAYU_WAKE_FB_PRESENT;
    if (has_wled) {
        p.steps[p.count++] = VAYU_WAKE_WLED_ON;
    }
    p.steps[p.count++] = VAYU_WAKE_CPUFREQ;
    return p;
}

#define VAYU_INPUT_BUTTON_DOWN   4u
#define VAYU_INPUT_POWER_FINGER  1u

static inline bool
vayu_input_should_wake_display(uint32_t event_type, uint32_t finger,
                               bool wake27_on, bool display_off, bool sleep_f41_on)
{
    if (!sleep_f41_on || !wake27_on || !display_off) {
        return false;
    }
    return event_type == VAYU_INPUT_BUTTON_DOWN && finger == VAYU_INPUT_POWER_FINGER;
}

enum vayu_vsync_wd_result {
    VAYU_VSYNC_WD_OK          = 0,
    VAYU_VSYNC_WD_PAUSED_SKIP = 1,
    VAYU_VSYNC_WD_DISARM      = 2
};

static inline enum vayu_vsync_wd_result
vayu_vsync_watchdog_eval(uint32_t frame_now, uint32_t frame_prev,
                         uint32_t line, uint32_t vtotal, bool intf_paused)
{
    if (intf_paused) {
        return VAYU_VSYNC_WD_PAUSED_SKIP;
    }
    if (frame_now == frame_prev || line >= vtotal + 16u) {
        return VAYU_VSYNC_WD_DISARM;
    }
    return VAYU_VSYNC_WD_OK;
}

static inline bool
vayu_cpufreq_eval_screen_hold(bool screen_off_on, bool display_off,
                              uint64_t now_ns, uint64_t off_at_ns, uint32_t hold_ms,
                              uint64_t swaps_now, uint64_t swaps_at_off, bool sleep_f41_on)
{
    uint64_t hold_ns;
    if (!screen_off_on || !display_off) {
        return false;
    }
    if (sleep_f41_on && swaps_now != swaps_at_off) {
        return false;
    }
    if (now_ns < off_at_ns) {
        return false;
    }
    hold_ns = (uint64_t)hold_ms * 1000000ULL;
    return (now_ns - off_at_ns) >= hold_ns;
}

/* =========================================================================
 * 4. Adreno 640 Turbo v2 Safety Invariants (vayu_metal_turbo=1 Hardened)
 * ========================================================================= */

#define VAYU_A640_LRZ_ENABLE        0x00000001u
#define VAYU_A640_LRZ_WRITE         0x00000002u
#define VAYU_A640_LRZ_GREATER       0x00000004u
#define VAYU_A640_LRZ_FC_ENABLE     0x00000008u
#define VAYU_A640_LRZ_Z_TEST_ENABLE 0x00000010u
#define VAYU_A640_LRZ_GEN2_MASK     0x0000001fu

#define VAYU_A640_GMEM_MIN_DRAWS_TURBO   48u
#define VAYU_A640_GMEM_MIN_DRAWS_DEFAULT 56u

struct vayu_a640_ubwc_check {
    bool     is_iosurface;
    bool     is_cpu_accessible;
    bool     is_scanout_linear;
    bool     is_planar_or_readback;
    bool     is_depth_or_stencil;
    bool     is_render_target;
    bool     for_gmem;
    bool     is_2d;
    uint32_t mip_levels;
    uint32_t samples;
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t pixel_format;
    uint32_t flag_pitch;
    uint64_t flag_size;
    uint64_t bo_size;
};

static inline bool
vayu_a640_ubwc_safe(const struct vayu_a640_ubwc_check *c)
{
    if (c == NULL) return false;
    if (c->is_iosurface || c->is_cpu_accessible || c->is_scanout_linear ||
        c->is_planar_or_readback || c->is_depth_or_stencil ||
        c->is_render_target || c->for_gmem) {
        return false;
    }
    if (!c->is_2d || c->mip_levels != 1u || c->samples != 1u) return false;
    if (c->width == 0u || c->height == 0u) return false;
    if (c->bpp != 4u) return false;
    if (c->pixel_format != 0u &&
        c->pixel_format != 70u && c->pixel_format != 71u &&
        c->pixel_format != 80u && c->pixel_format != 81u) {
        return false;
    }
    if (c->flag_pitch == 0u || c->flag_size == 0u || c->bo_size == 0u || c->flag_size > c->bo_size) {
        return false;
    }
    return true;
}

static inline uint32_t
vayu_a640_lrz_cntl_gen2(bool fs_has_kill, bool fs_writes_depth, bool depth_test,
                        uint32_t compare_func, bool depth_write, bool stencil_writes,
                        bool hw_lrz_cleared, uint8_t *io_dir)
{
    uint8_t draw_dir = 0u;
    uint32_t cntl = 0u;

    if (io_dir == NULL || fs_has_kill || fs_writes_depth || !depth_test) {
        return 0u;
    }
    if (compare_func == 1u || compare_func == 3u) {
        draw_dir = 1u;
    } else if (compare_func == 4u || compare_func == 6u) {
        draw_dir = 2u;
    } else {
        return 0u;
    }
    if (*io_dir == 3u || (*io_dir != 0u && *io_dir != draw_dir)) {
        return 0u;
    }
    if (*io_dir == 0u) {
        *io_dir = draw_dir;
    }
    cntl = VAYU_A640_LRZ_ENABLE | VAYU_A640_LRZ_Z_TEST_ENABLE;
    if (depth_write && !stencil_writes) {
        cntl |= VAYU_A640_LRZ_WRITE;
    }
    if (draw_dir == 2u) {
        cntl |= VAYU_A640_LRZ_GREATER;
    }
    if (hw_lrz_cleared) {
        cntl |= VAYU_A640_LRZ_FC_ENABLE;
    }
    return cntl & VAYU_A640_LRZ_GEN2_MASK;
}

static inline uint32_t
vayu_a640_gmem_min_draws(bool turbo_on, int explicit_bootarg)
{
    if (explicit_bootarg >= 0) {
        return (uint32_t)explicit_bootarg;
    }
    return turbo_on ? VAYU_A640_GMEM_MIN_DRAWS_TURBO : VAYU_A640_GMEM_MIN_DRAWS_DEFAULT;
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_I27_PERF_SLEEP_LOGIC_H */
