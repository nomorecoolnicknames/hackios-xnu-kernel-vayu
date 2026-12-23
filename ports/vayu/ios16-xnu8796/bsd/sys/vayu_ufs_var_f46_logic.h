/*
 * vayu_ufs_var_f46_logic.h -- Freestanding C11 UFS `/dev/ufs_var` LBA bounds/overlap
 * verifier and `fsck_hfs` exit-code recovery state machine for POCO X3 Pro (vayu, SM8150).
 *
 * Verified against live `11cc4e72` GPT dump (`run-20261208/after-verify.log`),
 * `i16_f45_coldboot_5140.log` (`kern.bootargs`), `hakios.ufs.c`, `var_store.c`,
 * and `flash_f45_verified.py`.
 *
 * Compiles cleanly in XNU kernel (-DKERNEL), libmini userland (init.c), and host C11
 * (-std=c11 -Wall -Wextra -Werror -Wpedantic).
 *
 * Zero secrets, zero hardware MMIO, zero OS dependencies beyond <stdbool.h>/<stddef.h>/<stdint.h>.
 */
#ifndef VAYU_UFS_VAR_F46_LOGIC_H
#define VAYU_UFS_VAR_F46_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Verified POCO X3 Pro (`vayu`, `11cc4e72`) UFS LUN 0 (`sda`) Geometry ---------------- */

#define VAYU_UFS_LUN_SDA                        0U
#define VAYU_UFS_LUN_SDE_BOOT                   4U
#define VAYU_UFS_BLOCK_SIZE                     4096ULL

/* GPT partitions on /dev/block/sda (4096-byte logical blocks, inclusive end = start + blocks - 1) */
#define VAYU_SDA32_USERDATA_START_LBA           2851328ULL
#define VAYU_SDA32_USERDATA_BLOCKS              38339840ULL   /* 2,851,328 .. 41,191,167 */

#define VAYU_SDA35_MACOS_START_LBA              41191168ULL
#define VAYU_SDA35_MACOS_BLOCKS                 8388608ULL    /* 41,191,168 .. 49,579,775 */

#define VAYU_SDA34_IOS27_START_LBA              49579776ULL
#define VAYU_SDA34_IOS27_BLOCKS                 6291456ULL    /* 49,579,776 .. 55,871,231 */

#define VAYU_SDA33_DARWIN_START_LBA             55871232ULL   /* 0x03548700 */
#define VAYU_SDA33_DARWIN_BLOCKS                6291707ULL    /* 0x006000fb (55,871,232 .. 62,162,938) */

/* Internal layout of `darwin` (/dev/block/sda33, partition-relative 4096-byte blocks) */
#define VAYU_DARWIN_ROOT_REL_START              0ULL
#define VAYU_DARWIN_ROOT_BLOCKS                 1374208ULL    /* APFS iOS 16.5 root */
#define VAYU_DARWIN_OSCRYPTEX_REL_START         1374208ULL
#define VAYU_DARWIN_OSCRYPTEX_BLOCKS            665600ULL
#define VAYU_DARWIN_APPCRYPTEX_REL_START        2039808ULL
#define VAYU_DARWIN_APPCRYPTEX_BLOCKS           2560ULL
#define VAYU_DARWIN_HKLAYOUT_REL_START          2097151ULL    /* 0x001fffff (1 block) */
#define VAYU_DARWIN_HKLAYOUT_BLOCKS             1ULL
#define VAYU_DARWIN_WRITE_FIRST_REL             2097152ULL    /* 0x00200000 */
#define VAYU_DARWIN_VARSTORE_S0_REL_START       2097152ULL    /* 0x00200000 (2 GiB) */
#define VAYU_DARWIN_VARSTORE_S1_REL_START       2621440ULL    /* 0x00280000 (2 GiB, gen 68) */
#define VAYU_DARWIN_VARSTORE_SLOT_BLOCKS        524288ULL
#define VAYU_DARWIN_VARSTORE_TOTAL_BLOCKS       1048576ULL    /* slots 0+1: 2,097,152 .. 3,145,727 */

#define VAYU_UFS_VAR_REL_START                  3145728ULL    /* 0x00300000 */
#define VAYU_UFS_VAR_BLOCKS                     3113209ULL    /* 0x002f80f9 (12,751,704,064 B) */
#define VAYU_UFS_VAR_BYTES                      (VAYU_UFS_VAR_BLOCKS * VAYU_UFS_BLOCK_SIZE)

#define VAYU_DARWIN_BOOT_TRIES_REL_START        6258937ULL    /* 0x005f80f9 (1 block) */
#define VAYU_DARWIN_BOOT_TRIES_BLOCKS           1ULL
#define VAYU_DARWIN_STAGE_REL_START             6258938ULL    /* 0x005f80fa (128 MiB) */
#define VAYU_DARWIN_STAGE_BLOCKS                32768ULL      /* 0x00008000 */
#define VAYU_DARWIN_STAGE_HEAD_REL_START        6291706ULL    /* 0x006000fa (1 block) */
#define VAYU_DARWIN_STAGE_HEAD_BLOCKS           1ULL

/* Protected Tri-Boot slot & layout regions (partition-relative & absolute `sda` LBAs) */
#define VAYU_IOS27_SLOT_REL_START               6275072ULL    /* sda34@6275072 (64 MiB) */
#define VAYU_IOS27_SLOT_BLOCKS                  16384ULL
#define VAYU_IOS27_SLOT_ABS_START               (VAYU_SDA34_IOS27_START_LBA + VAYU_IOS27_SLOT_REL_START)

#define VAYU_MACOS_SLOT_REL_START               3670016ULL    /* sda35@3670016 (max 16383 blks) */
#define VAYU_MACOS_SLOT_BLOCKS                  16383ULL
#define VAYU_MACOS_SLOT_ABS_START               (VAYU_SDA35_MACOS_START_LBA + VAYU_MACOS_SLOT_REL_START)

#define VAYU_MACOS_HKLAYOUT_REL_START           3686399ULL    /* sda35@3686399 (1 block) */
#define VAYU_MACOS_HKLAYOUT_BLOCKS              1ULL
#define VAYU_MACOS_HKLAYOUT_ABS_START           (VAYU_SDA35_MACOS_START_LBA + VAYU_MACOS_HKLAYOUT_REL_START)

#define VAYU_DARWIN_HKLAYOUT_ABS_START          (VAYU_SDA33_DARWIN_START_LBA + VAYU_DARWIN_HKLAYOUT_REL_START)
#define VAYU_DARWIN_VARSTORE_ABS_START          (VAYU_SDA33_DARWIN_START_LBA + VAYU_DARWIN_VARSTORE_S0_REL_START)
#define VAYU_UFS_VAR_ABS_START                  (VAYU_SDA33_DARWIN_START_LBA + VAYU_UFS_VAR_REL_START)
#define VAYU_DARWIN_BOOT_TRIES_ABS_START        (VAYU_SDA33_DARWIN_START_LBA + VAYU_DARWIN_BOOT_TRIES_REL_START)
#define VAYU_DARWIN_STAGE_ABS_START             (VAYU_SDA33_DARWIN_START_LBA + VAYU_DARWIN_STAGE_REL_START)
#define VAYU_DARWIN_STAGE_HEAD_ABS_START        (VAYU_SDA33_DARWIN_START_LBA + VAYU_DARWIN_STAGE_HEAD_REL_START)

/* ---- Overflow-Free Interval Arithmetic --------------------------------------------------- */

/* True iff [first, first + count) has no u64 wrap and lies inside [lo, lo + n). */
static inline bool
vayu_ufs_lba_inside(uint64_t first, uint64_t count, uint64_t lo, uint64_t n)
{
	if (first < lo) {
		return false;
	}
	if (first - lo > n) {
		return false;
	}
	return count <= n - (first - lo);
}

/* True iff [a, a + an) and [b, b + bn) share at least one LBA (overflow-safe). */
static inline bool
vayu_ufs_lba_overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
	if (an == 0ULL || bn == 0ULL) {
		return false;
	}
	return a <= b ? (b - a) < an : (a - b) < bn;
}

/* Safely convert partition-relative [rel_start, rel_start + blocks) to absolute LUN LBA. */
static inline bool
vayu_ufs_part_rel_to_abs(uint64_t part_start, uint64_t part_blocks,
    uint64_t rel_start, uint64_t blocks, uint64_t *abs_start_out)
{
	if (blocks == 0ULL || !vayu_ufs_lba_inside(rel_start, blocks, 0ULL, part_blocks)) {
		return false;
	}
	if (UINT64_MAX - part_start < rel_start) {
		return false;
	}
	if (UINT64_MAX - (part_start + rel_start) < blocks) {
		return false;
	}
	if (abs_start_out != NULL) {
		*abs_start_out = part_start + rel_start;
	}
	return true;
}

/* ---- Write-Guard Reason Codes & Validator ------------------------------------------------ */

typedef enum vayu_ufs_var_guard_rc {
	VAYU_UFS_GUARD_OK                  = 0,
	VAYU_UFS_GUARD_ERR_WRONG_LUN       = 1,  /* not UFS LUN 0 (sda) */
	VAYU_UFS_GUARD_ERR_EMPTY           = 2,  /* blocks == 0 */
	VAYU_UFS_GUARD_ERR_OVERFLOW        = 3,  /* abs_start + blocks wraps u64 */
	VAYU_UFS_GUARD_ERR_OVERLAP_USERDATA = 4, /* touches sda32 userdata */
	VAYU_UFS_GUARD_ERR_OVERLAP_MACOS   = 5,  /* touches sda35 macos / slot / HKLAYOUT */
	VAYU_UFS_GUARD_ERR_OVERLAP_IOS27   = 6,  /* touches sda34 ios27 / slot @6275072 */
	VAYU_UFS_GUARD_ERR_OVERLAP_RO_SYS  = 7,  /* touches sda33 APFS root / cryptexes / darwin HKLAYOUT */
	VAYU_UFS_GUARD_ERR_OVERLAP_VARSTORE = 8, /* touches sda33 var_store slots 0..1 */
	VAYU_UFS_GUARD_ERR_OVERLAP_STAGE   = 9,  /* touches sda33 boot_tries / flash_stage / stage_head */
	VAYU_UFS_GUARD_ERR_OUTSIDE_UFS_VAR = 10  /* outside [VAYU_UFS_VAR_ABS_START, +VAYU_UFS_VAR_BLOCKS) */
} vayu_ufs_var_guard_rc_t;

/*
 * Strictly validate that a candidate write [abs_start, abs_start + blocks) on `lun`
 * targets ONLY `/dev/ufs_var` inside `sda33` (`darwin`) and has ZERO overlap with:
 *   - `boot` (sde49 on LUN 4) or any non-LUN-0 device
 *   - `sda32` (`userdata`)
 *   - `sda35` (`macos`, including boot slot `sda35@3670016` and `HKLAYOUT` `sda35@3686399`)
 *   - `sda34` (`ios27`, including boot slot `sda34@6275072`)
 *   - `sda33` read-only APFS root/cryptexes and `darwin HKLAYOUT` (`sda33@2097151`)
 *   - `sda33` `var_store` slots 0 & 1 (`sda33@2097152..3145727`)
 *   - `sda33` `boot_tries` + `flash_stage` + `stage_head` (`sda33@6258937..6291706`)
 */
static inline vayu_ufs_var_guard_rc_t
vayu_ufs_var_validate_write_range(uint32_t lun, uint64_t abs_start, uint64_t blocks)
{
	if (lun != VAYU_UFS_LUN_SDA) {
		return VAYU_UFS_GUARD_ERR_WRONG_LUN;
	}
	if (blocks == 0ULL) {
		return VAYU_UFS_GUARD_ERR_EMPTY;
	}
	if (UINT64_MAX - abs_start < blocks) {
		return VAYU_UFS_GUARD_ERR_OVERFLOW;
	}
	if (vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_SDA32_USERDATA_START_LBA, VAYU_SDA32_USERDATA_BLOCKS)) {
		return VAYU_UFS_GUARD_ERR_OVERLAP_USERDATA;
	}
	if (vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_SDA35_MACOS_START_LBA, VAYU_SDA35_MACOS_BLOCKS) ||
	    vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_MACOS_SLOT_ABS_START, VAYU_MACOS_SLOT_BLOCKS) ||
	    vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_MACOS_HKLAYOUT_ABS_START, VAYU_MACOS_HKLAYOUT_BLOCKS)) {
		return VAYU_UFS_GUARD_ERR_OVERLAP_MACOS;
	}
	if (vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_SDA34_IOS27_START_LBA, VAYU_SDA34_IOS27_BLOCKS) ||
	    vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_IOS27_SLOT_ABS_START, VAYU_IOS27_SLOT_BLOCKS)) {
		return VAYU_UFS_GUARD_ERR_OVERLAP_IOS27;
	}
	if (vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_SDA33_DARWIN_START_LBA, VAYU_DARWIN_WRITE_FIRST_REL) ||
	    vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_DARWIN_HKLAYOUT_ABS_START, VAYU_DARWIN_HKLAYOUT_BLOCKS)) {
		return VAYU_UFS_GUARD_ERR_OVERLAP_RO_SYS;
	}
	if (vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_DARWIN_VARSTORE_ABS_START, VAYU_DARWIN_VARSTORE_TOTAL_BLOCKS)) {
		return VAYU_UFS_GUARD_ERR_OVERLAP_VARSTORE;
	}
	if (vayu_ufs_lba_overlap(abs_start, blocks,
	    VAYU_DARWIN_BOOT_TRIES_ABS_START,
	    VAYU_DARWIN_BOOT_TRIES_BLOCKS + VAYU_DARWIN_STAGE_BLOCKS + VAYU_DARWIN_STAGE_HEAD_BLOCKS)) {
		return VAYU_UFS_GUARD_ERR_OVERLAP_STAGE;
	}
	if (!vayu_ufs_lba_inside(abs_start, blocks,
	    VAYU_UFS_VAR_ABS_START, VAYU_UFS_VAR_BLOCKS)) {
		return VAYU_UFS_GUARD_ERR_OUTSIDE_UFS_VAR;
	}
	return VAYU_UFS_GUARD_OK;
}

/* Convenience wrapper taking sda33-relative LBA start + block count. */
static inline vayu_ufs_var_guard_rc_t
vayu_ufs_var_validate_sda33_rel(uint64_t rel_start, uint64_t blocks)
{
	uint64_t abs_start = 0ULL;

	if (blocks == 0ULL) {
		return VAYU_UFS_GUARD_ERR_EMPTY;
	}
	if (!vayu_ufs_part_rel_to_abs(VAYU_SDA33_DARWIN_START_LBA, VAYU_SDA33_DARWIN_BLOCKS,
	    rel_start, blocks, &abs_start)) {
		return VAYU_UFS_GUARD_ERR_OUTSIDE_UFS_VAR;
	}
	return vayu_ufs_var_validate_write_range(VAYU_UFS_LUN_SDA, abs_start, blocks);
}

/* ---- HFSX Volume Header Quick Classifier ------------------------------------------------- */

#define VAYU_HFSX_SIG_HFSPLUS           0x482BU /* "H+" */
#define VAYU_HFSX_SIG_HFSX              0x4858U /* "HX" */
#define VAYU_HFSX_ATTR_UNMOUNTED        (1U << 8)
#define VAYU_HFSX_ATTR_JOURNALED        (1U << 13)
#define VAYU_HFSX_ATTR_INCONSISTENT     (1U << 14)

typedef enum vayu_f46_vhb_state {
	VAYU_VHB_INVALID      = 0,
	VAYU_VHB_CLEAN        = 1,
	VAYU_VHB_DIRTY        = 2,
	VAYU_VHB_INCONSISTENT = 3
} vayu_f46_vhb_state_t;

static inline vayu_f46_vhb_state_t
vayu_f46_vhb_classify(uint16_t sig, uint32_t attrs, uint32_t block_size, uint32_t total_blocks,
    uint64_t slice_blocks)
{
	uint64_t vol_bytes;
	uint64_t slice_bytes;

	if (sig != VAYU_HFSX_SIG_HFSX && sig != VAYU_HFSX_SIG_HFSPLUS) {
		return VAYU_VHB_INVALID;
	}
	if (block_size < 512U || (block_size & (block_size - 1U)) != 0U || total_blocks < 4U) {
		return VAYU_VHB_INVALID;
	}
	vol_bytes = (uint64_t)block_size * (uint64_t)total_blocks;
	slice_bytes = slice_blocks * VAYU_UFS_BLOCK_SIZE;
	if (slice_blocks != 0ULL && vol_bytes > slice_bytes) {
		return VAYU_VHB_INVALID;
	}
	if ((attrs & VAYU_HFSX_ATTR_INCONSISTENT) != 0U) {
		return VAYU_VHB_INCONSISTENT;
	}
	if ((attrs & VAYU_HFSX_ATTR_UNMOUNTED) == 0U) {
		return VAYU_VHB_DIRTY;
	}
	return VAYU_VHB_CLEAN;
}

/* ---- `fsck_hfs` Exit-Code Recovery State Machine (`vayu_var_fsck_r=1`, default 0) -------- */

/* Standard Apple fsck_hfs / hfsprogs exit codes */
#define VAYU_FSCK_RC_OK                 0
#define VAYU_FSCK_RC_QUICK_DIRTY        3
#define VAYU_FSCK_RC_REBOOT_NEEDED      4
#define VAYU_FSCK_RC_UNREPAIRED         8   /* e.g. Invalid record count (4, 368) under -fy */
#define VAYU_FSCK_RC_MAJOR_ERROR        47  /* -n -E major error */
#define VAYU_FSCK_RC_EXEC_MISSING       127

#define VAYU_F46_FSCK_REBUILD_MAX       1U

typedef enum vayu_f46_fsck_stage {
	VAYU_FSCK_STAGE_NONE            = 0,
	VAYU_FSCK_STAGE_FY              = 1,  /* fsck_hfs -fy */
	VAYU_FSCK_STAGE_REBUILD         = 2,  /* fsck_hfs -f -r -y (Catalog B-tree rebuild) */
	VAYU_FSCK_STAGE_VERIFY_N        = 3   /* fsck_hfs -fn (read-only post-rebuild verification) */
} vayu_f46_fsck_stage_t;

typedef enum vayu_f46_fsck_action {
	VAYU_FSCK_ACT_MOUNT_RW          = 0,  /* volume verified clean/mended -> proceed to RW mount */
	VAYU_FSCK_ACT_RUN_REBUILD       = 1,  /* invoke bounded fsck_hfs -f -r -y */
	VAYU_FSCK_ACT_RUN_VERIFY_N      = 2,  /* invoke fsck_hfs -fn to confirm rebuild succeeded */
	VAYU_FSCK_ACT_FALLBACK_RAMFS    = 3   /* do NOT mount RW; fall back to ephemeral RAMFS */
} vayu_f46_fsck_action_t;

/*
 * Decide the next recovery action after a `fsck_hfs` invocation.
 *
 * - `fsck_r_enabled` == false (`vayu_var_fsck_r=0`, default):
 *     Exact legacy semantics: exit 0 (or 4) -> MOUNT_RW; any failure -> FALLBACK_RAMFS.
 *     NEVER invokes `-r` catalog B-tree rebuild.
 * - `fsck_r_enabled` == true (`vayu_var_fsck_r=1`):
 *     - After STAGE_FY:
 *         * exit 0 or 4 -> MOUNT_RW
 *         * exit 8 (unrepaired catalog error such as `Invalid record count (4, 368)`)
 *           and `rebuilds_done < VAYU_F46_FSCK_REBUILD_MAX` -> RUN_REBUILD
 *         * exec missing (127), negative/signal (< 0), or rebuild budget exhausted -> FALLBACK_RAMFS
 *     - After STAGE_REBUILD (`-f -r -y`):
 *         * exit 0 or 4 -> RUN_VERIFY_N (`-fn` read-only check before trusting RW mount)
 *         * anything else -> FALLBACK_RAMFS
 *     - After STAGE_VERIFY_N (`-fn`):
 *         * exit 0 -> MOUNT_RW
 *         * anything else -> FALLBACK_RAMFS
 */
static inline vayu_f46_fsck_action_t
vayu_f46_fsck_decide(bool fsck_r_enabled, vayu_f46_fsck_stage_t stage, int exit_code,
    uint32_t rebuilds_done)
{
	if (exit_code < 0 || exit_code == VAYU_FSCK_RC_EXEC_MISSING) {
		return VAYU_FSCK_ACT_FALLBACK_RAMFS;
	}
	if (!fsck_r_enabled) {
		return (exit_code == VAYU_FSCK_RC_OK || exit_code == VAYU_FSCK_RC_REBOOT_NEEDED)
		    ? VAYU_FSCK_ACT_MOUNT_RW
		    : VAYU_FSCK_ACT_FALLBACK_RAMFS;
	}
	switch (stage) {
	case VAYU_FSCK_STAGE_FY:
		if (exit_code == VAYU_FSCK_RC_OK || exit_code == VAYU_FSCK_RC_REBOOT_NEEDED) {
			return VAYU_FSCK_ACT_MOUNT_RW;
		}
		if (exit_code == VAYU_FSCK_RC_UNREPAIRED &&
		    rebuilds_done < VAYU_F46_FSCK_REBUILD_MAX) {
			return VAYU_FSCK_ACT_RUN_REBUILD;
		}
		return VAYU_FSCK_ACT_FALLBACK_RAMFS;

	case VAYU_FSCK_STAGE_REBUILD:
		if (exit_code == VAYU_FSCK_RC_OK || exit_code == VAYU_FSCK_RC_REBOOT_NEEDED) {
			return VAYU_FSCK_ACT_RUN_VERIFY_N;
		}
		return VAYU_FSCK_ACT_FALLBACK_RAMFS;

	case VAYU_FSCK_STAGE_VERIFY_N:
		return (exit_code == VAYU_FSCK_RC_OK)
		    ? VAYU_FSCK_ACT_MOUNT_RW
		    : VAYU_FSCK_ACT_FALLBACK_RAMFS;

	case VAYU_FSCK_STAGE_NONE:
	default:
		return VAYU_FSCK_ACT_FALLBACK_RAMFS;
	}
}

/* ---- Clean-Unmount Handshake Constants (mirrors var_hfs.h:793-875) ----------------------- */

#define VAYU_VAR_UNMOUNT_NONE           0
#define VAYU_VAR_UNMOUNT_REGISTERED     1
#define VAYU_VAR_UNMOUNT_ASKED          2
#define VAYU_VAR_UNMOUNT_DONE           3
#define VAYU_VAR_UNMOUNT_FAILED         4

#define VAYU_VAR_UNMOUNT_WAIT_MS        5000U

static inline bool
vayu_f46_unmount_transition_valid(int current_state, int next_state)
{
	if (next_state == VAYU_VAR_UNMOUNT_NONE) {
		return true;
	}
	if (next_state == VAYU_VAR_UNMOUNT_REGISTERED) {
		return current_state != VAYU_VAR_UNMOUNT_ASKED;
	}
	if (next_state == VAYU_VAR_UNMOUNT_DONE || next_state == VAYU_VAR_UNMOUNT_FAILED) {
		return current_state == VAYU_VAR_UNMOUNT_ASKED;
	}
	return false;
}

#endif /* VAYU_UFS_VAR_F46_LOGIC_H */
