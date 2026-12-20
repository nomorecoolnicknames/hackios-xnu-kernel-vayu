/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * vayu_venus_f42_logic.h -- Track F42-06 (iOS 27 SM8150 Venus HW Video Codec Bring-Up)
 *
 * Pure C11, zero-float, host-testable state machine for:
 *   1. Mode 4 (VAYU_VENUS_POWER_GDSC_THEN_REST, tolerant MMCC = 1) forward step table
 *      and exact reverse teardown order.
 *   2. g_gdsc_mask gating for gcc video_axi0 (0x10b024, mask & 2) and gcc video_axi1
 *      (0x10b028, mask & 4) across both clock enable and block reset pulse.
 *   3. Deferred wrapper MMCC handshake (0xaa0e0094 / 0xaa0e0090, and 0xaa0e0114 /
 *      0xaa0e0110 when mask & 4) with tolerant SW-controlled fallback when no ACK.
 *   4. Boot-arg resolution (vayu_venus_vt=1 -> g_pwr=4, g_voted=1, g_gdsc_mask|=2,
 *      overridable via vayu_venus_pwr=N and vayu_venus27_voted=0; zero impact when
 *      vayu_venus_vt=0 and vayu_venus27=0).
 *   5. Firmware lookup directories (/fw, /private/bootstrap/fw, /redwood/fw) and
 *      pil_video_region invariant (0x97600000, 5 MiB; never 0x96e00000).
 */
#ifndef _VAYU_VENUS_F42_LOGIC_H_
#define _VAYU_VENUS_F42_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- SM8150 Venus hardware register addresses & bit masks --------------------------------------- */

#define VAYU_VENUS_GCC_BASE             0x00100000u
#define VAYU_VENUS_GCC_AHB_OFF          0x0000b004u     /* 0x10b004 */
#define VAYU_VENUS_GCC_XO_OFF           0x0000b040u     /* 0x10b040 */
#define VAYU_VENUS_GCC_AXIC_OFF         0x0000b02cu     /* 0x10b02c */
#define VAYU_VENUS_GCC_AXI0_OFF         0x0000b024u     /* 0x10b024 */
#define VAYU_VENUS_GCC_AXI1_OFF         0x0000b028u     /* 0x10b028 */

#define VAYU_VENUS_GCC_AHB_PHYS         (VAYU_VENUS_GCC_BASE + VAYU_VENUS_GCC_AHB_OFF)
#define VAYU_VENUS_GCC_XO_PHYS          (VAYU_VENUS_GCC_BASE + VAYU_VENUS_GCC_XO_OFF)
#define VAYU_VENUS_GCC_AXIC_PHYS        (VAYU_VENUS_GCC_BASE + VAYU_VENUS_GCC_AXIC_OFF)
#define VAYU_VENUS_GCC_AXI0_PHYS        (VAYU_VENUS_GCC_BASE + VAYU_VENUS_GCC_AXI0_OFF)
#define VAYU_VENUS_GCC_AXI1_PHYS        (VAYU_VENUS_GCC_BASE + VAYU_VENUS_GCC_AXI1_OFF)

#define VAYU_VENUS_VIDEOC_BASE          0x0ab00000u
#define VAYU_VENUS_PLL0_OFF             0x0000042cu     /* 0xab0042c */
#define VAYU_VENUS_IRIS_CMD_OFF         0x000007f0u     /* 0xab007f0 */
#define VAYU_VENUS_IRIS_CFG_OFF         0x000007f4u     /* 0xab007f4 */
#define VAYU_VENUS_GDSC_MVSC_OFF        0x00000814u     /* 0xab00814 */
#define VAYU_VENUS_MVSC_CORE_OFF        0x00000850u     /* 0xab00850 */
#define VAYU_VENUS_GDSC_MVS0_OFF        0x00000874u     /* 0xab00874 */
#define VAYU_VENUS_MVS0_CORE_OFF        0x00000890u     /* 0xab00890 */
#define VAYU_VENUS_GDSC_MVS1_OFF        0x000008b4u     /* 0xab008b4 */
#define VAYU_VENUS_MVS1_CORE_OFF        0x000008d0u     /* 0xab008d0 */
#define VAYU_VENUS_IRIS_AHB_OFF         0x000008f4u     /* 0xab008f4 */
#define VAYU_VENUS_CC_XO_OFF            0x00000984u     /* 0xab00984 */

#define VAYU_VENUS_PHYS                 0x0aa00000u
#define VAYU_VENUS_WRAPPER_OFF          0x000e0000u
#define VAYU_VENUS_CPU_CS_OFF           0x000d2000u
#define VAYU_VENUS_WRAPPER_INTR_MASK    0x10u
#define VAYU_VENUS_WRAPPER_INTR_CLEAR   0x14u
#define VAYU_VENUS_WRAPPER_VCODEC0_STAT 0x90u
#define VAYU_VENUS_WRAPPER_VCODEC0_CTRL 0x94u
#define VAYU_VENUS_WRAPPER_VCODEC1_STAT 0x110u
#define VAYU_VENUS_WRAPPER_VCODEC1_CTRL 0x114u
#define VAYU_VENUS_CPU_CS_A2HSOFTINTCLR 0x1cu
#define VAYU_VENUS_INTR_ALL             0x1cu

/* CBCR / GDSCR bit definitions */
#define VAYU_VENUS_CBCR_ENABLE          (1u << 0)
#define VAYU_VENUS_CBCR_ARES            (1u << 2)
#define VAYU_VENUS_CBCR_CLK_OFF         (1u << 31)

#define VAYU_VENUS_GDSCR_SW_COLLAPSE    (1u << 0)
#define VAYU_VENUS_GDSCR_HW_CONTROL     (1u << 1)
#define VAYU_VENUS_GDSCR_SW_OVERRIDE    (1u << 2)
#define VAYU_VENUS_GDSCR_PWR_ON         (1u << 31)

#define VAYU_VENUS_MMCC_STATUS_ACK      (1u << 1)

/* GDSC mask bits */
#define VAYU_VENUS_GDSC_MASK_MVSC       (1u << 0)
#define VAYU_VENUS_GDSC_MASK_MVS0       (1u << 1)
#define VAYU_VENUS_GDSC_MASK_MVS1       (1u << 2)

/* PAS & PIL memory region invariants (sm8150.dtsi:639-643, :1911-1938) */
#define VAYU_VENUS_PAS_ID               9u
#define VAYU_VENUS_PIL_PHYS             0x97600000u
#define VAYU_VENUS_PIL_SIZE             0x00500000u
#define VAYU_VENUS_PIL_FORBIDDEN_PHYS   0x96e00000u

/* ---- Power step enum & mode constants (ABI-identical to bsd/sys/vayu_venus_pwr.h) --------------- */

enum vayu_venus_f42_step {
	VAYU_VENUS_F42_RAILS = 1,
	VAYU_VENUS_F42_BCM,
	VAYU_VENUS_F42_GCC_AHB,
	VAYU_VENUS_F42_GCC_REST,
	VAYU_VENUS_F42_CC_XO,
	VAYU_VENUS_F42_PLL0,
	VAYU_VENUS_F42_IRIS_RCG,
	VAYU_VENUS_F42_IRIS_AHB,
	VAYU_VENUS_F42_MVSC_CORE,
	VAYU_VENUS_F42_MVS0_CORE,
	VAYU_VENUS_F42_MVS1_CORE,
	VAYU_VENUS_F42_GDSC_MVSC,
	VAYU_VENUS_F42_GDSC_MVS0,
	VAYU_VENUS_F42_GDSC_MVS1,
	VAYU_VENUS_F42_RESETS,
	VAYU_VENUS_F42_GCC_XO,
	VAYU_VENUS_F42_GCC_AXIC,
	VAYU_VENUS_F42_GCC_AXI0,
	VAYU_VENUS_F42_GCC_AXI1,
	VAYU_VENUS_F42_MMCC_HANDSHAKE,
	VAYU_VENUS_F42_STEPS
};

#define VAYU_VENUS_F42_MODE_LEGACY          0u
#define VAYU_VENUS_F42_MODE_CLOCKS_FIRST_1  1u
#define VAYU_VENUS_F42_MODE_CLOCKS_FIRST_0  2u
#define VAYU_VENUS_F42_MODE_LEGACY_1        3u
#define VAYU_VENUS_F42_MODE_GDSC_THEN_REST  4u
#define VAYU_VENUS_F42_MODES                5u

static inline int
vayu_venus_f42_mmcc_control(uint32_t mode)
{
	switch (mode) {
	case VAYU_VENUS_F42_MODE_CLOCKS_FIRST_1:
	case VAYU_VENUS_F42_MODE_LEGACY_1:
	case VAYU_VENUS_F42_MODE_GDSC_THEN_REST:
		return 1;
	case VAYU_VENUS_F42_MODE_CLOCKS_FIRST_0:
		return 0;
	default:
		return -1;
	}
}

static inline bool
vayu_venus_f42_clocks_first(uint32_t mode)
{
	return mode == VAYU_VENUS_F42_MODE_CLOCKS_FIRST_1 ||
	       mode == VAYU_VENUS_F42_MODE_CLOCKS_FIRST_0;
}

static inline bool
vayu_venus_f42_mmcc_deferred(uint32_t mode)
{
	return mode == VAYU_VENUS_F42_MODE_GDSC_THEN_REST;
}

static inline bool
vayu_venus_f42_need_mvs0(uint32_t gdsc_mask)
{
	return (gdsc_mask & VAYU_VENUS_GDSC_MASK_MVS0) != 0u;
}

static inline bool
vayu_venus_f42_need_mvs1(uint32_t gdsc_mask)
{
	return (gdsc_mask & VAYU_VENUS_GDSC_MASK_MVS1) != 0u;
}

static inline unsigned
vayu_venus_f42_power_plan(uint32_t mode, uint8_t *steps, unsigned capacity)
{
	static const uint8_t legacy[] = {
		VAYU_VENUS_F42_RAILS, VAYU_VENUS_F42_BCM, VAYU_VENUS_F42_GCC_AHB,
		VAYU_VENUS_F42_GDSC_MVSC, VAYU_VENUS_F42_GDSC_MVS0, VAYU_VENUS_F42_GDSC_MVS1,
		VAYU_VENUS_F42_GCC_REST, VAYU_VENUS_F42_CC_XO, VAYU_VENUS_F42_PLL0,
		VAYU_VENUS_F42_IRIS_RCG, VAYU_VENUS_F42_IRIS_AHB, VAYU_VENUS_F42_MVSC_CORE,
		VAYU_VENUS_F42_MVS0_CORE, VAYU_VENUS_F42_MVS1_CORE, VAYU_VENUS_F42_RESETS,
	};
	static const uint8_t clocks_first[] = {
		VAYU_VENUS_F42_RAILS, VAYU_VENUS_F42_BCM, VAYU_VENUS_F42_GCC_AHB,
		VAYU_VENUS_F42_GCC_REST, VAYU_VENUS_F42_CC_XO, VAYU_VENUS_F42_PLL0,
		VAYU_VENUS_F42_IRIS_RCG, VAYU_VENUS_F42_IRIS_AHB, VAYU_VENUS_F42_MVSC_CORE,
		VAYU_VENUS_F42_MVS0_CORE, VAYU_VENUS_F42_MVS1_CORE, VAYU_VENUS_F42_GDSC_MVSC,
		VAYU_VENUS_F42_GDSC_MVS0, VAYU_VENUS_F42_GDSC_MVS1, VAYU_VENUS_F42_RESETS,
	};
	static const uint8_t gdsc_then_rest[] = {
		/* 1 */ VAYU_VENUS_F42_RAILS,
		/* 2 */ VAYU_VENUS_F42_BCM,
		/* 3 */ VAYU_VENUS_F42_GCC_AHB,
		/* 4 */ VAYU_VENUS_F42_CC_XO, VAYU_VENUS_F42_GCC_XO,
		/* 5 */ VAYU_VENUS_F42_PLL0, VAYU_VENUS_F42_IRIS_RCG, VAYU_VENUS_F42_IRIS_AHB,
		/* 6 */ VAYU_VENUS_F42_GDSC_MVSC,
		/* 7 */ VAYU_VENUS_F42_MVSC_CORE, VAYU_VENUS_F42_GCC_AXIC,
		/* 8 */ VAYU_VENUS_F42_GDSC_MVS0,
		/* 9 */ VAYU_VENUS_F42_MVS0_CORE, VAYU_VENUS_F42_GCC_AXI0,
		/* 10 */ VAYU_VENUS_F42_GDSC_MVS1, VAYU_VENUS_F42_MVS1_CORE, VAYU_VENUS_F42_GCC_AXI1,
		/* 11 */ VAYU_VENUS_F42_MMCC_HANDSHAKE,
		/* 12 */ VAYU_VENUS_F42_RESETS,
	};
	const uint8_t *from;
	unsigned count;

	if (mode == VAYU_VENUS_F42_MODE_GDSC_THEN_REST) {
		from = gdsc_then_rest;
		count = (unsigned)(sizeof(gdsc_then_rest) / sizeof(gdsc_then_rest[0]));
	} else if (vayu_venus_f42_clocks_first(mode)) {
		from = clocks_first;
		count = (unsigned)(sizeof(clocks_first) / sizeof(clocks_first[0]));
	} else {
		from = legacy;
		count = (unsigned)(sizeof(legacy) / sizeof(legacy[0]));
	}

	if (steps == NULL || capacity < count) {
		return 0u;
	}
	for (unsigned i = 0u; i < count; i++) {
		steps[i] = from[i];
	}
	return count;
}

/*
 * Exact reverse teardown step sequence for mode 4 (steps 11 -> 1; RESETS has no teardown
 * and RAILS are shared so they stay voted).
 */
static inline unsigned
vayu_venus_f42_teardown_plan(uint32_t mode, uint8_t *steps, unsigned capacity)
{
	static const uint8_t mode4_down[] = {
		VAYU_VENUS_F42_MMCC_HANDSHAKE,
		VAYU_VENUS_F42_GCC_AXI1,
		VAYU_VENUS_F42_MVS1_CORE,
		VAYU_VENUS_F42_GDSC_MVS1,
		VAYU_VENUS_F42_GCC_AXI0,
		VAYU_VENUS_F42_MVS0_CORE,
		VAYU_VENUS_F42_GDSC_MVS0,
		VAYU_VENUS_F42_GCC_AXIC,
		VAYU_VENUS_F42_MVSC_CORE,
		VAYU_VENUS_F42_GDSC_MVSC,
		VAYU_VENUS_F42_IRIS_AHB,
		VAYU_VENUS_F42_IRIS_RCG,
		VAYU_VENUS_F42_PLL0,
		VAYU_VENUS_F42_GCC_XO,
		VAYU_VENUS_F42_CC_XO,
		VAYU_VENUS_F42_GCC_AHB,
		VAYU_VENUS_F42_BCM,
	};
	static const uint8_t legacy_down[] = {
		VAYU_VENUS_F42_MVS1_CORE, VAYU_VENUS_F42_MVS0_CORE, VAYU_VENUS_F42_MVSC_CORE,
		VAYU_VENUS_F42_IRIS_AHB, VAYU_VENUS_F42_CC_XO,
		VAYU_VENUS_F42_IRIS_RCG, VAYU_VENUS_F42_PLL0,
		VAYU_VENUS_F42_GDSC_MVS1, VAYU_VENUS_F42_GDSC_MVS0, VAYU_VENUS_F42_GDSC_MVSC,
		VAYU_VENUS_F42_GCC_REST, VAYU_VENUS_F42_GCC_AHB, VAYU_VENUS_F42_BCM,
	};
	const uint8_t *from = vayu_venus_f42_mmcc_deferred(mode) ? mode4_down : legacy_down;
	unsigned count = vayu_venus_f42_mmcc_deferred(mode)
	    ? (unsigned)(sizeof(mode4_down) / sizeof(mode4_down[0]))
	    : (unsigned)(sizeof(legacy_down) / sizeof(legacy_down[0]));

	if (steps == NULL || capacity < count) {
		return 0u;
	}
	for (unsigned i = 0u; i < count; i++) {
		steps[i] = from[i];
	}
	return count;
}

/* ---- Boot-arg resolution model (exact match to vayu_venus_init) --------------------------------- */

struct vayu_venus_f42_boot_args {
	bool have_vt;
	uint32_t vt_mode;
	bool have_venus27;
	uint32_t venus27;
	bool have_real;
	uint32_t real;
	bool have_hfi;
	uint32_t hfi;
	bool have_gdsc;
	uint32_t gdsc;
	bool have_pwr;
	uint32_t pwr;
	bool have_voted;
	uint32_t voted;
};

struct vayu_venus_f42_boot_cfg {
	bool active;
	uint32_t vt_mode;
	uint32_t level;
	uint32_t hfi;
	uint32_t gdsc_mask;
	uint32_t pwr;
	uint32_t voted;
};

static inline void
vayu_venus_f42_resolve_boot(const struct vayu_venus_f42_boot_args *in,
    struct vayu_venus_f42_boot_cfg *out)
{
	uint32_t vt = in->have_vt ? in->vt_mode : 0u;
	uint32_t level = in->have_venus27 ? in->venus27 : 0u;
	uint32_t real = in->have_real ? (in->real > 2u ? 2u : in->real) : 0u;
	uint32_t hfi = 0u;
	uint32_t gdsc_mask = 1u;
	uint32_t pwr = VAYU_VENUS_F42_MODE_LEGACY;
	uint32_t voted = 0u;

	out->active = false;
	out->vt_mode = 0u;
	out->level = 0u;
	out->hfi = 0u;
	out->gdsc_mask = 0u;
	out->pwr = VAYU_VENUS_F42_MODE_LEGACY;
	out->voted = 0u;

	if (vt != 0u) {
		level = 2u;
		hfi = 1u;
		gdsc_mask |= VAYU_VENUS_GDSC_MASK_MVS0;
	} else if (!in->have_venus27) {
		if (real != 0u) {
			level = 1u;
		} else {
			return;
		}
	} else if (level == 0u) {
		return;
	}

	if (level > 2u) {
		level = 2u;
	}
	if (in->have_hfi) {
		hfi = in->hfi;
	}
	if (level >= 2u && hfi == 0u) {
		level = 1u;
	}
	if (in->have_gdsc) {
		gdsc_mask = in->gdsc;
	}
	gdsc_mask &= 7u;
	if (gdsc_mask == 0u) {
		gdsc_mask = 1u;
	}
	if (level >= 2u) {
		gdsc_mask |= VAYU_VENUS_GDSC_MASK_MVS0;
	}

	if (in->have_pwr) {
		pwr = in->pwr;
	} else if (vt != 0u) {
		pwr = VAYU_VENUS_F42_MODE_GDSC_THEN_REST;
	}
	if (pwr >= VAYU_VENUS_F42_MODES) {
		pwr = VAYU_VENUS_F42_MODE_LEGACY;
	}

	if (in->have_voted) {
		voted = in->voted;
	} else if (vt != 0u || pwr == VAYU_VENUS_F42_MODE_GDSC_THEN_REST) {
		voted = 1u;
	}

	out->active = true;
	out->vt_mode = vt;
	out->level = level;
	out->hfi = hfi;
	out->gdsc_mask = gdsc_mask;
	out->pwr = pwr;
	out->voted = voted;
}

/* ---- Simulated SM8150 Venus hardware state & step executor -------------------------------------- */

#define VAYU_VENUS_F42_TRACE_MAX 64u

enum vayu_venus_f42_fail_reason {
	VAYU_VENUS_F42_OK = 0,
	VAYU_VENUS_F42_ERR_BAD_PLAN,
	VAYU_VENUS_F42_ERR_GCC_AHB,
	VAYU_VENUS_F42_ERR_GCC_AXIC_CLK_OFF,
	VAYU_VENUS_F42_ERR_GCC_AXI0_CLK_OFF,
	VAYU_VENUS_F42_ERR_GCC_AXI1_CLK_OFF,
	VAYU_VENUS_F42_ERR_VOTED_CLK,
	VAYU_VENUS_F42_ERR_GDSC_NO_PWR_ON,
	VAYU_VENUS_F42_ERR_MMCC_FATAL_NO_ACK,
	VAYU_VENUS_F42_ERR_TEARDOWN_ORDER,
};

struct vayu_venus_f42_hw {
	/* Simulated hardware knobs */
	bool mmcc0_will_ack;
	bool mmcc1_will_ack;
	bool mvs0_hw_ctrl_initial;
	bool mvs1_hw_ctrl_initial;
	uint8_t inject_fail_step;       /* 0 = none, else enum vayu_venus_f42_step to fail */

	/* Live hardware registers / states */
	bool rails_on;
	bool bcm_mm3_on;
	bool bcm_shared_on;

	uint32_t cbcr_gcc_ahb;          /* 0x10b004 */
	uint32_t cbcr_gcc_xo;           /* 0x10b040 */
	uint32_t cbcr_gcc_axic;         /* 0x10b02c */
	uint32_t cbcr_gcc_axi0;         /* 0x10b024 */
	uint32_t cbcr_gcc_axi1;         /* 0x10b028 */

	uint32_t cbcr_cc_xo;            /* 0xab00984 */
	bool pll0_on;                   /* 0xab0042c */
	bool iris_rcg_set;              /* 0xab007f0/7f4 */
	uint32_t cbcr_iris_ahb;         /* 0xab008f4 */
	uint32_t cbcr_mvsc_core;        /* 0xab00850 */
	uint32_t cbcr_mvs0_core;        /* 0xab00890 */
	uint32_t cbcr_mvs1_core;        /* 0xab008d0 */

	uint32_t gdscr_mvsc;            /* 0xab00814 */
	uint32_t gdscr_mvs0;            /* 0xab00874 */
	uint32_t gdscr_mvs1;            /* 0xab008b4 */

	uint32_t mmcc0_ctrl;            /* wrapper + 0x94 */
	uint32_t mmcc0_status;          /* wrapper + 0x90 */
	uint32_t mmcc1_ctrl;            /* wrapper + 0x114 */
	uint32_t mmcc1_status;          /* wrapper + 0x110 */

	uint32_t wrapper_intr_mask;     /* wrapper + 0x10 */
	uint32_t cpu_a2h_clr;           /* cpu_cs + 0x1c */
	uint32_t wrapper_intr_clr;      /* wrapper + 0x14 */

	/* Reset pulse counters */
	uint32_t reset_axic_cnt;
	uint32_t reset_mvsc_cnt;
	uint32_t reset_axi0_cnt;
	uint32_t reset_axi1_cnt;

	/* Driver ownership bookkeeping (mirrors vayu_venus.c static bools) */
	bool ours_gcc_ahb, ours_gcc_xo, ours_gcc_axic, ours_gcc_axi0, ours_gcc_axi1;
	bool ours_cc_xo, ours_iris_ahb, ours_mvsc_core, ours_mvs0_core, ours_mvs1_core;
	bool ours_pll0, ours_rcg;
	bool ours_gdsc[3];
	bool ours_wrapper[3];
	bool gdsc_hw_old[3];
	uint32_t wrapper_old[3];

	/* Diagnostic flags & trace */
	bool mmcc0_acked;
	bool mmcc1_acked;
	bool mmcc0_touched;
	bool mmcc1_touched;
	bool mvs1_touched;
	bool axi1_touched;
	bool teardown_order_violation;
	enum vayu_venus_f42_fail_reason fail_reason;
	uint8_t failed_step;

	uint8_t up_trace[VAYU_VENUS_F42_TRACE_MAX];
	unsigned up_trace_len;
	uint8_t down_trace[VAYU_VENUS_F42_TRACE_MAX];
	unsigned down_trace_len;
};

static inline void
vayu_venus_f42_hw_init(struct vayu_venus_f42_hw *hw, bool mmcc0_ack, bool mmcc1_ack)
{
	const struct vayu_venus_f42_hw zero = { 0 };
	*hw = zero;
	hw->mmcc0_will_ack = mmcc0_ack;
	hw->mmcc1_will_ack = mmcc1_ack;
	hw->mvs0_hw_ctrl_initial = true;
	hw->mvs1_hw_ctrl_initial = true;

	/* Hardware reset defaults: branches off (CLK_OFF=1), GDSCs collapsed (SW_COLLAPSE=1) */
	hw->cbcr_gcc_ahb = VAYU_VENUS_CBCR_CLK_OFF;
	hw->cbcr_gcc_xo = VAYU_VENUS_CBCR_CLK_OFF;
	hw->cbcr_gcc_axic = 0x80004220u;
	hw->cbcr_gcc_axi0 = 0x80004220u;        /* becomes 0x80004221 if enabled before MVS0 GDSC! */
	hw->cbcr_gcc_axi1 = 0x80004220u;
	hw->cbcr_cc_xo = VAYU_VENUS_CBCR_CLK_OFF;
	hw->cbcr_iris_ahb = 0u;                 /* SM8150 voted branch: CLK_OFF=0, enable reads 0 */
	hw->cbcr_mvsc_core = VAYU_VENUS_CBCR_CLK_OFF;
	hw->cbcr_mvs0_core = 0u;
	hw->cbcr_mvs1_core = 0u;

	hw->gdscr_mvsc = VAYU_VENUS_GDSCR_SW_COLLAPSE;
	hw->gdscr_mvs0 = VAYU_VENUS_GDSCR_SW_COLLAPSE | VAYU_VENUS_GDSCR_HW_CONTROL;
	hw->gdscr_mvs1 = VAYU_VENUS_GDSCR_SW_COLLAPSE | VAYU_VENUS_GDSCR_HW_CONTROL;
	hw->wrapper_intr_mask = 0x1cu;          /* non-zero before step 12 masks it to 0 */
}

static inline void
vayu_venus_f42_trace_up(struct vayu_venus_f42_hw *hw, uint8_t step)
{
	if (hw->up_trace_len < VAYU_VENUS_F42_TRACE_MAX) {
		hw->up_trace[hw->up_trace_len++] = step;
	}
}

static inline void
vayu_venus_f42_trace_down(struct vayu_venus_f42_hw *hw, uint8_t step)
{
	if (hw->down_trace_len < VAYU_VENUS_F42_TRACE_MAX) {
		hw->down_trace[hw->down_trace_len++] = step;
	}
}

static inline bool
vayu_venus_f42_sim_mmcc(struct vayu_venus_f42_hw *hw, unsigned idx, uint32_t mode, uint32_t gdsc_mask)
{
	int mmcc = vayu_venus_f42_mmcc_control(mode);
	uint32_t req = mmcc < 0 ? 0u : (uint32_t)mmcc;
	uint32_t *ctrl = (idx == 1u) ? &hw->mmcc0_ctrl : &hw->mmcc1_ctrl;
	uint32_t *stat = (idx == 1u) ? &hw->mmcc0_status : &hw->mmcc1_status;
	uint32_t *gdscr = (idx == 1u) ? &hw->gdscr_mvs0 : &hw->gdscr_mvs1;
	bool will_ack = (idx == 1u) ? hw->mmcc0_will_ack : hw->mmcc1_will_ack;
	bool *acked_out = (idx == 1u) ? &hw->mmcc0_acked : &hw->mmcc1_acked;
	bool *touched_out = (idx == 1u) ? &hw->mmcc0_touched : &hw->mmcc1_touched;
	uint32_t mask_bit = (idx == 1u) ? VAYU_VENUS_GDSC_MASK_MVS0 : VAYU_VENUS_GDSC_MASK_MVS1;

	if ((gdsc_mask & mask_bit) == 0u) {
		return true;
	}
	*touched_out = true;
	hw->wrapper_old[idx] = *ctrl;
	hw->ours_wrapper[idx] = true;
	*ctrl = req;

	/* On SM8150, MMCC ack requires GDSC PWR_ON + core clock + AXI clock + request==1 */
	bool clocks_ready = (idx == 1u)
	    ? (((hw->gdscr_mvs0 & VAYU_VENUS_GDSCR_PWR_ON) != 0u) && hw->ours_mvs0_core &&
	       ((hw->cbcr_gcc_axi0 & VAYU_VENUS_CBCR_CLK_OFF) == 0u))
	    : (((hw->gdscr_mvs1 & VAYU_VENUS_GDSCR_PWR_ON) != 0u) && hw->ours_mvs1_core &&
	       ((hw->cbcr_gcc_axi1 & VAYU_VENUS_CBCR_CLK_OFF) == 0u));

	bool acked = will_ack && clocks_ready && (req == 1u);
	*stat = acked ? VAYU_VENUS_MMCC_STATUS_ACK : 0u;
	*acked_out = acked;

	if (!acked) {
		if (mmcc < 0) {
			hw->fail_reason = VAYU_VENUS_F42_ERR_MMCC_FATAL_NO_ACK;
			return false;
		}
		/* Tolerant mode: keep domain SW-controlled (bit 1 HW_CONTROL MUST remain 0) */
		return true;
	}

	if (mmcc >= 0 && hw->ours_gdsc[idx]) {
		*gdscr |= VAYU_VENUS_GDSCR_HW_CONTROL;
	}
	return true;
}

static inline bool
vayu_venus_f42_sim_gdsc_up(struct vayu_venus_f42_hw *hw, unsigned idx, uint32_t mode, uint32_t gdsc_mask)
{
	uint32_t mask_bit = 1u << idx;
	uint32_t *gdscr = (idx == 0u) ? &hw->gdscr_mvsc : ((idx == 1u) ? &hw->gdscr_mvs0 : &hw->gdscr_mvs1);
	bool hw_trig = (idx != 0u);
	int mmcc = vayu_venus_f42_mmcc_control(mode);

	if ((gdsc_mask & mask_bit) == 0u) {
		return true;
	}
	if (idx == 2u) {
		hw->mvs1_touched = true;
	}
	if ((*gdscr & VAYU_VENUS_GDSCR_PWR_ON) == 0u) {
		hw->ours_gdsc[idx] = true;
		if (hw_trig) {
			hw->gdsc_hw_old[idx] = (*gdscr & VAYU_VENUS_GDSCR_HW_CONTROL) != 0u;
			*gdscr &= ~VAYU_VENUS_GDSCR_HW_CONTROL;
		}
		*gdscr &= ~(VAYU_VENUS_GDSCR_SW_COLLAPSE | VAYU_VENUS_GDSCR_SW_OVERRIDE);
		/* Hardware asserts PWR_ON only if HW_CONTROL was cleared */
		if ((*gdscr & VAYU_VENUS_GDSCR_HW_CONTROL) != 0u) {
			hw->fail_reason = VAYU_VENUS_F42_ERR_GDSC_NO_PWR_ON;
			return false;
		}
		*gdscr |= VAYU_VENUS_GDSCR_PWR_ON;
		if (hw_trig && mmcc < 0) {
			*gdscr |= VAYU_VENUS_GDSCR_HW_CONTROL;
		}
	}
	if (idx != 0u && !vayu_venus_f42_mmcc_deferred(mode)) {
		return vayu_venus_f42_sim_mmcc(hw, idx, mode, gdsc_mask);
	}
	return true;
}

static inline bool
vayu_venus_f42_sim_gcc_axic_up(struct vayu_venus_f42_hw *hw)
{
	hw->ours_gcc_axic = true;
	hw->cbcr_gcc_axic |= VAYU_VENUS_CBCR_ENABLE;
	if ((hw->gdscr_mvsc & VAYU_VENUS_GDSCR_PWR_ON) == 0u) {
		hw->fail_reason = VAYU_VENUS_F42_ERR_GCC_AXIC_CLK_OFF;
		return false;
	}
	hw->cbcr_gcc_axic &= ~VAYU_VENUS_CBCR_CLK_OFF;
	return true;
}

static inline bool
vayu_venus_f42_sim_gcc_axi0_up(struct vayu_venus_f42_hw *hw, uint32_t gdsc_mask)
{
	if (!vayu_venus_f42_need_mvs0(gdsc_mask)) {
		return true;
	}
	hw->ours_gcc_axi0 = true;
	hw->cbcr_gcc_axi0 |= VAYU_VENUS_CBCR_ENABLE;
	/* Exact SM8150 hardware behavior observed on i27-f41b: CLK_OFF stays 1 (0x80004221)
	 * unless GDSC_MVS0 is powered on! */
	if ((hw->gdscr_mvs0 & VAYU_VENUS_GDSCR_PWR_ON) == 0u) {
		hw->fail_reason = VAYU_VENUS_F42_ERR_GCC_AXI0_CLK_OFF;
		return false;
	}
	hw->cbcr_gcc_axi0 &= ~VAYU_VENUS_CBCR_CLK_OFF;
	return true;
}

static inline bool
vayu_venus_f42_sim_gcc_axi1_up(struct vayu_venus_f42_hw *hw, uint32_t gdsc_mask)
{
	if (!vayu_venus_f42_need_mvs1(gdsc_mask)) {
		return true;
	}
	hw->axi1_touched = true;
	hw->ours_gcc_axi1 = true;
	hw->cbcr_gcc_axi1 |= VAYU_VENUS_CBCR_ENABLE;
	if ((hw->gdscr_mvs1 & VAYU_VENUS_GDSCR_PWR_ON) == 0u) {
		hw->fail_reason = VAYU_VENUS_F42_ERR_GCC_AXI1_CLK_OFF;
		return false;
	}
	hw->cbcr_gcc_axi1 &= ~VAYU_VENUS_CBCR_CLK_OFF;
	return true;
}

static inline bool
vayu_venus_f42_exec_step(struct vayu_venus_f42_hw *hw, uint8_t step,
    uint32_t mode, uint32_t gdsc_mask, uint32_t voted)
{
	vayu_venus_f42_trace_up(hw, step);
	if (hw->inject_fail_step != 0u && hw->inject_fail_step == step) {
		hw->fail_reason = VAYU_VENUS_F42_ERR_GDSC_NO_PWR_ON;
		hw->failed_step = step;
		return false;
	}
	switch (step) {
	case VAYU_VENUS_F42_RAILS:
		hw->rails_on = true;
		return true;
	case VAYU_VENUS_F42_BCM:
		hw->bcm_mm3_on = true;
		hw->bcm_shared_on = true;
		return true;
	case VAYU_VENUS_F42_GCC_AHB:
		hw->ours_gcc_ahb = true;
		hw->cbcr_gcc_ahb = VAYU_VENUS_CBCR_ENABLE;
		return true;
	case VAYU_VENUS_F42_GCC_XO:
		hw->ours_gcc_xo = true;
		hw->cbcr_gcc_xo = VAYU_VENUS_CBCR_ENABLE;
		return true;
	case VAYU_VENUS_F42_GCC_AXIC:
		if (!vayu_venus_f42_sim_gcc_axic_up(hw)) {
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_GCC_AXI0:
		if (!vayu_venus_f42_sim_gcc_axi0_up(hw, gdsc_mask)) {
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_GCC_AXI1:
		if (!vayu_venus_f42_sim_gcc_axi1_up(hw, gdsc_mask)) {
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_GCC_REST:
		hw->ours_gcc_xo = true;
		hw->cbcr_gcc_xo = VAYU_VENUS_CBCR_ENABLE;
		if (!vayu_venus_f42_sim_gcc_axic_up(hw) ||
		    !vayu_venus_f42_sim_gcc_axi0_up(hw, gdsc_mask) ||
		    !vayu_venus_f42_sim_gcc_axi1_up(hw, gdsc_mask)) {
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_CC_XO:
		hw->ours_cc_xo = true;
		hw->cbcr_cc_xo = VAYU_VENUS_CBCR_ENABLE;
		return true;
	case VAYU_VENUS_F42_PLL0:
		hw->ours_pll0 = true;
		hw->pll0_on = true;
		return true;
	case VAYU_VENUS_F42_IRIS_RCG:
		hw->ours_rcg = true;
		hw->iris_rcg_set = true;
		return true;
	case VAYU_VENUS_F42_IRIS_AHB:
		hw->ours_iris_ahb = true;
		/* Voted branch on SM8150: reads 0 (CLK_OFF=0), requires voted!=0 */
		if (voted == 0u) {
			hw->fail_reason = VAYU_VENUS_F42_ERR_VOTED_CLK;
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_MVSC_CORE:
		hw->ours_mvsc_core = true;
		hw->cbcr_mvsc_core = VAYU_VENUS_CBCR_ENABLE;
		return true;
	case VAYU_VENUS_F42_MVS0_CORE:
		if (!vayu_venus_f42_need_mvs0(gdsc_mask)) {
			return true;
		}
		hw->ours_mvs0_core = true;
		if (voted == 0u) {
			hw->fail_reason = VAYU_VENUS_F42_ERR_VOTED_CLK;
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_MVS1_CORE:
		if (!vayu_venus_f42_need_mvs1(gdsc_mask)) {
			return true;
		}
		hw->mvs1_touched = true;
		hw->ours_mvs1_core = true;
		if (voted == 0u) {
			hw->fail_reason = VAYU_VENUS_F42_ERR_VOTED_CLK;
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_GDSC_MVSC:
		if (!vayu_venus_f42_sim_gdsc_up(hw, 0u, mode, gdsc_mask)) {
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_GDSC_MVS0:
		if (!vayu_venus_f42_sim_gdsc_up(hw, 1u, mode, gdsc_mask)) {
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_GDSC_MVS1:
		if (!vayu_venus_f42_sim_gdsc_up(hw, 2u, mode, gdsc_mask)) {
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_MMCC_HANDSHAKE:
		if (!vayu_venus_f42_sim_mmcc(hw, 1u, mode, gdsc_mask) ||
		    !vayu_venus_f42_sim_mmcc(hw, 2u, mode, gdsc_mask)) {
			hw->failed_step = step;
			return false;
		}
		return true;
	case VAYU_VENUS_F42_RESETS:
		hw->reset_axic_cnt++;
		hw->reset_mvsc_cnt++;
		if (vayu_venus_f42_need_mvs0(gdsc_mask)) {
			hw->reset_axi0_cnt++;
		}
		if (vayu_venus_f42_need_mvs1(gdsc_mask)) {
			hw->reset_axi1_cnt++;
			hw->axi1_touched = true;
		}
		hw->wrapper_intr_mask = 0u;
		hw->cpu_a2h_clr = 1u;
		hw->wrapper_intr_clr = VAYU_VENUS_INTR_ALL;
		return true;
	default:
		hw->fail_reason = VAYU_VENUS_F42_ERR_BAD_PLAN;
		hw->failed_step = step;
		return false;
	}
}

static inline bool
vayu_venus_f42_power_up(struct vayu_venus_f42_hw *hw, uint32_t mode,
    uint32_t gdsc_mask, uint32_t voted)
{
	uint8_t plan[VAYU_VENUS_F42_STEPS];
	unsigned n = vayu_venus_f42_power_plan(mode, plan, (unsigned)sizeof(plan));

	if (n == 0u) {
		hw->fail_reason = VAYU_VENUS_F42_ERR_BAD_PLAN;
		return false;
	}
	for (unsigned i = 0u; i < n; i++) {
		if (!vayu_venus_f42_exec_step(hw, plan[i], mode, gdsc_mask, voted)) {
			return false;
		}
	}
	return true;
}

static inline void
vayu_venus_f42_sim_mmcc_down(struct vayu_venus_f42_hw *hw, unsigned idx)
{
	if (!hw->ours_wrapper[idx]) {
		return;
	}
	/* Wrapper access requires iris_ahb + gcc_ahb + GDSC_MVSC still alive */
	if (!hw->ours_gcc_ahb || !hw->ours_iris_ahb || (hw->gdscr_mvsc & VAYU_VENUS_GDSCR_PWR_ON) == 0u) {
		hw->teardown_order_violation = true;
	}
	if (idx == 1u) {
		hw->mmcc0_ctrl = hw->wrapper_old[idx];
		hw->mmcc0_status = 0u;
	} else {
		hw->mmcc1_ctrl = hw->wrapper_old[idx];
		hw->mmcc1_status = 0u;
	}
	hw->ours_wrapper[idx] = false;
}

static inline void
vayu_venus_f42_sim_gdsc_down(struct vayu_venus_f42_hw *hw, unsigned idx)
{
	uint32_t *gdscr = (idx == 0u) ? &hw->gdscr_mvsc : ((idx == 1u) ? &hw->gdscr_mvs0 : &hw->gdscr_mvs1);

	if (idx != 0u) {
		vayu_venus_f42_sim_mmcc_down(hw, idx);
	}
	if (!hw->ours_gdsc[idx]) {
		return;
	}
	/* Ensure corresponding AXI & core clocks were already disabled before collapsing GDSC */
	if (idx == 2u && (hw->ours_gcc_axi1 || hw->ours_mvs1_core)) {
		hw->teardown_order_violation = true;
	}
	if (idx == 1u && (hw->ours_gcc_axi0 || hw->ours_mvs0_core)) {
		hw->teardown_order_violation = true;
	}
	if (idx == 0u && (hw->ours_gcc_axic || hw->ours_mvsc_core)) {
		hw->teardown_order_violation = true;
	}
	if (idx != 0u) {
		*gdscr &= ~VAYU_VENUS_GDSCR_HW_CONTROL;
	}
	*gdscr |= VAYU_VENUS_GDSCR_SW_COLLAPSE;
	*gdscr &= ~VAYU_VENUS_GDSCR_PWR_ON;
	if (idx != 0u && hw->gdsc_hw_old[idx]) {
		*gdscr |= VAYU_VENUS_GDSCR_HW_CONTROL;
	}
	hw->ours_gdsc[idx] = false;
}

static inline void
vayu_venus_f42_power_down(struct vayu_venus_f42_hw *hw, uint32_t mode)
{
	uint8_t plan[VAYU_VENUS_F42_STEPS];
	unsigned n = vayu_venus_f42_teardown_plan(mode, plan, (unsigned)sizeof(plan));

	for (unsigned i = 0u; i < n; i++) {
		uint8_t step = plan[i];

		vayu_venus_f42_trace_down(hw, step);
		switch (step) {
		case VAYU_VENUS_F42_MMCC_HANDSHAKE:
			vayu_venus_f42_sim_mmcc_down(hw, 2u);
			vayu_venus_f42_sim_mmcc_down(hw, 1u);
			break;
		case VAYU_VENUS_F42_GCC_AXI1:
			if (hw->ours_gcc_axi1) {
				hw->cbcr_gcc_axi1 = (hw->cbcr_gcc_axi1 & ~VAYU_VENUS_CBCR_ENABLE) | VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_axi1 = false;
			}
			break;
		case VAYU_VENUS_F42_MVS1_CORE:
			hw->ours_mvs1_core = false;
			break;
		case VAYU_VENUS_F42_GDSC_MVS1:
			vayu_venus_f42_sim_gdsc_down(hw, 2u);
			break;
		case VAYU_VENUS_F42_GCC_AXI0:
			if (hw->ours_gcc_axi0) {
				hw->cbcr_gcc_axi0 = (hw->cbcr_gcc_axi0 & ~VAYU_VENUS_CBCR_ENABLE) | VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_axi0 = false;
			}
			break;
		case VAYU_VENUS_F42_MVS0_CORE:
			hw->ours_mvs0_core = false;
			break;
		case VAYU_VENUS_F42_GDSC_MVS0:
			vayu_venus_f42_sim_gdsc_down(hw, 1u);
			break;
		case VAYU_VENUS_F42_GCC_AXIC:
			if (hw->ours_gcc_axic) {
				hw->cbcr_gcc_axic = (hw->cbcr_gcc_axic & ~VAYU_VENUS_CBCR_ENABLE) | VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_axic = false;
			}
			break;
		case VAYU_VENUS_F42_MVSC_CORE:
			if (hw->ours_mvsc_core) {
				hw->cbcr_mvsc_core = VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_mvsc_core = false;
			}
			break;
		case VAYU_VENUS_F42_GDSC_MVSC:
			vayu_venus_f42_sim_gdsc_down(hw, 0u);
			break;
		case VAYU_VENUS_F42_IRIS_AHB:
			hw->ours_iris_ahb = false;
			break;
		case VAYU_VENUS_F42_IRIS_RCG:
			if (hw->ours_rcg) {
				hw->iris_rcg_set = false;
				hw->ours_rcg = false;
			}
			break;
		case VAYU_VENUS_F42_PLL0:
			if (hw->ours_pll0) {
				hw->pll0_on = false;
				hw->ours_pll0 = false;
			}
			break;
		case VAYU_VENUS_F42_GCC_XO:
			if (hw->ours_gcc_xo) {
				hw->cbcr_gcc_xo = VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_xo = false;
			}
			break;
		case VAYU_VENUS_F42_CC_XO:
			if (hw->ours_cc_xo) {
				hw->cbcr_cc_xo = VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_cc_xo = false;
			}
			break;
		case VAYU_VENUS_F42_GCC_REST:
			if (hw->ours_gcc_axi1) {
				hw->cbcr_gcc_axi1 = (hw->cbcr_gcc_axi1 & ~VAYU_VENUS_CBCR_ENABLE) | VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_axi1 = false;
			}
			if (hw->ours_gcc_axi0) {
				hw->cbcr_gcc_axi0 = (hw->cbcr_gcc_axi0 & ~VAYU_VENUS_CBCR_ENABLE) | VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_axi0 = false;
			}
			if (hw->ours_gcc_axic) {
				hw->cbcr_gcc_axic = (hw->cbcr_gcc_axic & ~VAYU_VENUS_CBCR_ENABLE) | VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_axic = false;
			}
			if (hw->ours_gcc_xo) {
				hw->cbcr_gcc_xo = VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_xo = false;
			}
			break;
		case VAYU_VENUS_F42_GCC_AHB:
			if (hw->ours_gcc_ahb) {
				hw->cbcr_gcc_ahb = VAYU_VENUS_CBCR_CLK_OFF;
				hw->ours_gcc_ahb = false;
			}
			break;
		case VAYU_VENUS_F42_BCM:
			hw->bcm_mm3_on = false;
			/* SH0/MC0/ACV stay voted */
			break;
		default:
			break;
		}
	}
	if (hw->teardown_order_violation && hw->fail_reason == VAYU_VENUS_F42_OK) {
		hw->fail_reason = VAYU_VENUS_F42_ERR_TEARDOWN_ORDER;
	}
}

/* ---- Firmware lookup & PIL region invariant check ----------------------------------------------- */

static inline bool
vayu_venus_f42_pil_region_valid(uint32_t pas_id, uint32_t phys, uint32_t size)
{
	return pas_id == VAYU_VENUS_PAS_ID &&
	       phys == VAYU_VENUS_PIL_PHYS &&
	       phys != VAYU_VENUS_PIL_FORBIDDEN_PHYS &&
	       size == VAYU_VENUS_PIL_SIZE;
}

static inline unsigned
vayu_venus_f42_fw_search_dirs(const char **out, unsigned cap)
{
	static const char *const dirs[3] = {
		"/fw",
		"/private/bootstrap/fw",
		"/redwood/fw",
	};
	if (out == NULL || cap < 3u) {
		return 0u;
	}
	for (unsigned i = 0u; i < 3u; i++) {
		out[i] = dirs[i];
	}
	return 3u;
}

#endif /* _VAYU_VENUS_F42_LOGIC_H_ */
