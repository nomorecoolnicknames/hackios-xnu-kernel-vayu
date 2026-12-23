/*
 * vayu_fp_f46_logic.h -- Pure freestanding C11/C++17 Touch ID logic & 'P'-group ABI
 *   for Track F46-03 on POCO X3 Pro (vayu, Qualcomm SM8150, Goodix GF3626 / gfvayu app 0x3)
 *   targeting iOS 27 (24A446, XNU-12377 vayu-shared) + arm64e vayu_biod.
 *
 * Zero libc / Apple / XNU-only dependencies. Compiles cleanly under:
 *   - C11 freestanding (-std=c11 -ffreestanding -Wall -Wextra -Werror -Wpedantic)
 *   - C++17 (-std=c++17 -Wall -Wextra -Werror -Wpedantic)
 *
 * Delivers:
 *   1. Exact 'P'-group biometric ioctl binary ABI (120-byte struct vayu_fp_info,
 *      1552-byte struct vayu_fp_ids, 80-byte struct vayu_fp_enroll, 36-byte struct vayu_fp_auth,
 *      16-byte struct vayu_fp_cancel, 24-byte struct vayu_fp_remove, 4128-byte capture,
 *      24-byte struct vayu_fp_detect) with zero struct-name collision against i27's
 *      legacy 'F'-group struct vayu_fp_capture (40 B) and struct vayu_fp_event (80 B).
 *   2. Opt-in boot-arg resolver (`vayu_fp_bio_ta=1`, `vayu_fp_f45=1`, default OFF; explicit
 *      `=0` ALWAYS wins over umbrellas `vayu_f46=1` / `vayu_f45=1` / `vayu_bio27=1`).
 *   3. All 7 F45-01 hardware & TrustZone safety invariants:
 *        (1) 2-sample GPIO 120 (TLMM SOUTH, active-HIGH) rising-edge debounce + stuck-HIGH detector
 *        (2) Mandatory finger-lift (`WAIT_LIFT`) gate before arming & after match/mismatch/cancel
 *        (3) All-0x00 / all-0xFF SPI / DMA / SFS bus-garbage rejection
 *        (4) `GF_CMD_IRQ` multi-step accumulator preserving valid `fid` across `CLEAR_IRQ`/`PROCESS`
 *            passes and preventing `best_fid=0` freeze & `ta_rc_err` poisoning
 *        (5) Clean-air FDT drift storm detector & `gf_fdt_base.so` auto-recalibration trigger
 *        (6) Late-mount GPFILE `GF_CMD_SET_ACTIVE_GROUP(0)` template reload decision
 *        (7) Strict zero-phantom-`ENOENT` `vayu_biod` classifier (Darwin/XNU + Linux errno portable)
 *   4. `vayu_fp_f46_bio_info_build()` truth-table builder for the 120-byte `struct vayu_fp_info`.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_FP_F46_LOGIC_H_
#define _SYS_VAYU_FP_F46_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define VAYU_FP_F46_INLINE static inline __attribute__((unused))
#else
#define VAYU_FP_F46_INLINE static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Exact 'P'-Group Biometric Ioctl Binary ABI (100% compatible with i16 vayu_biod)
 * ============================================================================ */

#ifndef VAYU_FP_BIO_IOC_VOID
#define VAYU_FP_BIO_IOC_VOID    0x20000000u
#define VAYU_FP_BIO_IOC_OUT     0x40000000u
#define VAYU_FP_BIO_IOC_IN      0x80000000u
#define VAYU_FP_BIO_IOC_INOUT   0xc0000000u
#define VAYU_FP_BIO_IOC_ENCODE(group, direction, number, type) \
	((uint32_t)(direction) | (((uint32_t)sizeof(type) & 0x1fffu) << 16) | \
	 ((uint32_t)(group) << 8) | (uint32_t)(number))
#endif

#define VAYU_FP_BIO_CMD_GROUP(cmd) (((uint32_t)(cmd) >> 8) & 0xffu)

/*
 * When userland includes i16's `vayu_fp.h` before this header, `VAYU_FP_MAGIC` and
 * the 'P'-group structs/ioctls are already defined. When XNU-12377 `vayu-shared` kernel
 * includes `<sys/vayu_fp.h>` (legacy 'F'-group only), `VAYU_FP_MAGIC` is NOT defined,
 * so we define the exact binary-compatible 'P'-group ABI here without touching i27's
 * 40-byte `struct vayu_fp_capture` or 80-byte `struct vayu_fp_event`.
 */
#ifndef VAYU_FP_MAGIC

#define VAYU_FP_BIO_MAGIC       'P'
#define VAYU_FP_MAGIC           0x31504656u     /* "VFP1", little-endian */
#define VAYU_FP_VERSION         1u
#define VAYU_FP_DETAIL_MAX      64u
#define VAYU_FP_NAME_MAX        32u
#define VAYU_FP_TOKEN_BYTES     32u
#define VAYU_FP_SAMPLE_MAX      4096u
#define VAYU_FP_MAX_FINGERS     32u

/* struct vayu_fp_info.flags (bit-identical to i16 vayu_fp.h / vayu_biod.c / inject_bio.c) */
#define VAYU_FP_F_READY         0x00000001u
#define VAYU_FP_F_TA            0x00000002u
#define VAYU_FP_F_CAPTURE       0x00000004u
#define VAYU_FP_F_DETECT        0x00000008u
#define VAYU_FP_F_SECURE        0x00000010u
#define VAYU_FP_F_POWERED       0x00000020u

/* 120 bytes: VAYU_FP_IOC_BIO_INFO (_IOWR('P', 1, struct vayu_fp_info) == 0xc0785001) */
struct vayu_fp_info {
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
	char     detail[VAYU_FP_DETAIL_MAX];
};

/* 80 bytes: VAYU_FP_IOC_BIO_ENROLL (_IOWR('P', 3, struct vayu_fp_enroll) == 0xc0505003) */
struct vayu_fp_enroll {
	uint32_t magic;
	uint32_t version;
	uint32_t action;
	uint32_t finger_id;
	uint32_t samples_done;
	uint32_t samples_wanted;
	int32_t  result;
	uint8_t  token[VAYU_FP_TOKEN_BYTES];
	uint32_t reserved[5];
};

#define VAYU_FP_ENROLL_START    1u
#define VAYU_FP_ENROLL_STEP     2u
#define VAYU_FP_ENROLL_FINISH   3u
#define VAYU_FP_ENROLL_ABORT    4u

/* 36 bytes: VAYU_FP_IOC_BIO_AUTH (_IOWR('P', 4, struct vayu_fp_auth) == 0xc0245004) */
struct vayu_fp_auth {
	uint32_t magic;
	uint32_t version;
	uint32_t timeout_ms;
	uint32_t finger_id;
	int32_t  result;
	uint32_t reserved[4];
};

/* 4128 bytes: VAYU_FP_IOC_BIO_CAPTURE (binary-identical to i16 struct vayu_fp_capture;
 * named vayu_fp_bio_capture to avoid collision with i27's 40-byte 'F'-group struct vayu_fp_capture) */
struct vayu_fp_bio_capture {
	uint32_t magic;
	uint32_t version;
	uint32_t timeout_ms;
	uint32_t length;
	uint32_t reserved[4];
	uint8_t  data[VAYU_FP_SAMPLE_MAX];
};

/* 24 bytes: VAYU_FP_IOC_BIO_DETECT (_IOWR('P', 8, struct vayu_fp_detect) == 0xc0185008) */
struct vayu_fp_detect {
	uint32_t magic;
	uint32_t version;
	uint32_t timeout_ms;
	int32_t  result;
	uint32_t reserved[2];
};

#define VAYU_FP_ID_ENROLLED     0x00000001u

/* 48 bytes */
struct vayu_fp_identity {
	uint32_t finger_id;
	uint32_t flags;
	uint64_t created;
	char     name[VAYU_FP_NAME_MAX];
};

/* 1552 bytes: VAYU_FP_IOC_BIO_IDS (_IOWR('P', 2, struct vayu_fp_ids) == 0xc6105002) */
struct vayu_fp_ids {
	uint32_t magic;
	uint32_t version;
	uint32_t count;
	uint32_t reserved;
	struct vayu_fp_identity fingers[VAYU_FP_MAX_FINGERS];
};

/* 16 bytes: VAYU_FP_IOC_BIO_CANCEL (_IOWR('P', 5, struct vayu_fp_cancel) == 0xc0105005) */
struct vayu_fp_cancel {
	uint32_t magic;
	uint32_t version;
	int32_t  result;
	uint32_t reserved;
};

/* 24 bytes: VAYU_FP_IOC_BIO_REMOVE (_IOWR('P', 6, struct vayu_fp_remove) == 0xc0185006) */
struct vayu_fp_remove {
	uint32_t magic;
	uint32_t version;
	uint32_t finger_id;
	int32_t  result;
	uint32_t reserved[2];
};

#define VAYU_FP_IOC_BIO_INFO    VAYU_FP_BIO_IOC_ENCODE(VAYU_FP_BIO_MAGIC, VAYU_FP_BIO_IOC_INOUT, 1, struct vayu_fp_info)
#define VAYU_FP_IOC_BIO_IDS     VAYU_FP_BIO_IOC_ENCODE(VAYU_FP_BIO_MAGIC, VAYU_FP_BIO_IOC_INOUT, 2, struct vayu_fp_ids)
#define VAYU_FP_IOC_BIO_ENROLL  VAYU_FP_BIO_IOC_ENCODE(VAYU_FP_BIO_MAGIC, VAYU_FP_BIO_IOC_INOUT, 3, struct vayu_fp_enroll)
#define VAYU_FP_IOC_BIO_AUTH    VAYU_FP_BIO_IOC_ENCODE(VAYU_FP_BIO_MAGIC, VAYU_FP_BIO_IOC_INOUT, 4, struct vayu_fp_auth)
#define VAYU_FP_IOC_BIO_CANCEL  VAYU_FP_BIO_IOC_ENCODE(VAYU_FP_BIO_MAGIC, VAYU_FP_BIO_IOC_INOUT, 5, struct vayu_fp_cancel)
#define VAYU_FP_IOC_BIO_REMOVE  VAYU_FP_BIO_IOC_ENCODE(VAYU_FP_BIO_MAGIC, VAYU_FP_BIO_IOC_INOUT, 6, struct vayu_fp_remove)
#define VAYU_FP_IOC_BIO_CAPTURE VAYU_FP_BIO_IOC_ENCODE(VAYU_FP_BIO_MAGIC, VAYU_FP_BIO_IOC_INOUT, 7, struct vayu_fp_bio_capture)
#define VAYU_FP_IOC_BIO_DETECT  VAYU_FP_BIO_IOC_ENCODE(VAYU_FP_BIO_MAGIC, VAYU_FP_BIO_IOC_INOUT, 8, struct vayu_fp_detect)

#if !defined(__cplusplus)
_Static_assert(sizeof(struct vayu_fp_info) == 120u, "F46-03: struct vayu_fp_info ABI must be 120 bytes");
_Static_assert(sizeof(struct vayu_fp_identity) == 48u, "F46-03: struct vayu_fp_identity ABI must be 48 bytes");
_Static_assert(sizeof(struct vayu_fp_ids) == 1552u, "F46-03: struct vayu_fp_ids ABI must be 1552 bytes");
_Static_assert(sizeof(struct vayu_fp_enroll) == 80u, "F46-03: struct vayu_fp_enroll ABI must be 80 bytes");
_Static_assert(sizeof(struct vayu_fp_auth) == 36u, "F46-03: struct vayu_fp_auth ABI must be 36 bytes");
_Static_assert(sizeof(struct vayu_fp_cancel) == 16u, "F46-03: struct vayu_fp_cancel ABI must be 16 bytes");
_Static_assert(sizeof(struct vayu_fp_remove) == 24u, "F46-03: struct vayu_fp_remove ABI must be 24 bytes");
_Static_assert(sizeof(struct vayu_fp_bio_capture) == 4128u, "F46-03: struct vayu_fp_bio_capture ABI must be 4128 bytes");
_Static_assert(sizeof(struct vayu_fp_detect) == 24u, "F46-03: struct vayu_fp_detect ABI must be 24 bytes");
_Static_assert(VAYU_FP_IOC_BIO_INFO == 0xc0785001u, "F46-03: VAYU_FP_IOC_BIO_INFO encoding mismatch");
_Static_assert(VAYU_FP_IOC_BIO_IDS == 0xc6105002u, "F46-03: VAYU_FP_IOC_BIO_IDS encoding mismatch");
_Static_assert(VAYU_FP_IOC_BIO_ENROLL == 0xc0505003u, "F46-03: VAYU_FP_IOC_BIO_ENROLL encoding mismatch");
_Static_assert(VAYU_FP_IOC_BIO_AUTH == 0xc0245004u, "F46-03: VAYU_FP_IOC_BIO_AUTH encoding mismatch");
_Static_assert(VAYU_FP_IOC_BIO_CANCEL == 0xc0105005u, "F46-03: VAYU_FP_IOC_BIO_CANCEL encoding mismatch");
_Static_assert(VAYU_FP_IOC_BIO_REMOVE == 0xc0185006u, "F46-03: VAYU_FP_IOC_BIO_REMOVE encoding mismatch");
_Static_assert(VAYU_FP_IOC_BIO_CAPTURE == 0xd0205007u, "F46-03: VAYU_FP_IOC_BIO_CAPTURE encoding mismatch");
_Static_assert(VAYU_FP_IOC_BIO_DETECT == 0xc0185008u, "F46-03: VAYU_FP_IOC_BIO_DETECT encoding mismatch");
#else
static_assert(sizeof(struct vayu_fp_info) == 120u, "F46-03: struct vayu_fp_info ABI must be 120 bytes");
static_assert(sizeof(struct vayu_fp_identity) == 48u, "F46-03: struct vayu_fp_identity ABI must be 48 bytes");
static_assert(sizeof(struct vayu_fp_ids) == 1552u, "F46-03: struct vayu_fp_ids ABI must be 1552 bytes");
static_assert(sizeof(struct vayu_fp_enroll) == 80u, "F46-03: struct vayu_fp_enroll ABI must be 80 bytes");
static_assert(sizeof(struct vayu_fp_auth) == 36u, "F46-03: struct vayu_fp_auth ABI must be 36 bytes");
static_assert(sizeof(struct vayu_fp_cancel) == 16u, "F46-03: struct vayu_fp_cancel ABI must be 16 bytes");
static_assert(sizeof(struct vayu_fp_remove) == 24u, "F46-03: struct vayu_fp_remove ABI must be 24 bytes");
static_assert(sizeof(struct vayu_fp_bio_capture) == 4128u, "F46-03: struct vayu_fp_bio_capture ABI must be 4128 bytes");
static_assert(sizeof(struct vayu_fp_detect) == 24u, "F46-03: struct vayu_fp_detect ABI must be 24 bytes");
#endif

#endif /* !VAYU_FP_MAGIC */

/* ============================================================================
 * 2. Opt-In Boot-Arg & Umbrella Gate Resolution (Default OFF; Explicit `=0` Wins)
 * ============================================================================ */

struct vayu_fp_f46_boot_inputs {
	bool     has_f46;
	uint32_t f46;
	bool     has_f45;
	uint32_t f45;
	bool     has_fp_f45;
	uint32_t fp_f45;
	bool     has_fp_bio_ta;
	uint32_t fp_bio_ta;
	bool     has_fp_tz_only;
	uint32_t fp_tz_only;
	bool     has_f43;
	uint32_t f43;
	bool     has_bio_f41;
	uint32_t bio_f41;
	bool     has_bio27;
	uint32_t bio27;
	bool     has_f38;
	uint32_t f38;
	bool     has_f39_hw;
	uint32_t f39_hw;
	bool     has_bio_sleep_fix;
	uint32_t bio_sleep_fix;
	bool     has_fdt_recal;
	uint32_t fdt_recal;
};

struct vayu_fp_f46_cfg {
	bool     bio_ta_enabled;     /* 'P'-group biometric ioctl dispatch + gfvayu TA bringup */
	bool     f45_enabled;        /* All 7 F45-01 anti-phantom-air / real-match invariants */
	bool     tz_only;            /* Skip AP MMIO on TZ-owned SE3 0x88c000 (keep GPIO 37/120!) */
	bool     bio_sleep_fix;      /* Userland vayu_biod transient silent retry (0 phantom ENOENT) */
	bool     fdt_auto_recal;     /* Auto-invalidate stale gf_fdt_base.so on air-drift storm */
	uint8_t  lift_low_samples;   /* Consecutive LOW samples required before arming (default 2) */
	uint8_t  edge_high_samples;  /* Consecutive HIGH samples to confirm rising edge (default 2) */
	uint8_t  max_pre_drains;     /* Max GF_CMD_IRQ drains before STUCK_HIGH fault (default 2) */
	uint8_t  biod_max_retries;   /* Bounded silent transient retries in vayu_biod (default 6) */
};

VAYU_FP_F46_INLINE void
vayu_fp_f46_resolve_cfg(const struct vayu_fp_f46_boot_inputs *in,
    struct vayu_fp_f46_cfg *out)
{
	bool umbrella_f46;
	bool umbrella_f45;
	bool umbrella_sleep;

	if (out == NULL) {
		return;
	}
	out->bio_ta_enabled = false;
	out->f45_enabled = false;
	out->tz_only = false;
	out->bio_sleep_fix = false;
	out->fdt_auto_recal = false;
	out->lift_low_samples = 2u;
	out->edge_high_samples = 2u;
	out->max_pre_drains = 2u;
	out->biod_max_retries = 6u;

	if (in == NULL) {
		return;
	}

	umbrella_f46 = (in->has_f46 && in->f46 != 0u);
	umbrella_f45 = (in->has_f45 && in->f45 != 0u) || umbrella_f46;

	/* 'P'-group TA biometric driver: strictly opt-in via vayu_fp_bio_ta=1 (or vayu_f46=1) */
	if (in->has_fp_bio_ta) {
		out->bio_ta_enabled = (in->fp_bio_ta != 0u);
	} else {
		out->bio_ta_enabled = umbrella_f46;
	}

	/* Core F45-01 safety invariants: explicit vayu_fp_f45={0,1} always wins */
	if (in->has_fp_f45) {
		out->f45_enabled = (in->fp_f45 != 0u);
	} else {
		out->f45_enabled = umbrella_f45;
	}

	/* SE3 TZ-only guard: defaults ON when bio_ta_enabled (avoids AP/TZ XPU conflict on 0x88c000),
	 * explicit vayu_fp_tz_only={0,1} ALWAYS wins */
	if (in->has_fp_tz_only) {
		out->tz_only = (in->fp_tz_only != 0u);
	} else {
		out->tz_only = out->bio_ta_enabled;
	}

	/* Clean-air FDT auto-recalibration follows f45_enabled unless explicitly overridden */
	if (in->has_fdt_recal) {
		out->fdt_auto_recal = (in->fdt_recal != 0u);
	} else {
		out->fdt_auto_recal = out->f45_enabled;
	}

	/* Userland sleep/no-phantom guard: explicit vayu_bio_sleep_fix={0,1} always wins */
	umbrella_sleep = out->f45_enabled ||
	    out->bio_ta_enabled ||
	    (in->has_f43 && in->f43 != 0u) ||
	    (in->has_bio_f41 && in->bio_f41 != 0u) ||
	    (in->has_bio27 && in->bio27 != 0u) ||
	    (in->has_f38 && in->f38 != 0u) ||
	    (in->has_f39_hw && in->f39_hw != 0u);
	if (in->has_bio_sleep_fix) {
		out->bio_sleep_fix = (in->bio_sleep_fix != 0u);
	} else {
		out->bio_sleep_fix = umbrella_sleep;
	}
}

/* ============================================================================
 * 3. 'P'-Group 120-Byte `struct vayu_fp_info` Truth-Table Builder
 * ============================================================================ */

struct vayu_fp_f46_info_inputs {
	uint32_t level;
	bool     se_ready;
	bool     tz_only;
	bool     irq_pin_mapped;
	bool     irq_poll_active;
	bool     ta_ready;
	bool     gf_real_enabled;
	bool     gf_sensor_ready;
	uint32_t enrolled;
	uint64_t transfers;
	uint64_t faults;
	uint32_t chip_id;
	uint32_t ta_version;
};

VAYU_FP_F46_INLINE void
vayu_fp_f46_bio_info_fill(const struct vayu_fp_f46_info_inputs *in,
    struct vayu_fp_info *out)
{
	bool hw_ready;
	uint32_t flags = 0u;

	if (in == NULL || out == NULL) {
		return;
	}
	out->magic = VAYU_FP_MAGIC;
	out->version = VAYU_FP_VERSION;
	out->level = in->level;
	out->max_fingers = VAYU_FP_MAX_FINGERS;
	out->enrolled = (in->enrolled > VAYU_FP_MAX_FINGERS) ? VAYU_FP_MAX_FINGERS : in->enrolled;
	out->sample_bytes = 0u;
	out->transfers = in->transfers;
	out->faults = in->faults;
	out->chip_id = in->chip_id;
	out->ta_version = in->ta_version;

	/* Hardware is ready if SE answered OR (TZ-only mode with GPIO 120 mapped and TA/level>=2) */
	hw_ready = in->se_ready ||
	    (in->tz_only && in->irq_pin_mapped && (in->ta_ready || in->level >= 2u)) ||
	    (in->ta_ready && in->gf_sensor_ready);
	out->ready = hw_ready ? 1u : 0u;
	if (hw_ready) {
		flags |= VAYU_FP_F_READY;
	}
	if (in->irq_pin_mapped || in->irq_poll_active) {
		flags |= VAYU_FP_F_DETECT;
	}
	if (in->ta_ready) {
		flags |= VAYU_FP_F_TA | VAYU_FP_F_SECURE;
		if (in->gf_real_enabled) {
			flags |= VAYU_FP_F_CAPTURE;
		}
	}
	/* VAYU_FP_F_POWERED stays clear unless explicitly owned; pm8150_l17 is loader/RPMh */
	out->flags = flags;
}

/* ============================================================================
 * 4. SPI / DMA / SFS Bus-Garbage Rejection (All-0x00 and All-0xFF)
 * ============================================================================ */

VAYU_FP_F46_INLINE bool
vayu_fp_f46_buf_is_bus_garbage(const uint8_t *buf, size_t len)
{
	bool all_zero = true;
	bool all_ff = true;

	if (buf == NULL || len == 0u) {
		return true;
	}
	for (size_t i = 0u; i < len; i++) {
		if (buf[i] != 0x00u) {
			all_zero = false;
		}
		if (buf[i] != 0xffu) {
			all_ff = false;
		}
		if (!all_zero && !all_ff) {
			return false;
		}
	}
	return true;
}

VAYU_FP_F46_INLINE bool
vayu_fp_f46_chip_id_valid(uint32_t chip_id)
{
	return chip_id != 0x00000000u && chip_id != 0xffffffffu;
}

VAYU_FP_F46_INLINE bool
vayu_fp_f46_finger_id_valid(uint32_t finger_id)
{
	return finger_id != 0x00000000u && finger_id != 0xffffffffu;
}

VAYU_FP_F46_INLINE bool
vayu_fp_f46_sfs_blob_valid(const uint8_t *data, size_t len, size_t min_len)
{
	if (data == NULL || len < min_len || len == 0u) {
		return false;
	}
	return !vayu_fp_f46_buf_is_bus_garbage(data, len);
}

/* ============================================================================
 * 5. GPIO 120 IRQ 2-Sample Rising-Edge Debounce, Stuck-HIGH & Mandatory Lift SM
 * ============================================================================ */

enum vayu_fp_f46_irq_state {
	VAYU_FP_F46_IRQ_WAIT_LIFT  = 0,
	VAYU_FP_F46_IRQ_ARMED      = 1,
	VAYU_FP_F46_IRQ_DEBOUNCING = 2,
	VAYU_FP_F46_IRQ_TRIGGERED  = 3,
	VAYU_FP_F46_IRQ_STUCK_HIGH = 4
};

enum vayu_fp_f46_irq_action {
	VAYU_FP_F46_ACT_NONE          = 0,
	VAYU_FP_F46_ACT_DRAIN         = 1,
	VAYU_FP_F46_ACT_CAPTURE       = 2,
	VAYU_FP_F46_ACT_FAULT_BACKOFF = 3
};

struct vayu_fp_f46_irq_sm {
	enum vayu_fp_f46_irq_state state;
	uint8_t  low_streak;
	uint8_t  high_streak;
	uint8_t  drain_attempts;
	uint8_t  lift_low_needed;
	uint8_t  edge_high_needed;
	uint8_t  max_drains;
	uint32_t stuck_high_samples;
	uint32_t drain_interval_samples;
};

VAYU_FP_F46_INLINE void
vayu_fp_f46_irq_init(struct vayu_fp_f46_irq_sm *sm, uint8_t lift_low_needed,
    uint8_t edge_high_needed, uint8_t max_drains, uint32_t drain_interval_samples)
{
	if (sm == NULL) {
		return;
	}
	sm->state = VAYU_FP_F46_IRQ_WAIT_LIFT;
	sm->low_streak = 0u;
	sm->high_streak = 0u;
	sm->drain_attempts = 0u;
	sm->lift_low_needed = (lift_low_needed == 0u) ? 2u : lift_low_needed;
	sm->edge_high_needed = (edge_high_needed == 0u) ? 2u : edge_high_needed;
	sm->max_drains = (max_drains == 0u) ? 2u : max_drains;
	sm->stuck_high_samples = 0u;
	sm->drain_interval_samples = (drain_interval_samples == 0u) ? 5u : drain_interval_samples;
}

VAYU_FP_F46_INLINE void
vayu_fp_f46_irq_require_lift(struct vayu_fp_f46_irq_sm *sm)
{
	if (sm == NULL) {
		return;
	}
	sm->state = VAYU_FP_F46_IRQ_WAIT_LIFT;
	sm->low_streak = 0u;
	sm->high_streak = 0u;
	sm->drain_attempts = 0u;
	sm->stuck_high_samples = 0u;
}

VAYU_FP_F46_INLINE enum vayu_fp_f46_irq_action
vayu_fp_f46_irq_sample(struct vayu_fp_f46_irq_sm *sm, int level)
{
	bool high = (level != 0);

	if (sm == NULL) {
		return VAYU_FP_F46_ACT_NONE;
	}

	switch (sm->state) {
	case VAYU_FP_F46_IRQ_WAIT_LIFT:
		if (!high) {
			sm->stuck_high_samples = 0u;
			sm->drain_attempts = 0u;
			if (sm->low_streak < 255u) {
				sm->low_streak++;
			}
			if (sm->low_streak >= sm->lift_low_needed) {
				sm->state = VAYU_FP_F46_IRQ_ARMED;
				sm->high_streak = 0u;
			}
			return VAYU_FP_F46_ACT_NONE;
		}
		sm->low_streak = 0u;
		sm->stuck_high_samples++;
		if (sm->stuck_high_samples == 1u ||
		    (sm->stuck_high_samples % sm->drain_interval_samples) == 0u) {
			if (sm->drain_attempts < sm->max_drains) {
				sm->drain_attempts++;
				return VAYU_FP_F46_ACT_DRAIN;
			}
			sm->state = VAYU_FP_F46_IRQ_STUCK_HIGH;
			return VAYU_FP_F46_ACT_FAULT_BACKOFF;
		}
		return VAYU_FP_F46_ACT_NONE;

	case VAYU_FP_F46_IRQ_STUCK_HIGH:
		if (!high) {
			sm->state = VAYU_FP_F46_IRQ_WAIT_LIFT;
			sm->low_streak = 1u;
			sm->drain_attempts = 0u;
			sm->stuck_high_samples = 0u;
			if (sm->low_streak >= sm->lift_low_needed) {
				sm->state = VAYU_FP_F46_IRQ_ARMED;
			}
			return VAYU_FP_F46_ACT_NONE;
		}
		sm->stuck_high_samples++;
		return VAYU_FP_F46_ACT_FAULT_BACKOFF;

	case VAYU_FP_F46_IRQ_ARMED:
		if (!high) {
			sm->high_streak = 0u;
			return VAYU_FP_F46_ACT_NONE;
		}
		sm->high_streak = 1u;
		if (sm->high_streak >= sm->edge_high_needed) {
			sm->state = VAYU_FP_F46_IRQ_TRIGGERED;
			return VAYU_FP_F46_ACT_CAPTURE;
		}
		sm->state = VAYU_FP_F46_IRQ_DEBOUNCING;
		return VAYU_FP_F46_ACT_NONE;

	case VAYU_FP_F46_IRQ_DEBOUNCING:
		if (!high) {
			sm->state = VAYU_FP_F46_IRQ_ARMED;
			sm->high_streak = 0u;
			return VAYU_FP_F46_ACT_NONE;
		}
		if (sm->high_streak < 255u) {
			sm->high_streak++;
		}
		if (sm->high_streak >= sm->edge_high_needed) {
			sm->state = VAYU_FP_F46_IRQ_TRIGGERED;
			return VAYU_FP_F46_ACT_CAPTURE;
		}
		return VAYU_FP_F46_ACT_NONE;

	case VAYU_FP_F46_IRQ_TRIGGERED:
		return VAYU_FP_F46_ACT_NONE;
	}

	return VAYU_FP_F46_ACT_NONE;
}

/* ============================================================================
 * 6. Goodix `GF_CMD_IRQ` Multi-Step Accumulator (fid preservation + anti-poison)
 * ============================================================================ */

#define VAYU_FP_F46_GF_IRQ_RESET       0x0001u
#define VAYU_FP_F46_GF_IRQ_FDT_DOWN    0x0002u
#define VAYU_FP_F46_GF_IRQ_FDT_UP      0x0004u
#define VAYU_FP_F46_GF_IRQ_NAV         0x0008u
#define VAYU_FP_F46_GF_IRQ_UPDATE_BASE 0x0010u
#define VAYU_FP_F46_GF_IRQ_IMAGE       0x0080u

#define VAYU_FP_F46_GF_ERR_SENSOR_NA   1062
#define VAYU_FP_F46_GF_ERR_NOT_MATCH   1064
#define VAYU_FP_F46_GF_ERR_QUAL_MIN    1094
#define VAYU_FP_F46_GF_ERR_QUAL_MAX    1099

enum vayu_fp_f46_gf_outcome {
	VAYU_FP_F46_GF_NON_IMAGE     = 0,
	VAYU_FP_F46_GF_MATCH         = 1,
	VAYU_FP_F46_GF_MISMATCH      = 2,
	VAYU_FP_F46_GF_QUALITY_RETRY = 3,
	VAYU_FP_F46_GF_GARBAGE       = 4
};

struct vayu_fp_f46_gf_irq_acc {
	bool     have_image;
	bool     have_match;
	bool     saw_garbage;
	uint32_t irq_type;
	uint32_t op;
	uint32_t mode;
	uint32_t grp;
	uint32_t fid;
	uint32_t rem;
	int32_t  last_ta_rc;
	int32_t  image_ta_rc;
	int32_t  match_ta_rc;
};

VAYU_FP_F46_INLINE void
vayu_fp_f46_gf_acc_init(struct vayu_fp_f46_gf_irq_acc *acc)
{
	if (acc == NULL) {
		return;
	}
	acc->have_image = false;
	acc->have_match = false;
	acc->saw_garbage = false;
	acc->irq_type = 0u;
	acc->op = 0u;
	acc->mode = 0u;
	acc->grp = 0u;
	acc->fid = 0u;
	acc->rem = 0u;
	acc->last_ta_rc = 0;
	acc->image_ta_rc = 0;
	acc->match_ta_rc = 0;
}

VAYU_FP_F46_INLINE void
vayu_fp_f46_gf_acc_feed(struct vayu_fp_f46_gf_irq_acc *acc,
    uint32_t irq_type, uint32_t op, uint32_t mode, uint32_t grp,
    uint32_t fid, uint32_t rem, int32_t ta_rc)
{
	if (acc == NULL) {
		return;
	}
	if (irq_type == 0xffffffffu || fid == 0xffffffffu) {
		acc->saw_garbage = true;
		return;
	}

	acc->last_ta_rc = ta_rc;

	/* Authoritative match: valid finger_id with ta_rc == 0 (never clobbered by pass 0 or CLEAR_IRQ) */
	if (ta_rc == 0 && vayu_fp_f46_finger_id_valid(fid) &&
	    ((irq_type & VAYU_FP_F46_GF_IRQ_IMAGE) != 0u || acc->have_image)) {
		acc->have_image = true;
		acc->have_match = true;
		acc->irq_type = (irq_type != 0u) ? irq_type : (acc->irq_type | VAYU_FP_F46_GF_IRQ_IMAGE);
		acc->op = op;
		acc->mode = mode;
		acc->grp = grp;
		acc->fid = fid;
		acc->rem = rem;
		acc->match_ta_rc = 0;
		acc->image_ta_rc = 0;
		return;
	}

	if ((irq_type & VAYU_FP_F46_GF_IRQ_IMAGE) != 0u && !acc->have_match) {
		acc->have_image = true;
		acc->irq_type = irq_type;
		acc->op = op;
		acc->mode = mode;
		acc->grp = grp;
		acc->fid = fid;
		acc->rem = rem;
		acc->image_ta_rc = ta_rc;
		return;
	}

	if (acc->have_image && !acc->have_match && ta_rc != 0) {
		acc->image_ta_rc = ta_rc;
		return;
	}

	if (!acc->have_image && !acc->have_match) {
		acc->irq_type = irq_type;
		acc->op = op;
		acc->mode = mode;
		acc->grp = grp;
		acc->fid = fid;
		acc->rem = rem;
	}
}

VAYU_FP_F46_INLINE enum vayu_fp_f46_gf_outcome
vayu_fp_f46_gf_acc_finalize(const struct vayu_fp_f46_gf_irq_acc *acc,
    uint32_t *irq_type_out, uint32_t *fid_out, int32_t *ta_rc_out)
{
	if (acc == NULL) {
		return VAYU_FP_F46_GF_GARBAGE;
	}
	if (acc->saw_garbage && !acc->have_match) {
		if (irq_type_out != NULL) *irq_type_out = 0xffffffffu;
		if (fid_out != NULL) *fid_out = 0u;
		if (ta_rc_out != NULL) *ta_rc_out = -1;
		return VAYU_FP_F46_GF_GARBAGE;
	}
	if (acc->have_match && vayu_fp_f46_finger_id_valid(acc->fid)) {
		if (irq_type_out != NULL) *irq_type_out = acc->irq_type;
		if (fid_out != NULL) *fid_out = acc->fid;
		if (ta_rc_out != NULL) *ta_rc_out = 0;
		return VAYU_FP_F46_GF_MATCH;
	}
	if (!acc->have_image) {
		if (irq_type_out != NULL) *irq_type_out = acc->irq_type;
		if (fid_out != NULL) *fid_out = 0u;
		if (ta_rc_out != NULL) *ta_rc_out = acc->last_ta_rc;
		return VAYU_FP_F46_GF_NON_IMAGE;
	}

	if (irq_type_out != NULL) *irq_type_out = acc->irq_type;
	if (fid_out != NULL) *fid_out = 0u;
	if (ta_rc_out != NULL) *ta_rc_out = acc->image_ta_rc;

	if (acc->image_ta_rc == VAYU_FP_F46_GF_ERR_NOT_MATCH) {
		return VAYU_FP_F46_GF_MISMATCH;
	}
	return VAYU_FP_F46_GF_QUALITY_RETRY;
}

/* ============================================================================
 * 7. Clean-Air FDT Baseline Drift Storm Detector & Recalibration Guard
 * ============================================================================ */

struct vayu_fp_f46_fdt_guard {
	uint64_t window_start_us;
	uint32_t rapid_mismatches;
	uint32_t recal_count;
	bool     recal_needed;
	uint64_t storm_window_us;
	uint32_t storm_limit;
	uint32_t min_frame_nonzero;
};

VAYU_FP_F46_INLINE void
vayu_fp_f46_fdt_init(struct vayu_fp_f46_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->rapid_mismatches = 0u;
	g->recal_count = 0u;
	g->recal_needed = false;
	g->storm_window_us = 2000000ULL;
	g->storm_limit = 3u;
	g->min_frame_nonzero = 0u;
}

VAYU_FP_F46_INLINE void
vayu_fp_f46_fdt_note_clean_idle(struct vayu_fp_f46_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->rapid_mismatches = 0u;
}

VAYU_FP_F46_INLINE void
vayu_fp_f46_fdt_note_recalibrated(struct vayu_fp_f46_fdt_guard *g)
{
	if (g == NULL) {
		return;
	}
	g->window_start_us = 0u;
	g->rapid_mismatches = 0u;
	g->recal_needed = false;
	g->recal_count++;
}

VAYU_FP_F46_INLINE bool
vayu_fp_f46_fdt_accept_mismatch(struct vayu_fp_f46_fdt_guard *g,
    uint64_t now_us, bool had_clean_idle_gap, uint32_t frame_nonzero_words)
{
	if (g == NULL) {
		return true;
	}
	if (g->min_frame_nonzero != 0u && frame_nonzero_words < g->min_frame_nonzero) {
		g->recal_needed = true;
		return false;
	}
	if (had_clean_idle_gap) {
		g->window_start_us = now_us;
		g->rapid_mismatches = 1u;
		return true;
	}
	if (g->window_start_us == 0u || now_us < g->window_start_us ||
	    (now_us - g->window_start_us) > g->storm_window_us) {
		g->window_start_us = now_us;
		g->rapid_mismatches = 1u;
		return true;
	}
	g->rapid_mismatches++;
	if (g->rapid_mismatches >= g->storm_limit) {
		g->recal_needed = true;
		return false;
	}
	return true;
}

/* ============================================================================
 * 8. Late-Mount GPFILE Preload -> TZ `GF_CMD_SET_ACTIVE_GROUP(0)` Reload Trigger
 * ============================================================================ */

VAYU_FP_F46_INLINE bool
vayu_fp_f46_need_group_reload(bool bringup_done, bool preloaded_now,
    uint32_t files_loaded_now, bool group_reloaded)
{
	return bringup_done && preloaded_now && files_loaded_now > 0u && !group_reloaded;
}

/* ============================================================================
 * 9. Userland `vayu_biod` Strict Zero-Phantom-`ENOENT` Auth Classifier
 * ============================================================================ */

enum vayu_fp_f46_biod_action {
	VAYU_FP_F46_BIOD_MATCH        = 0,
	VAYU_FP_F46_BIOD_NO_MATCH     = 1,
	VAYU_FP_F46_BIOD_WAIT_AGAIN   = 2,
	VAYU_FP_F46_BIOD_CANCELED     = 3,
	VAYU_FP_F46_BIOD_RETRY_SILENT = 4,
	VAYU_FP_F46_BIOD_ABORT_QUIET  = 5
};

struct vayu_fp_f46_errno_map {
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

VAYU_FP_F46_INLINE enum vayu_fp_f46_biod_action
vayu_fp_f46_biod_classify_ex(int32_t rc, uint32_t finger_id,
    bool extend_enroll, bool sleep_fix, uint32_t *faults_inout, uint32_t max_retries,
    const struct vayu_fp_f46_errno_map *e)
{
	uint32_t faults = (faults_inout != NULL) ? *faults_inout : 0u;
	uint32_t cap = (max_retries == 0u) ? 6u : max_retries;

	if (rc == 0) {
		if (vayu_fp_f46_finger_id_valid(finger_id)) {
			if (faults_inout != NULL) *faults_inout = 0u;
			return VAYU_FP_F46_BIOD_MATCH;
		}
		return VAYU_FP_F46_BIOD_ABORT_QUIET;
	}

	if (rc > 0) {
		if (!extend_enroll && sleep_fix && faults < cap) {
			if (faults_inout != NULL) *faults_inout = faults + 1u;
			return VAYU_FP_F46_BIOD_RETRY_SILENT;
		}
		return VAYU_FP_F46_BIOD_ABORT_QUIET;
	}

	if (e == NULL || rc == (-2147483647 - 1)) {
		return VAYU_FP_F46_BIOD_ABORT_QUIET;
	}

	int32_t err = -rc;

	if (err == e->e_again) {
		if (faults_inout != NULL) *faults_inout = 0u;
		return VAYU_FP_F46_BIOD_WAIT_AGAIN;
	}
	if (err == e->e_canceled) {
		return VAYU_FP_F46_BIOD_CANCELED;
	}
	if (err == e->e_noent) {
		if (faults_inout != NULL) *faults_inout = 0u;
		return VAYU_FP_F46_BIOD_NO_MATCH;
	}

	if (err == e->e_inval ||
	    err == e->e_notconn ||
	    err == e->e_acces ||
	    err == e->e_notty ||
	    err == e->e_perm ||
	    err == e->e_nosys ||
	    err == e->e_nodev ||
	    err == e->e_badf ||
	    err == e->e_nxio) {
		return VAYU_FP_F46_BIOD_ABORT_QUIET;
	}

	if (err == e->e_io || err == e->e_timedout || err == e->e_busy) {
		if (!extend_enroll && sleep_fix && faults < cap) {
			if (faults_inout != NULL) *faults_inout = faults + 1u;
			return VAYU_FP_F46_BIOD_RETRY_SILENT;
		}
		return VAYU_FP_F46_BIOD_ABORT_QUIET;
	}

	return VAYU_FP_F46_BIOD_ABORT_QUIET;
}

#if defined(ENOENT) && defined(EAGAIN) && defined(ECANCELED) && \
    defined(EIO) && defined(ETIMEDOUT) && defined(EBUSY) && \
    defined(EINVAL) && defined(ENOTCONN) && defined(EACCES) && \
    defined(ENOTTY) && defined(EPERM) && defined(ENOSYS) && \
    defined(ENODEV) && defined(EBADF) && defined(ENXIO)
VAYU_FP_F46_INLINE enum vayu_fp_f46_biod_action
vayu_fp_f46_biod_classify(int32_t rc, uint32_t finger_id,
    bool extend_enroll, bool sleep_fix, uint32_t *faults_inout, uint32_t max_retries)
{
	static const struct vayu_fp_f46_errno_map platform_map = {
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
	return vayu_fp_f46_biod_classify_ex(rc, finger_id, extend_enroll, sleep_fix,
	    faults_inout, max_retries, &platform_map);
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* _SYS_VAYU_FP_F46_LOGIC_H_ */
