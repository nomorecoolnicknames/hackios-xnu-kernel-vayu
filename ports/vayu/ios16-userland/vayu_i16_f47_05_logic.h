/*
 * vayu_i16_f47_05_logic.h -- Pure freestanding C11/C++17 logic for Track F47-05
 *   on POCO X3 Pro (vayu, Qualcomm SM8150, HakiOS iOS 16.5 / 20F66):
 *
 *   PART A -- com.apple.nfcd Zero-Respawn Fix (opt-in vayu_nfc_nodl_loop=1, def 0):
 *     Root cause proven by iOS 16.5 20F66 disassembly:
 *       1. libNFC_HAL!_NFHardwareGPIOSetDownloadRequest (0x1f51f0968 -> 0x1f51e8e08)
 *          invokes IOKit!_IOConnectCallScalarMethod via an intra-dyld-shared-cache
 *          direct branch island (0x1fa82bf6c), bypassing __DATA,__interpose.
 *       2. After MiniAppleStockholm refuses SetDownloadRequest(1) with
 *          kIOReturnNotPermitted, libNFC_HAL!_phOsalNfc_RaiseExceptionWithDescription
 *          (0x1f51faa6c: mov w0, #1; 0x1f51faa70: bl 0x1fa82c22c) -- and similarly
 *          libPN548_API (0x1f13f1bf0) -- invokes libsystem_c!_exit(1) (0x18dc443cc)
 *          via an intra-shared-cache direct branch island, bypassing __DATA,__interpose
 *          of exit().
 *       3. libsystem_c!_exit (0x18dc443e4) ALWAYS runs __cxa_finalize (all atexit()
 *          handlers) before calling libsystem_kernel!__exit(status).
 *     Fix:
 *       - Track -[NFDriverWrapper openSession:error:] entry/exit (ObjC swizzle in
 *         main executable nfcd) plus __DATA,__interpose on IOConnectCallScalarMethod,
 *         IOConnectCallMethod, exit, and _exit.
 *       - Register an atexit() handler that cleanly parks nfcd (re-arming SIGTERM/
 *         SIGINT for clean _exit(0)) whenever exit(1) fires during or shortly after
 *         driver open / SetDownloadRequest(1) refusal, yielding 0 respawns.
 *     HARD HARDWARE SAFETY INVARIANT:
 *       - PN553 Download Mode remains 100% IMPOSSIBLE (SetDownloadRequest(1) is
 *         ALWAYS refused with kIOReturnNotPermitted; DWL_REQ is NEVER raised).
 *
 *   PART B -- Camera Flash Pre-Capture Settle & Real EXIF (R46-06 P1):
 *     1. Opt-in vayu_cam_flash_settle=1 (default 0): after PM8150L flash pulse ON
 *        (torch_flash_set 500 permille / 500 ms cap), skip pre-flash frames until
 *        elapsed >= 120 ms AND frames_skipped >= 2, bounded by a 400 ms safety
 *        timeout (< 500 ms hardware hold cap), then capture still and turn flash OFF.
 *     2. Real EXIF IFD0 0x0112 Orientation mapped from stream DeviceOrientation
 *        (1/3/6/8, default 1) and Exif IFD 0x9209 Flash tag (0x0019 fired /
 *        0x0010 off), in strictly ascending TIFF IFD tag order.
 *
 * Zero libc / Apple / XNU-only dependencies; every function is static inline.
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_I16_F47_05_LOGIC_H_
#define _SYS_VAYU_I16_F47_05_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define VAYU_F47_05_INLINE static inline __attribute__((unused))
#else
#define VAYU_F47_05_INLINE static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 0. Freestanding Boot-Arg Parser (last-wins, exact token boundaries)
 * ============================================================================ */

VAYU_F47_05_INLINE bool
vayu_f47_05_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/*
 * Parse unsigned integer boot-arg `key=<val>` (decimal or 0x hex) from
 * `bootargs`. Last matching token wins (matching XNU PE_parse_boot_argn).
 * Bare `key` without `=` is ignored; returns `def_val` when absent or malformed.
 */
VAYU_F47_05_INLINE uint32_t
vayu_f47_05_parse_bootarg_u32(const char *bootargs, const char *key, uint32_t def_val)
{
	if (bootargs == NULL || key == NULL || key[0] == '\0') {
		return def_val;
	}
	size_t klen = 0;
	while (key[klen] != '\0') {
		klen++;
	}

	uint32_t result = def_val;
	const char *p = bootargs;
	while (*p != '\0') {
		while (*p != '\0' && vayu_f47_05_is_space(*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && !vayu_f47_05_is_space(*p)) {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen <= klen + 1u || tok[klen] != '=') {
			continue;
		}
		bool match = true;
		for (size_t i = 0; i < klen; i++) {
			if (tok[i] != key[i]) {
				match = false;
				break;
			}
		}
		if (!match) {
			continue;
		}

		const char *vp = tok + klen + 1u;
		const char *vend = p;
		uint32_t base = 10u;
		if ((size_t)(vend - vp) > 2u && vp[0] == '0' && (vp[1] == 'x' || vp[1] == 'X')) {
			base = 16u;
			vp += 2;
		}
		if (vp >= vend) {
			continue;
		}
		uint64_t acc = 0;
		bool valid = true;
		while (vp < vend) {
			char c = *vp++;
			uint32_t d;
			if (c >= '0' && c <= '9') {
				d = (uint32_t)(c - '0');
			} else if (base == 16u && c >= 'a' && c <= 'f') {
				d = 10u + (uint32_t)(c - 'a');
			} else if (base == 16u && c >= 'A' && c <= 'F') {
				d = 10u + (uint32_t)(c - 'A');
			} else {
				valid = false;
				break;
			}
			acc = acc * (uint64_t)base + (uint64_t)d;
			if (acc > 0xffffffffULL) {
				acc = 0xffffffffULL;
			}
		}
		if (valid) {
			result = (uint32_t)acc;
		}
	}
	return result;
}

/* ============================================================================
 * 1. PART A: com.apple.nfcd Zero-Respawn Gate (vayu_nfc_nodl_loop=1, def 0)
 * ============================================================================ */

#define VAYU_F47_05_STOCKHOLM_SEL_DL_REQ       1u
#define VAYU_F47_05_IORETURN_NOT_PERMITTED     ((int32_t)0xe00002e2u)
#define VAYU_F47_05_NFCD_PARK_WINDOW_US        10000000ULL /* 10 s after refusal/open failure */
#define VAYU_F47_05_NFCD_OPEN_ACTIVE_WINDOW_US 30000000ULL /* 30 s max active openSession span */

enum vayu_f47_05_nfcd_park_reason {
	VAYU_F47_05_NFCD_PARK_NONE             = 0,
	VAYU_F47_05_NFCD_PARK_DL_REFUSAL       = 1,
	VAYU_F47_05_NFCD_PARK_OPEN_IN_PROGRESS = 2,
	VAYU_F47_05_NFCD_PARK_OPEN_FAILURE     = 3
};

struct vayu_f47_05_nfcd_state {
	uint32_t dl_refusals;
	uint64_t last_dl_refusal_us;
	uint32_t open_depth;
	uint64_t last_open_enter_us;
	uint32_t open_failures;
	uint64_t last_open_failure_us;
	uint64_t last_open_rc;
	bool     clean_exit_requested;
	uint64_t park_window_us;
	uint64_t open_window_us;
};

/*
 * Hard hardware safety invariant: PN553 Download Mode is ALWAYS impossible.
 */
VAYU_F47_05_INLINE bool
vayu_f47_05_nfcd_pn553_dl_allowed(void)
{
	return false;
}

VAYU_F47_05_INLINE void
vayu_f47_05_nfcd_state_init(struct vayu_f47_05_nfcd_state *st)
{
	if (st == NULL) {
		return;
	}
	st->dl_refusals          = 0u;
	st->last_dl_refusal_us   = 0ULL;
	st->open_depth           = 0u;
	st->last_open_enter_us   = 0ULL;
	st->open_failures        = 0u;
	st->last_open_failure_us = 0ULL;
	st->last_open_rc         = 0ULL;
	st->clean_exit_requested = false;
	st->park_window_us       = VAYU_F47_05_NFCD_PARK_WINDOW_US;
	st->open_window_us       = VAYU_F47_05_NFCD_OPEN_ACTIVE_WINDOW_US;
}

VAYU_F47_05_INLINE bool
vayu_f47_05_nfcd_is_dl_refusal(uint32_t selector, const uint64_t *scalar_in,
    uint32_t scalar_cnt, int32_t kr)
{
	return selector == VAYU_F47_05_STOCKHOLM_SEL_DL_REQ &&
	       scalar_in != NULL && scalar_cnt >= 1u &&
	       scalar_in[0] != 0ULL &&
	       kr == VAYU_F47_05_IORETURN_NOT_PERMITTED;
}

VAYU_F47_05_INLINE void
vayu_f47_05_nfcd_note_dl_refusal(struct vayu_f47_05_nfcd_state *st, uint64_t now_us)
{
	if (st == NULL) {
		return;
	}
	st->dl_refusals++;
	st->last_dl_refusal_us = now_us;
}

VAYU_F47_05_INLINE void
vayu_f47_05_nfcd_on_open_enter(struct vayu_f47_05_nfcd_state *st, uint64_t now_us)
{
	if (st == NULL) {
		return;
	}
	st->open_depth++;
	st->last_open_enter_us = now_us;
}

VAYU_F47_05_INLINE void
vayu_f47_05_nfcd_on_open_exit(struct vayu_f47_05_nfcd_state *st, uint64_t rc, uint64_t now_us)
{
	if (st == NULL) {
		return;
	}
	if (st->open_depth > 0u) {
		st->open_depth--;
	}
	st->last_open_rc = rc;
	if (rc != 0ULL) {
		st->open_failures++;
		st->last_open_failure_us = now_us;
	}
}

VAYU_F47_05_INLINE void
vayu_f47_05_nfcd_note_clean_exit(struct vayu_f47_05_nfcd_state *st)
{
	if (st == NULL) {
		return;
	}
	st->clean_exit_requested = true;
}

VAYU_F47_05_INLINE enum vayu_f47_05_nfcd_park_reason
vayu_f47_05_nfcd_eval_common(const struct vayu_f47_05_nfcd_state *st,
    uint64_t now_us, uint32_t nodl_loop_enabled, bool sigterm_seen)
{
	if (st == NULL || nodl_loop_enabled == 0u || sigterm_seen || st->clean_exit_requested) {
		return VAYU_F47_05_NFCD_PARK_NONE;
	}
	if (st->dl_refusals > 0u && now_us >= st->last_dl_refusal_us &&
	    (now_us - st->last_dl_refusal_us) <= st->park_window_us) {
		return VAYU_F47_05_NFCD_PARK_DL_REFUSAL;
	}
	if (st->open_depth > 0u && now_us >= st->last_open_enter_us &&
	    (now_us - st->last_open_enter_us) <= st->open_window_us) {
		return VAYU_F47_05_NFCD_PARK_OPEN_IN_PROGRESS;
	}
	if (st->open_failures > 0u && now_us >= st->last_open_failure_us &&
	    (now_us - st->last_open_failure_us) <= st->park_window_us) {
		return VAYU_F47_05_NFCD_PARK_OPEN_FAILURE;
	}
	return VAYU_F47_05_NFCD_PARK_NONE;
}

/*
 * Decision helper for exit(status) / _exit(status) interpose hooks.
 * Clean exit(0) / _exit(0) is NEVER parked.
 */
VAYU_F47_05_INLINE enum vayu_f47_05_nfcd_park_reason
vayu_f47_05_nfcd_eval_park_exit(const struct vayu_f47_05_nfcd_state *st,
    int exit_status, uint64_t now_us, uint32_t nodl_loop_enabled, bool sigterm_seen)
{
	if (exit_status == 0) {
		return VAYU_F47_05_NFCD_PARK_NONE;
	}
	return vayu_f47_05_nfcd_eval_common(st, now_us, nodl_loop_enabled, sigterm_seen);
}

/*
 * Decision helper for the atexit() catch-all handler that intercepts direct
 * intra-dyld-shared-cache calls to libsystem_c!_exit(1) (such as
 * libNFC_HAL!_phOsalNfc_RaiseExceptionWithDescription @ 0x1f51faa70).
 */
VAYU_F47_05_INLINE enum vayu_f47_05_nfcd_park_reason
vayu_f47_05_nfcd_eval_park_atexit(const struct vayu_f47_05_nfcd_state *st,
    uint64_t now_us, uint32_t nodl_loop_enabled, bool sigterm_seen)
{
	return vayu_f47_05_nfcd_eval_common(st, now_us, nodl_loop_enabled, sigterm_seen);
}

VAYU_F47_05_INLINE const char *
vayu_f47_05_nfcd_park_reason_str(enum vayu_f47_05_nfcd_park_reason r)
{
	switch (r) {
	case VAYU_F47_05_NFCD_PARK_DL_REFUSAL:
		return "SetDownloadRequest(1)-refusal";
	case VAYU_F47_05_NFCD_PARK_OPEN_IN_PROGRESS:
		return "NFDriverWrapper-openSession-in-progress";
	case VAYU_F47_05_NFCD_PARK_OPEN_FAILURE:
		return "NFDriverWrapper-openSession-failure";
	case VAYU_F47_05_NFCD_PARK_NONE:
	default:
		return "none";
	}
}

/* ============================================================================
 * 2. PART B.1: Camera Flash Pre-Capture Settle (vayu_cam_flash_settle=1, def 0)
 * ============================================================================ */

#define VAYU_F47_05_FLASH_SETTLE_MIN_MS      120u /* >= 120 ms after LED ON */
#define VAYU_F47_05_FLASH_SETTLE_MIN_FRAMES  2u   /* >= 2 pre-flash frames skipped */
#define VAYU_F47_05_FLASH_SETTLE_TIMEOUT_MS  400u /* safety cap (< 500 ms PM8150L hold cap) */

VAYU_F47_05_INLINE bool
vayu_f47_05_cam_flash_settle_enabled(const char *bootargs)
{
	return vayu_f47_05_parse_bootarg_u32(bootargs, "vayu_cam_flash_settle", 0u) != 0u;
}

/*
 * Returns true when the current frame is settled enough to capture the still
 * (or when settle gating is disabled / flash is not active / safety timeout hit).
 */
VAYU_F47_05_INLINE bool
vayu_f47_05_flash_settle_ready(bool settle_enabled, bool flash_active,
    uint64_t flash_armed_at_ms, uint64_t now_ms, uint32_t frames_skipped)
{
	if (!settle_enabled || !flash_active || flash_armed_at_ms == 0ULL) {
		return true;
	}
	uint64_t elapsed_ms = (now_ms >= flash_armed_at_ms) ? (now_ms - flash_armed_at_ms) : 0ULL;
	if (elapsed_ms >= (uint64_t)VAYU_F47_05_FLASH_SETTLE_TIMEOUT_MS) {
		return true;
	}
	return (elapsed_ms >= (uint64_t)VAYU_F47_05_FLASH_SETTLE_MIN_MS) &&
	       (frames_skipped >= VAYU_F47_05_FLASH_SETTLE_MIN_FRAMES);
}

/*
 * Stateful worker-loop helper: returns true if this still-candidate frame must
 * be skipped (and increments *frames_skipped_inout); returns false when settled.
 */
VAYU_F47_05_INLINE bool
vayu_f47_05_flash_settle_should_skip(bool settle_enabled, bool flash_active,
    uint64_t flash_armed_at_ms, uint64_t now_ms, uint32_t *frames_skipped_inout)
{
	uint32_t skipped = (frames_skipped_inout != NULL) ? *frames_skipped_inout : 0u;
	if (vayu_f47_05_flash_settle_ready(settle_enabled, flash_active,
	    flash_armed_at_ms, now_ms, skipped)) {
		return false;
	}
	if (frames_skipped_inout != NULL && *frames_skipped_inout < 0xffffffffu) {
		(*frames_skipped_inout)++;
	}
	return true;
}

/* ============================================================================
 * 3. PART B.2: Real EXIF Orientation (IFD0 0x0112) & Flash (Exif IFD 0x9209)
 * ============================================================================ */

#define VAYU_F47_05_EXIF_TAG_ORIENTATION  0x0112u
#define VAYU_F47_05_EXIF_TAG_FLASH        0x9209u

#define VAYU_F47_05_EXIF_ORIENT_NORMAL    1u /* 0 deg   (LandscapeLeft) */
#define VAYU_F47_05_EXIF_ORIENT_ROT180    3u /* 180 deg (LandscapeRight) */
#define VAYU_F47_05_EXIF_ORIENT_ROT90CW   6u /* 90 CW   (Portrait) */
#define VAYU_F47_05_EXIF_ORIENT_ROT270CW  8u /* 270 CW  (PortraitUpsideDown) */

#define VAYU_F47_05_EXIF_FLASH_OFF        0x0010u /* Flash did not fire, compulsory suppression */
#define VAYU_F47_05_EXIF_FLASH_FIRED      0x0019u /* Flash fired, compulsory flash mode */

/*
 * Map FigCaptureStream DeviceOrientation property to TIFF/EXIF 0x0112 Orientation:
 *   - iOS UIDeviceOrientation enum:
 *       1 (Portrait)           -> 6 (Rotate 90 CW)
 *       2 (PortraitUpsideDown) -> 8 (Rotate 270 CW)
 *       3 (LandscapeLeft)      -> 1 (Normal / 0 deg)
 *       4 (LandscapeRight)     -> 3 (Rotate 180)
 *   - Degree values (if passed directly):
 *       0 -> 1, 90 -> 6, 180 -> 3, 270 -> 8
 *   - Unknown / unset (0, 5 FaceUp, 6 FaceDown, other) -> 1 (safe default)
 */
VAYU_F47_05_INLINE uint16_t
vayu_f47_05_device_orient_to_exif(int device_orientation)
{
	switch (device_orientation) {
	case 1:
	case 90:
		return VAYU_F47_05_EXIF_ORIENT_ROT90CW;
	case 2:
	case 270:
		return VAYU_F47_05_EXIF_ORIENT_ROT270CW;
	case 3:
	case 0:
		return VAYU_F47_05_EXIF_ORIENT_NORMAL;
	case 4:
	case 180:
		return VAYU_F47_05_EXIF_ORIENT_ROT180;
	default:
		return VAYU_F47_05_EXIF_ORIENT_NORMAL;
	}
}

/*
 * Sanitize an EXIF 0x0112 Orientation value (ensures legacy 0-initialized
 * struct isp_exif stays EXIF-valid Orientation=1).
 */
VAYU_F47_05_INLINE uint16_t
vayu_f47_05_exif_orientation_sanitize(uint16_t exif_orientation)
{
	switch (exif_orientation) {
	case VAYU_F47_05_EXIF_ORIENT_NORMAL:
	case VAYU_F47_05_EXIF_ORIENT_ROT180:
	case VAYU_F47_05_EXIF_ORIENT_ROT90CW:
	case VAYU_F47_05_EXIF_ORIENT_ROT270CW:
		return exif_orientation;
	default:
		return VAYU_F47_05_EXIF_ORIENT_NORMAL;
	}
}

/*
 * EXIF 2.30 tag 0x9209 Flash SHORT value:
 *   0x0019 = Flash fired, compulsory flash mode
 *   0x0010 = Flash did not fire, compulsory flash suppression
 */
VAYU_F47_05_INLINE uint16_t
vayu_f47_05_exif_flash_tag(bool flash_fired)
{
	return flash_fired ? VAYU_F47_05_EXIF_FLASH_FIRED : VAYU_F47_05_EXIF_FLASH_OFF;
}

#ifdef __cplusplus
}
#endif

#endif /* _SYS_VAYU_I16_F47_05_LOGIC_H_ */
