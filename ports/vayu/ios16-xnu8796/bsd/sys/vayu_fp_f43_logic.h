/*
 * vayu_fp_f43_logic.h -- Pure freestanding C11 logic for Round F43-11:
 *   Permanently eradicate the i16-f42 Touch ID phantom wrong-finger ("Повторите ввод") bug
 *   on POCO X3 Pro (vayu, Qualcomm SM8150, Goodix GF3626 / gfvayu TA).
 *
 * Components covered (100% freestanding C11, zero libc/Apple/XNU-only headers):
 *   1. TA default resolution (`vayu_fp_ta.c:vayu_fp_ta_init()` + `ta_no_assign_allowed()` +
 *      `vayu_fp.c:fp_ta_start()`):
 *      - Umbrella triggers: `vayu_f20=1` || `vayu_bio_unlock_f41=1` || `vayu_f43=1` ||
 *        (`vayu_fp_gf_real=1` && `vayu_bio=1`).
 *      - When any umbrella trigger is set, defaults `ta_scm`, `ta_region`, `ta_start_enabled`,
 *        `ta_start_cmnlib`, `ta_gf_real_enabled`, `ta_gpfile_mode=2`, `ta_gf_min_tpl=12`,
 *        `ta_gf_raw_errno`, and `ta_no_assign` to ON.
 *      - Explicit `=0` (or `=N`) boot-args (`vayu_fp_ta_scm=0`, `vayu_fp_ta_no_assign=0`,
 *        `vayu_fp_ta_region=0`, `vayu_fp_ta_start=0`, `vayu_fp_ta_cmnlib=0`, `vayu_fp_gf_real=0`,
 *        `vayu_fp_gpfile=0`, `vayu_fp_gf_raw_errno=0`, `vayu_fp_min_tpl=N`) ALWAYS win!
 *   2. Goodix `GF_CMD_*` dispatch table arming (`vayu_fp.c:fp_ta_arm_gf_codes()`):
 *      - Arms exact 0-indexed `1006..1015` when `gf_real` is enabled, else `1007..1016`.
 *      - Preserves any non-zero override already installed by `vayu_fp_ta_codes=...` or
 *        `VAYU_FP_IOC_TA_MAP`.
 *   3. `fp_bio_auth()` / `fp_bio_ids()` TA-unarmed guard (`vayu_fp_f43_route_bio_op()`):
 *      - When `gf_real_enabled && !ta_ready`, routes directly to `ENOTCONN` instead of falling
 *        through to legacy `fp_op_auth()`/`fp_op_id_list()` -> `EINVAL`.
 *   4. `vayu_biod.c` match error classifier (`vayu_fp_f43_classify_auth_rc[_ex]()`):
 *      - Classifies fatal/driver-down/TA-unarmed errors (`-EINVAL`, `-ENOTCONN`, `-EACCES`,
 *        `-ENOTTY`, `-EPERM`, `-ENOSYS`, `-ENODEV`, `-EBADF`, `-ENXIO`, and any unknown negative
 *        errno) as `VAYU_FP_F43_AUTH_FATAL` -> abort match cleanly without emitting
 *        `BK_STATUS_FINGER_ON` or `matchResult:nil` (NO_MATCH).
 *      - Allows silent `faults < 4` retry ONLY for genuine transient Goodix/wake errors
 *        (`-EIO`, `-ETIMEDOUT`, `-EBUSY`, or positive Goodix quality codes `rc > 0`).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_FP_F43_LOGIC_H_
#define _SYS_VAYU_FP_F43_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define VAYU_FP_F43_INLINE static inline __attribute__((unused))
#else
#define VAYU_FP_F43_INLINE static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. TA Default Resolution & `ta_no_assign_allowed` (Explicit `=0` Always Wins)
 * ============================================================================ */

struct vayu_fp_f43_ta_inputs {
	/* Umbrella / trigger boot-args (0 = absent or 0) */
	uint32_t vayu_f20;
	uint32_t vayu_bio_unlock_f41;
	uint32_t vayu_f43;
	uint32_t vayu_fp_gf_real_arg;
	uint32_t vayu_bio;
	uint32_t vayu_f37;

	/* Explicit per-feature boot-args (has_* == true iff PE_parse_boot_argn matched) */
	bool     has_ta_load;
	uint32_t ta_load_arg;

	bool     has_ta_scm;
	uint32_t ta_scm_arg;

	bool     has_ta_region;
	uint32_t ta_region_arg;

	bool     has_ta_start;
	uint32_t ta_start_arg;

	bool     has_ta_cmnlib;
	uint32_t ta_cmnlib_arg;

	bool     has_gf_real;
	uint32_t gf_real_arg;

	bool     has_gpfile;
	uint32_t gpfile_arg;

	bool     has_min_tpl;
	uint32_t min_tpl_arg;

	bool     has_gf_raw_errno;
	uint32_t gf_raw_errno_arg;

	bool     has_no_assign;
	uint32_t no_assign_arg;
};

struct vayu_fp_f43_ta_cfg {
	bool     umbrella_armed;
	bool     ta_load;
	bool     ta_scm;
	bool     ta_region;
	bool     ta_start_enabled;
	bool     ta_start_cmnlib;
	bool     ta_gf_real_enabled;
	uint32_t ta_gpfile_mode;
	uint32_t ta_gf_min_tpl;
	bool     ta_gf_raw_errno;
	bool     ta_no_assign;
};

/*
 * Return true iff any Touch ID TA umbrella trigger is active:
 *   vayu_f20=1 || vayu_bio_unlock_f41=1 || vayu_f43=1 || (vayu_fp_gf_real=1 && vayu_bio=1)
 */
VAYU_FP_F43_INLINE bool
vayu_fp_f43_umbrella_armed(uint32_t vayu_f20, uint32_t vayu_bio_unlock_f41,
    uint32_t vayu_f43, uint32_t vayu_fp_gf_real, uint32_t vayu_bio)
{
	return (vayu_f20 != 0U) ||
	       (vayu_bio_unlock_f41 != 0U) ||
	       (vayu_f43 != 0U) ||
	       (vayu_fp_gf_real != 0U && vayu_bio != 0U);
}

/*
 * Resolve `vayu_fp_ta_no_assign` with explicit `=0`/`=1` override precedence.
 */
VAYU_FP_F43_INLINE bool
vayu_fp_f43_resolve_no_assign(uint32_t vayu_f20, uint32_t vayu_bio_unlock_f41,
    uint32_t vayu_f43, uint32_t vayu_fp_gf_real, uint32_t vayu_bio,
    bool has_explicit_no_assign, uint32_t explicit_no_assign)
{
	if (has_explicit_no_assign) {
		return explicit_no_assign != 0U;
	}
	return vayu_fp_f43_umbrella_armed(vayu_f20, vayu_bio_unlock_f41, vayu_f43,
	    vayu_fp_gf_real, vayu_bio);
}

/*
 * Resolve all TA loader / QSEECOM / Goodix parameters for `vayu_fp_ta_init()`.
 * Explicit `=0` (or `=N`) boot-args ALWAYS override umbrella defaults.
 */
VAYU_FP_F43_INLINE void
vayu_fp_f43_resolve_ta_cfg(const struct vayu_fp_f43_ta_inputs *in,
    struct vayu_fp_f43_ta_cfg *out)
{
	uint32_t gf_real_trigger;

	if (out == NULL) {
		return;
	}
	out->umbrella_armed = false;
	out->ta_load = false;
	out->ta_scm = false;
	out->ta_region = false;
	out->ta_start_enabled = false;
	out->ta_start_cmnlib = false;
	out->ta_gf_real_enabled = false;
	out->ta_gpfile_mode = 0U;
	out->ta_gf_min_tpl = 0U;
	out->ta_gf_raw_errno = false;
	out->ta_no_assign = false;

	if (in == NULL) {
		return;
	}

	gf_real_trigger = in->has_gf_real ? in->gf_real_arg : in->vayu_fp_gf_real_arg;
	out->umbrella_armed = vayu_fp_f43_umbrella_armed(
	    in->vayu_f20, in->vayu_bio_unlock_f41, in->vayu_f43,
	    gf_real_trigger, in->vayu_bio);

	if (out->umbrella_armed) {
		out->ta_scm = true;
		out->ta_region = true;
		out->ta_start_enabled = true;
		out->ta_start_cmnlib = true;
		out->ta_gf_real_enabled = true;
		out->ta_gpfile_mode = 2U;
		out->ta_gf_min_tpl = 12U;
		out->ta_gf_raw_errno = true;
		out->ta_no_assign = true;
	}

	if (in->vayu_f37 != 0U) {
		out->ta_gf_min_tpl = 18U;
	}

	/* Explicit boot-args ALWAYS win, including explicit `=0` overrides back to OFF */
	if (in->has_ta_load) {
		out->ta_load = (in->ta_load_arg != 0U);
	}
	if (in->has_ta_scm) {
		out->ta_scm = (in->ta_scm_arg != 0U);
	}
	if (in->has_ta_region) {
		out->ta_region = (in->ta_region_arg != 0U);
	}
	if (in->has_ta_start) {
		out->ta_start_enabled = (in->ta_start_arg != 0U);
	}
	if (in->has_ta_cmnlib) {
		out->ta_start_cmnlib = (in->ta_cmnlib_arg != 0U);
	}
	if (in->has_gf_real) {
		out->ta_gf_real_enabled = (in->gf_real_arg != 0U);
	}
	if (in->has_gpfile) {
		out->ta_gpfile_mode = in->gpfile_arg;
	}
	if (in->has_min_tpl) {
		out->ta_gf_min_tpl = in->min_tpl_arg;
	}
	if (in->has_gf_raw_errno) {
		out->ta_gf_raw_errno = (in->gf_raw_errno_arg != 0U);
	}
	if (in->has_no_assign) {
		out->ta_no_assign = (in->no_assign_arg != 0U);
	}
}

/* ============================================================================
 * 2. Goodix `GF_CMD_*` Dispatch Table Arming (Override-Preserving)
 * ============================================================================ */

/* Exact 0-indexed GF_CMD_* IDs verified from gfvayu.b04 + Android logcat */
#define VAYU_FP_F43_GF_CMD_PRE_ENROLL       1006U
#define VAYU_FP_F43_GF_CMD_ENROLL           1007U
#define VAYU_FP_F43_GF_CMD_POST_ENROLL      1008U
#define VAYU_FP_F43_GF_CMD_CANCEL           1009U
#define VAYU_FP_F43_GF_CMD_AUTHENTICATE     1010U
#define VAYU_FP_F43_GF_CMD_GET_AUTH_ID      1011U
#define VAYU_FP_F43_GF_CMD_SAVE             1012U
#define VAYU_FP_F43_GF_CMD_REMOVE           1013U
#define VAYU_FP_F43_GF_CMD_SET_ACTIVE_GROUP 1014U
#define VAYU_FP_F43_GF_CMD_ENUMERATE        1015U

/* Legacy 1-indexed fallback IDs when vayu_fp_gf_real=0 */
#define VAYU_FP_F43_LEG_CMD_PRE_ENROLL       1007U
#define VAYU_FP_F43_LEG_CMD_ENROLL           1008U
#define VAYU_FP_F43_LEG_CMD_POST_ENROLL      1009U
#define VAYU_FP_F43_LEG_CMD_CANCEL           1010U
#define VAYU_FP_F43_LEG_CMD_AUTHENTICATE     1011U
#define VAYU_FP_F43_LEG_CMD_GET_AUTH_ID      1012U
#define VAYU_FP_F43_LEG_CMD_SAVE             1013U
#define VAYU_FP_F43_LEG_CMD_REMOVE           1014U
#define VAYU_FP_F43_LEG_CMD_SET_ACTIVE_GROUP 1015U
#define VAYU_FP_F43_LEG_CMD_ENUMERATE        1016U

struct vayu_fp_f43_gf_cmd_slot {
	uint32_t op_index;
	uint32_t gf_real_code;
	uint32_t legacy_code;
};

/*
 * Arm one dispatch code slot: preserves any non-zero override installed by
 * `vayu_fp_ta_codes=...` or `VAYU_FP_IOC_TA_MAP`, otherwise fills `gf_real_code`
 * (1006..1015) when `gf_real` is true or `legacy_code` (1007..1016) when false.
 */
VAYU_FP_F43_INLINE uint32_t
vayu_fp_f43_arm_code_slot(uint32_t current_code, bool gf_real,
    uint32_t gf_real_code, uint32_t legacy_code)
{
	if (current_code != 0U) {
		return current_code;
	}
	return gf_real ? gf_real_code : legacy_code;
}

/*
 * Arm an array of dispatch codes using `slots[0..slot_count-1]`.
 * Returns the number of previously-zero slots populated.
 */
VAYU_FP_F43_INLINE uint32_t
vayu_fp_f43_arm_gf_codes(uint32_t *codes, size_t code_count, bool gf_real,
    const struct vayu_fp_f43_gf_cmd_slot *slots, size_t slot_count)
{
	uint32_t armed = 0U;

	if (codes == NULL || slots == NULL) {
		return 0U;
	}
	for (size_t i = 0U; i < slot_count; i++) {
		uint32_t op = slots[i].op_index;
		if ((size_t)op >= code_count) {
			continue;
		}
		if (codes[op] == 0U) {
			codes[op] = vayu_fp_f43_arm_code_slot(
			    codes[op], gf_real,
			    slots[i].gf_real_code, slots[i].legacy_code);
			armed++;
		}
	}
	return armed;
}

/* ============================================================================
 * 3. `fp_bio_auth()` / `fp_bio_ids()` Routing Guard (No Legacy EINVAL Fallthrough)
 * ============================================================================ */

enum vayu_fp_f43_bio_route {
	VAYU_FP_F43_ROUTE_LEGACY   = 0, /* !gf_real: legacy fp_op_auth / fp_op_id_list */
	VAYU_FP_F43_ROUTE_GF_REAL  = 1, /* gf_real && ta_ready: real Goodix TA path */
	VAYU_FP_F43_ROUTE_ENOTCONN = 2  /* gf_real && !ta_ready: return ENOTCONN directly */
};

VAYU_FP_F43_INLINE enum vayu_fp_f43_bio_route
vayu_fp_f43_route_bio_op(bool gf_real_enabled, bool ta_ready)
{
	if (!gf_real_enabled) {
		return VAYU_FP_F43_ROUTE_LEGACY;
	}
	return ta_ready ? VAYU_FP_F43_ROUTE_GF_REAL : VAYU_FP_F43_ROUTE_ENOTCONN;
}

/* ============================================================================
 * 4. `vayu_biod.c` Auth Result Classifier (Fatal vs Real Transient vs No-Match)
 * ============================================================================ */

enum vayu_fp_f43_auth_action {
	VAYU_FP_F43_AUTH_OK         = 0, /* rc == 0 */
	VAYU_FP_F43_AUTH_NO_MATCH   = 1, /* rc == -ENOENT: genuine wrong finger / edge */
	VAYU_FP_F43_AUTH_WAIT_AGAIN = 2, /* rc == -EAGAIN: timeout with no touch; keep waiting */
	VAYU_FP_F43_AUTH_CANCELED   = 3, /* rc == -ECANCELED: operation cancelled */
	VAYU_FP_F43_AUTH_TRANSIENT  = 4, /* -EIO, -ETIMEDOUT, -EBUSY, or positive Goodix quality code */
	VAYU_FP_F43_AUTH_FATAL      = 5  /* -EINVAL, -ENOTCONN, -EACCES, -ENOTTY, -EPERM, -ENOSYS, -ENODEV, -EBADF, -ENXIO, or unknown <0 */
};

/*
 * Portable errno table so freestanding & cross-OS tests can verify both host
 * (Linux) and target (Darwin/XNU) errno numbers without OS headers.
 */
struct vayu_fp_f43_errno_map {
	int32_t e_noent;
	int32_t e_again;
	int32_t e_canceled;
	int32_t e_io;
	int32_t e_timedout;
	int32_t e_busy;
	int32_t e_inval;
	int32_t e_notconn;
	int32_t e_acces;
	int32_t e_notty;
	int32_t e_perm;
	int32_t e_nosys;
	int32_t e_nodev;
	int32_t e_badf;
	int32_t e_nxio;
};

VAYU_FP_F43_INLINE enum vayu_fp_f43_auth_action
vayu_fp_f43_classify_auth_rc_ex(int32_t rc, const struct vayu_fp_f43_errno_map *e)
{
	if (rc == 0) {
		return VAYU_FP_F43_AUTH_OK;
	}
	/* Positive Goodix TA quality codes (e.g., 1094..1099) are transient capture errors */
	if (rc > 0) {
		return VAYU_FP_F43_AUTH_TRANSIENT;
	}
	if (e == NULL) {
		return VAYU_FP_F43_AUTH_FATAL;
	}

	/* Guard against INT32_MIN negation UB */
	if (rc == (-2147483647 - 1)) {
		return VAYU_FP_F43_AUTH_FATAL;
	}
	int32_t err = -rc;

	/* Explicit fatal / driver-down / TA-unarmed errors: NEVER rewrite to -ENOENT */
	if (err == e->e_inval ||
	    err == e->e_notconn ||
	    err == e->e_acces ||
	    err == e->e_notty ||
	    err == e->e_perm ||
	    err == e->e_nosys ||
	    err == e->e_nodev ||
	    err == e->e_badf ||
	    err == e->e_nxio) {
		return VAYU_FP_F43_AUTH_FATAL;
	}

	if (err == e->e_noent) {
		return VAYU_FP_F43_AUTH_NO_MATCH;
	}
	if (err == e->e_again) {
		return VAYU_FP_F43_AUTH_WAIT_AGAIN;
	}
	if (err == e->e_canceled) {
		return VAYU_FP_F43_AUTH_CANCELED;
	}

	/* Strictly allowlisted real Goodix/wake transient errors */
	if (err == e->e_io ||
	    err == e->e_timedout ||
	    err == e->e_busy) {
		return VAYU_FP_F43_AUTH_TRANSIENT;
	}

	/* Fail-safe: any other negative kernel errno is fatal, never a phantom wrong finger */
	return VAYU_FP_F43_AUTH_FATAL;
}

#if defined(ENOENT) && defined(EAGAIN) && defined(ECANCELED) && \
    defined(EIO) && defined(ETIMEDOUT) && defined(EBUSY) && \
    defined(EINVAL) && defined(ENOTCONN) && defined(EACCES) && \
    defined(ENOTTY) && defined(EPERM) && defined(ENOSYS) && \
    defined(ENODEV) && defined(EBADF) && defined(ENXIO)
VAYU_FP_F43_INLINE enum vayu_fp_f43_auth_action
vayu_fp_f43_classify_auth_rc(int32_t rc)
{
	static const struct vayu_fp_f43_errno_map platform_map = {
		.e_noent    = ENOENT,
		.e_again    = EAGAIN,
		.e_canceled = ECANCELED,
		.e_io       = EIO,
		.e_timedout = ETIMEDOUT,
		.e_busy     = EBUSY,
		.e_inval    = EINVAL,
		.e_notconn  = ENOTCONN,
		.e_acces    = EACCES,
		.e_notty    = ENOTTY,
		.e_perm     = EPERM,
		.e_nosys    = ENOSYS,
		.e_nodev    = ENODEV,
		.e_badf     = EBADF,
		.e_nxio     = ENXIO,
	};
	return vayu_fp_f43_classify_auth_rc_ex(rc, &platform_map);
}
#endif

/*
 * Bounded silent retry decision for `vayu_biod.c` match loop.
 * Returns true iff `rc` is transient, `sleep_fix` is active, and `faults < 4`.
 */
VAYU_FP_F43_INLINE bool
vayu_fp_f43_should_silent_retry(enum vayu_fp_f43_auth_action action,
    bool extend_enroll, bool sleep_fix, uint32_t faults)
{
	return !extend_enroll &&
	       action == VAYU_FP_F43_AUTH_TRANSIENT &&
	       sleep_fix &&
	       faults < 4U;
}

#ifdef __cplusplus
}
#endif

#endif /* _SYS_VAYU_FP_F43_LOGIC_H_ */
