/*
 * vayu_mac13_polish_f46_logic.h -- Freestanding C11/C++17 shared logic & invariants for
 * Round F46-11 macOS 13.4 LaunchDaemons (`vayu-wifi-up`), `bluetoothd` (`libbt_mac_kc.dylib`),
 * Camera DAL (`HakiosCamera.plugin`), CoreAudio HAL (`HakiosAudio.driver`), and
 * Trackpad (`VayuTouchPointer` / `vayu_mac_trackpad.h`) polish on POCO X3 Pro (vayu, SM8150).
 *
 * Design invariants:
 *   - Pure C11 freestanding (only <stdint.h>, <stdbool.h>, <stddef.h>; zero libc/stdio/floats).
 *   - Safe for XNU C/C++ (-DKERNEL), libmini (init.c / macos_root.h), macOS 13.4 userland
 *     plugins/daemons, and host ASan+UBSan unit tests (-Wall -Wextra -Werror -Wpedantic).
 *   - Runtime behavioral changes strictly opt-in behind `macos_f46_polish=1` (default 0).
 *   - Zero external controller code, zero hardcoded secrets.
 */
#ifndef VAYU_MAC13_POLISH_F46_LOGIC_H
#define VAYU_MAC13_POLISH_F46_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 0. Slot geometry constants (strictly < HKLAYOUT at sda35@3686399) ----------------------- */

#define VAYU_F46_SLOT_BLOCK_BYTES             4096ULL
#define VAYU_F46_SLOT_MACOS_LBA               3670016ULL
#define VAYU_F46_SLOT_MACOS_MAX_PAYLOAD_BLKS  16382ULL  /* payload blocks strictly < 16383 */
#define VAYU_F46_SLOT_MACOS_MAX_TOTAL_BLKS    16383ULL  /* 1 header + 16382 payload = 16383 */
#define VAYU_F46_HKLAYOUT_LBA                 3686399ULL

static inline bool
vayu_f46_slot_blocks_valid(uint64_t slot_bytes, uint64_t *out_total_blks,
    uint64_t *out_payload_blks, uint64_t *out_last_lba)
{
	if (slot_bytes < VAYU_F46_SLOT_BLOCK_BYTES * 2ULL) {
		return false;
	}
	if ((slot_bytes % VAYU_F46_SLOT_BLOCK_BYTES) != 0ULL) {
		return false;
	}
	uint64_t total_blks = slot_bytes / VAYU_F46_SLOT_BLOCK_BYTES;
	uint64_t payload_blks = total_blks - 1ULL;
	uint64_t last_lba = VAYU_F46_SLOT_MACOS_LBA + total_blks - 1ULL;

	if (out_total_blks != NULL) {
		*out_total_blks = total_blks;
	}
	if (out_payload_blks != NULL) {
		*out_payload_blks = payload_blks;
	}
	if (out_last_lba != NULL) {
		*out_last_lba = last_lba;
	}
	return (payload_blks <= VAYU_F46_SLOT_MACOS_MAX_PAYLOAD_BLKS) &&
	       (total_blks <= VAYU_F46_SLOT_MACOS_MAX_TOTAL_BLKS) &&
	       (last_lba < VAYU_F46_HKLAYOUT_LBA);
}

/* ---- 1. Freestanding string & whole-token boot-arg helpers ----------------------------------- */

static inline size_t
vayu_f46_strlen(const char *s)
{
	size_t n = 0u;
	if (s == NULL) {
		return 0u;
	}
	while (s[n] != '\0') {
		n++;
	}
	return n;
}

static inline bool
vayu_f46_starts_with(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	size_t i = 0u;
	while (prefix[i] != '\0') {
		if (s[i] != prefix[i]) {
			return false;
		}
		i++;
	}
	return true;
}

static inline bool
vayu_f46_contains_substr(const char *haystack, size_t hay_len, const char *needle)
{
	if (haystack == NULL || needle == NULL) {
		return false;
	}
	size_t nlen = vayu_f46_strlen(needle);
	if (nlen == 0u) {
		return true;
	}
	if (nlen > hay_len) {
		return false;
	}
	for (size_t i = 0u; i + nlen <= hay_len; i++) {
		bool eq = true;
		for (size_t j = 0u; j < nlen; j++) {
			if (haystack[i + j] != needle[j]) {
				eq = false;
				break;
			}
		}
		if (eq) {
			return true;
		}
	}
	return false;
}

/*
 * Whole-token boot-arg parser matching `key=VALUE` (or bare `key` -> 1) bounded by
 * whitespace or string edges. Last occurrence wins (matching XNU PE_parse_boot_argn).
 */
static inline bool
vayu_f46_bootarg_u32(const char *bootargs, const char *key, uint32_t *out_val)
{
	if (bootargs == NULL || key == NULL) {
		return false;
	}
	size_t klen = vayu_f46_strlen(key);
	if (klen == 0u) {
		return false;
	}
	bool found = false;
	uint32_t last_val = 0u;
	const char *p = bootargs;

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
		if (tlen < klen) {
			continue;
		}
		bool eq = true;
		for (size_t i = 0u; i < klen; i++) {
			if (tok[i] != key[i]) {
				eq = false;
				break;
			}
		}
		if (!eq) {
			continue;
		}
		if (tlen == klen) {
			found = true;
			last_val = 1u;
		} else if (tok[klen] == '=' && tlen > klen + 1u) {
			uint64_t acc = 0ULL;
			bool digits = true;
			for (size_t i = klen + 1u; i < tlen; i++) {
				char c = tok[i];
				if (c < '0' || c > '9') {
					digits = false;
					break;
				}
				acc = acc * 10ULL + (uint64_t)(c - '0');
				if (acc > 0xFFFFFFFFULL) {
					acc = 0xFFFFFFFFULL;
				}
			}
			if (digits) {
				found = true;
				last_val = (uint32_t)acc;
			}
		}
	}
	if (found && out_val != NULL) {
		*out_val = last_val;
	}
	return found;
}

/* Master F46-11 opt-in switch: `macos_f46_polish=1` (default 0 = exact legacy behavior). */
static inline bool
vayu_f46_polish_enabled(const char *bootargs)
{
	uint32_t v = 0u;
	return vayu_f46_bootarg_u32(bootargs, "macos_f46_polish", &v) && (v != 0u);
}

/* ---- 2. LaunchDaemon & `vayu-wifi-up` Overlay Invariants (Bug #1) ---------------------------- */

enum vayu_f46_exec_class {
	VAYU_F46_EXEC_INVALID           = 0,
	VAYU_F46_EXEC_REDWOOD_STAGED    = 1, /* /redwood/... staged inside resident APFS */
	VAYU_F46_EXEC_SYSTEM_NATIVE     = 2, /* /usr/, /System/, /sbin/, /bin/ */
	VAYU_F46_EXEC_LEGACY_LIB_HAKIOS = 3, /* /Library/HakiOS/bin/... (broken without symlink!) */
};

static inline enum vayu_f46_exec_class
vayu_f46_classify_launchd_exec(const char *exec_path)
{
	if (exec_path == NULL || exec_path[0] != '/') {
		return VAYU_F46_EXEC_INVALID;
	}
	size_t len = vayu_f46_strlen(exec_path);
	if (len < 2u || len >= 512u) {
		return VAYU_F46_EXEC_INVALID;
	}
	/* Reject path traversal or whitespace in ProgramArguments[0] */
	for (size_t i = 0u; i < len; i++) {
		char c = exec_path[i];
		if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
			return VAYU_F46_EXEC_INVALID;
		}
		if (c == '.' && i + 1u < len && exec_path[i + 1u] == '.') {
			return VAYU_F46_EXEC_INVALID;
		}
	}
	if (vayu_f46_starts_with(exec_path, "/redwood/")) {
		return VAYU_F46_EXEC_REDWOOD_STAGED;
	}
	if (vayu_f46_starts_with(exec_path, "/Library/HakiOS/")) {
		return VAYU_F46_EXEC_LEGACY_LIB_HAKIOS;
	}
	if (vayu_f46_starts_with(exec_path, "/usr/") ||
	    vayu_f46_starts_with(exec_path, "/System/") ||
	    vayu_f46_starts_with(exec_path, "/sbin/") ||
	    vayu_f46_starts_with(exec_path, "/bin/")) {
		return VAYU_F46_EXEC_SYSTEM_NATIVE;
	}
	return VAYU_F46_EXEC_INVALID;
}

static inline bool
vayu_f46_plist_references_legacy_wifi_up(const char *plist_buf, size_t plist_len)
{
	return vayu_f46_contains_substr(plist_buf, plist_len, "/Library/HakiOS/bin/vayu-wifi-up");
}

/*
 * Decide whether init (`macos_root.h`) should unlink the stale Data-volume
 * `MACOS_DATA/redwood/share/macos-jobs/wifi/LaunchDaemons/com.hakios.wifi-native.plist`.
 * Leaves `com.apple.airportd.plist` completely untouched.
 *
 * Prune when `macos_f46_polish=1` AND the Data-volume plist exists AND either:
 *   - `f44/LaunchDaemons/com.hakios.wifi-up.plist` is already active (eliminates duplicate
 *     job race AND eliminates `Missing executable: /Library/HakiOS/bin/vayu-wifi-up`), OR
 *   - the Data-volume plist itself points to missing `/Library/HakiOS/bin/vayu-wifi-up`.
 */
static inline bool
vayu_f46_should_prune_stale_wifi_native(bool polish_on, bool f44_wifi_up_active,
    bool data_plist_exists, bool data_plist_legacy_path)
{
	if (!polish_on || !data_plist_exists) {
		return false;
	}
	return f44_wifi_up_active || data_plist_legacy_path;
}

/*
 * Decide whether init (`macos_root.h`) should create compatibility symlink
 * `/Library/HakiOS/bin/vayu-wifi-up -> /redwood/bin/vayu-wifi-up` on the writable Data volume.
 */
static inline bool
vayu_f46_should_create_legacy_wifi_symlink(bool polish_on, bool redwood_bin_exists,
    bool legacy_target_valid)
{
	return polish_on && redwood_bin_exists && !legacy_target_valid;
}

/* ---- 3. `bluetoothd` `libbt_mac_kc.dylib` Non-Interactive Safety Invariant (Bug #2) ---------- */

/*
 * Calling `SecKeychainSetUserInteractionAllowed(false)` inside a `DYLD_INSERT_LIBRARIES`
 * `__attribute__((constructor))` crashes macOS 13.4 `bluetoothd` every 10s with
 * `-[NSString initWithBytes:length:encoding:]: unrecognized selector sent to instance`
 * because Foundation/ObjC categories are not yet initialized when the injected dylib ctor runs.
 * Always defer to lazy first-SecItem* execution (with Foundation linked + @try/@catch guard).
 */
static inline bool
vayu_f46_bt_kc_ctor_allow_security_fw(void)
{
	return false;
}

static inline bool
vayu_f46_bt_kc_should_run_lazy_ui_disable(bool already_disabled)
{
	return !already_disabled;
}

/* ---- 4. Camera DAL (`HakiosCamera.plugin`) CMIO Property & Listener Policy (Bug #3) ---------- */

/* Exact Apple macOS 13.4 SDK CoreMediaIO FourCCs (verified in MacOSX13.3.sdk CMIOHardware*.h) */
#define VAYU_F46_CMIO_SEL_LISTENER_ADDED      0x6C697361u /* 'lisa' kCMIOObjectPropertyListenerAdded */
#define VAYU_F46_CMIO_SEL_LISTENER_REMOVED    0x6C697372u /* 'lisr' kCMIOObjectPropertyListenerRemoved */
#define VAYU_F46_CMIO_SEL_HOG_MODE            0x6F696E6Bu /* 'oink' kCMIODevicePropertyHogMode */
#define VAYU_F46_CMIO_SEL_EXCLUDE_NONDAL      0x69786E61u /* 'ixna' kCMIODevicePropertyExcludeNonDALAccess */
#define VAYU_F46_CMIO_SEL_DEVICE_MASTER       0x706D7374u /* 'pmst' kCMIODevicePropertyDeviceMaster */
#define VAYU_F46_CMIO_SEL_FORMAT_DESC         0x70667420u /* 'pft ' kCMIOStreamPropertyFormatDescription */
#define VAYU_F46_CMIO_SEL_FRAME_RATE          0x6E667274u /* 'nfrt' kCMIOStreamPropertyFrameRate */
#define VAYU_F46_CMIO_ERR_ILLEGAL_OP          1852797029  /* 'nope' kCMIOHardwareIllegalOperationError */

enum vayu_f46_cmio_obj_kind {
	VAYU_F46_CMIO_OBJ_UNKNOWN = 0,
	VAYU_F46_CMIO_OBJ_PLUGIN  = 1,
	VAYU_F46_CMIO_OBJ_DEVICE  = 2,
	VAYU_F46_CMIO_OBJ_STREAM  = 3,
};

static inline bool
vayu_f46_cmio_is_listener_selector(uint32_t sel)
{
	return (sel == VAYU_F46_CMIO_SEL_LISTENER_ADDED) ||
	       (sel == VAYU_F46_CMIO_SEL_LISTENER_REMOVED);
}

static inline bool
vayu_f46_cmio_is_settable_selector(enum vayu_f46_cmio_obj_kind kind, uint32_t sel)
{
	if (kind == VAYU_F46_CMIO_OBJ_UNKNOWN) {
		return false;
	}
	if (vayu_f46_cmio_is_listener_selector(sel)) {
		return true;
	}
	if (kind == VAYU_F46_CMIO_OBJ_DEVICE) {
		return (sel == VAYU_F46_CMIO_SEL_DEVICE_MASTER) ||
		       (sel == VAYU_F46_CMIO_SEL_HOG_MODE) ||
		       (sel == VAYU_F46_CMIO_SEL_EXCLUDE_NONDAL);
	}
	if (kind == VAYU_F46_CMIO_OBJ_STREAM) {
		return (sel == VAYU_F46_CMIO_SEL_FORMAT_DESC) ||
		       (sel == VAYU_F46_CMIO_SEL_FRAME_RATE);
	}
	return false;
}

/*
 * Validate CoreMediaIO HogMode transition:
 *   - cur_hog == -1: req_pid >= 0 claims hog; req_pid < 0 stays -1 (free).
 *   - cur_hog >= 0: req_pid == cur_hog or req_pid < 0 releases to -1;
 *                   different positive pid fails (busy -> caller returns permissions/illegal error).
 */
static inline bool
vayu_f46_cmio_hog_transition(int32_t cur_hog_pid, int32_t req_pid, int32_t *out_next_hog_pid)
{
	int32_t next = cur_hog_pid;
	bool ok = true;

	if (cur_hog_pid < 0) {
		next = (req_pid >= 0) ? req_pid : -1;
	} else if (req_pid < 0 || req_pid == cur_hog_pid) {
		next = -1;
	} else {
		ok = false;
	}
	if (out_next_hog_pid != NULL) {
		*out_next_hog_pid = next;
	}
	return ok;
}

/* ---- 5. CoreAudio HAL (`HakiosAudio.driver`) Format & Clock Seed Invariants (Bug #4) --------- */

#define VAYU_F46_CA_FMT_FLAG_FLOAT           (1u << 0) /* kAudioFormatFlagIsFloat */
#define VAYU_F46_CA_FMT_FLAG_BIG_ENDIAN      (1u << 1) /* kAudioFormatFlagIsBigEndian */
#define VAYU_F46_CA_FMT_FLAG_SIGNED_INT      (1u << 2) /* kAudioFormatFlagIsSignedInteger */
#define VAYU_F46_CA_FMT_FLAG_NON_INTERLEAVED (1u << 5) /* kAudioFormatFlagIsNonInterleaved */

/*
 * Strict LPCM format flag validation for HakiosAudioPlugin.c:
 * Rejects big-endian and non-interleaved streams (which previously bypassed format_supported()
 * and caused raw byte-swapped static in DoIOOperation's 16-bit memcpy fast path!), and validates
 * channel/bit-depth/stride consistency.
 */
static inline bool
vayu_f46_audio_format_flags_valid(uint32_t format_flags, uint32_t bits_per_channel,
    uint32_t bytes_per_frame, uint32_t channels)
{
	if (channels == 0u || channels > 2u) {
		return false;
	}
	if ((format_flags & VAYU_F46_CA_FMT_FLAG_BIG_ENDIAN) != 0u) {
		return false;
	}
	if ((format_flags & VAYU_F46_CA_FMT_FLAG_NON_INTERLEAVED) != 0u) {
		return false;
	}
	bool is_float = (format_flags & VAYU_F46_CA_FMT_FLAG_FLOAT) != 0u;
	bool is_sint  = (format_flags & VAYU_F46_CA_FMT_FLAG_SIGNED_INT) != 0u;
	if (is_float == is_sint) {
		return false; /* Must be strictly one of float or signed integer */
	}
	if (is_float) {
		return (bits_per_channel == 32u) && (bytes_per_frame == 4u * channels);
	}
	if (bits_per_channel == 16u) {
		return bytes_per_frame == 2u * channels;
	}
	if (bits_per_channel == 24u) {
		return bytes_per_frame == 4u * channels;
	}
	return false;
}

/*
 * Monotonic GetZeroTimeStamp clock seed per Apple AudioServerPlugIn.h:
 * Increments on every 0 -> 1 StartIO transition (never returns 0; wraps 0 -> 1 safely).
 */
static inline uint64_t
vayu_f46_audio_next_clock_seed(uint64_t current_seed, uint32_t prev_running)
{
	if (prev_running == 0u) {
		uint64_t next = current_seed + 1ULL;
		return (next == 0ULL) ? 1ULL : next;
	}
	return (current_seed == 0ULL) ? 1ULL : current_seed;
}

/*
 * Overflow-safe integer zero-timestamp calculation (avoids negative drift when now < anchor
 * or zero-division when period_ticks == 0).
 */
static inline void
vayu_f46_audio_calc_zero_ts(uint64_t now, uint64_t anchor, uint64_t period_ticks,
    uint32_t ts_period_frames, uint64_t *out_sample_frames, uint64_t *out_host_time)
{
	uint64_t periods = 0ULL;
	if (now > anchor && period_ticks > 0ULL) {
		periods = (now - anchor) / period_ticks;
	}
	if (out_sample_frames != NULL) {
		*out_sample_frames = periods * (uint64_t)ts_period_frames;
	}
	if (out_host_time != NULL) {
		*out_host_time = anchor + periods * period_ticks;
	}
}

/* ---- 6. Trackpad (`VayuTouchPointer` + `vayu_mac_trackpad.h`) Edge-Case Polish (Bug #5) ------ */

#define VAYU_F46_TP_INERTIA_PAUSE_MAX_US  80000ULL  /* >80 ms finger pause before lift -> no ghost inertia */
#define VAYU_F46_TP_INERTIA_STALL_MAX_US  250000ULL /* >250 ms timer stall -> cancel stale inertia */
#define VAYU_F46_TP_PINCH_MIN_INIT_DIST   40        /* px: ignore accidental pinch when fingers touch closer */

/*
 * Returns true if 2-finger release should enter VMT_INERTIA.
 * Prevents ghost scroll coasting when user paused fingers >= 80 ms before lifting.
 */
static inline bool
vayu_f46_tp_should_launch_inertia(uint64_t now_us, uint64_t vel_window_us,
    int32_t vel_x_q8, int32_t vel_y_q8, int32_t q8_one)
{
	if (q8_one <= 0) {
		return false;
	}
	if (now_us >= vel_window_us && (now_us - vel_window_us) > VAYU_F46_TP_INERTIA_PAUSE_MAX_US) {
		return false;
	}
	int32_t avx = (vel_x_q8 < 0) ? (vel_x_q8 == INT32_MIN ? INT32_MAX : -vel_x_q8) : vel_x_q8;
	int32_t avy = (vel_y_q8 < 0) ? (vel_y_q8 == INT32_MIN ? INT32_MAX : -vel_y_q8) : vel_y_q8;
	return (avx >= q8_one) || (avy >= q8_one);
}

/*
 * Rebase or cancel next_inertia_us after bounded tick batch so VayuTouchPointer::rearm()
 * NEVER schedules a past deadline hot-loop after a kernel scheduling stall.
 */
static inline uint64_t
vayu_f46_tp_rearm_inertia_deadline(uint64_t now_us, uint64_t next_inertia_us,
    uint64_t tick_us, bool *out_cancel)
{
	if (out_cancel != NULL) {
		*out_cancel = false;
	}
	if (tick_us == 0ULL) {
		if (out_cancel != NULL) {
			*out_cancel = true;
		}
		return 0ULL;
	}
	if (next_inertia_us > now_us) {
		return next_inertia_us;
	}
	if ((now_us - next_inertia_us) > VAYU_F46_TP_INERTIA_STALL_MAX_US) {
		if (out_cancel != NULL) {
			*out_cancel = true;
		}
		return 0ULL;
	}
	return now_us + tick_us;
}

/*
 * Two-finger disambiguation: returns true if pinch should win over 2-finger scroll.
 * Prevents accidental zoom misfires when fingers start very close together (<40 px)
 * or when parallel scroll centroid travel clearly dominates spacing drift.
 */
static inline bool
vayu_f46_tp_two_finger_prefers_pinch(int32_t initial_dist_px, int32_t dist_delta_px,
    int32_t centroid_disp_px, int32_t pinch_thresh_px, int32_t scroll_thresh_px)
{
	int32_t add = (dist_delta_px < 0) ?
	    (dist_delta_px == INT32_MIN ? INT32_MAX : -dist_delta_px) : dist_delta_px;
	if (pinch_thresh_px <= 0 || add < pinch_thresh_px) {
		return false;
	}
	if (initial_dist_px < VAYU_F46_TP_PINCH_MIN_INIT_DIST && centroid_disp_px >= scroll_thresh_px) {
		return false;
	}
	/* If centroid moved >= scroll_thresh and exceeds 1.5x the spacing delta, treat as scroll */
	if (scroll_thresh_px > 0 && centroid_disp_px >= scroll_thresh_px &&
	    ((int64_t)centroid_disp_px * 2LL) > ((int64_t)add * 3LL)) {
		return false;
	}
	return true;
}

/* Accurate VayuTouchPointer startup mode string (fixes misleading "absolute" when virtual trackpad is ON). */
static inline const char *
vayu_f46_tp_banner_mode_str(bool vmt_enabled, bool vmt_trackpad_mode, bool vtg_relative)
{
	if (vmt_enabled && vmt_trackpad_mode) {
		return "virtual-trackpad";
	}
	return vtg_relative ? "trackpad" : "absolute";
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_MAC13_POLISH_F46_LOGIC_H */
