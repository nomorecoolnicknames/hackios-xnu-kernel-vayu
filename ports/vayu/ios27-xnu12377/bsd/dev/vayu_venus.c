/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * PORT NOTE (xnu-12377, i27-20): from rb-k33/wt/daily5-tree bsd/dev/vayu_venus.c (the 8796 line; everything below --
 * the register maps, the power plan, the SMMU context, the HFI wire format's use, the M2 session -- is that file's).
 * What the port changed, and nothing else:
 *
 *  - started by a VAYU_HOOK after /dev is up (bsd/sys/vayu_12377_abi.h), only with vayu27=1 vayu_venus27=N: the 8796
 *    line's vayu_venus= is vayu_venus27= here (every other argument keeps its name), and it was called from
 *    bsd/dev/hakios.input.c there;
 *  - the way back to the loader is a registration (loader_quiesce_register(), bsd/sys/vayu_loader.h) instead of a
 *    call by name from osfmk/arm64/loader_return.c; no free slot, no driver, and nothing is powered then;
 *  - the apps SMMU's lock has one owner on this base and is taken through its calls (sys/vayu_locks.h:
 *    hakios_smmu_lock()/hakios_smmu_unlock()), not as a global object; the match registers, the context, the page
 *    tables and every read-back are the 8796 file's;
 *  - the two blocks of shared memory (the 38 MB HFI block and M2's pool) are A-K3's write-back DMA memory
 *    (vayu_dma_alloc()/vayu_dma_free(), sys/vayu_dma_compat.h) instead of kmem_alloc_contig() plus a
 *    VM_WIMG_WCOMB alias, which this base forbids (its rule 2: the alias changes other mappings but not the
 *    write-back one in the physical aperture). This side keeps them coherent by hand, whole 64-byte lines: the
 *    CPU's bytes are cleaned before the firmware may read them (shared_for_device()) and the firmware's bytes are
 *    invalidated before this side reads them (shared_for_cpu()). The SMMU's page tables are built from the blocks'
 *    physical addresses as vayu_dma_alloc() returned them, not from kvtophys() of a 4K grid inside a 16K page;
 *  - the HFI handshake -- SYS_INIT, the version string, the ping, and M2's session -- needs vayu_venus_hfi=1.
 *    Reason: the queue table's indices share a cache line between the two sides (read_idx next to write_idx in one
 *    queue header, queue headers next to each other in a 0xc0-byte table), and sys/vayu_dma_compat.h's rule 3 calls
 *    that a CLOSED BLOCKER on this base -- a clean can put this side's stale index over the firmware's fresh one.
 *    Up to VIDC_CTRL_INIT nothing of that matters, so that is what vayu_venus27=1 does; the handshake is one more
 *    argument, one variable per run, and it stays off by default;
 *  - the firmware image itself is loaded by vayu_pas.c and sys/vayu_pas.h (the modem/ADSP base, i27-18): PAS,
 *    RPMh, GLINK, QRTR and vayu_soc_check()/vayu_rpmh_vote()/vayu_rpmh_send() are named here, not copied. Without
 *    that port this file does not link;
 *  - a thread that returns ends (no thread_terminate()); loader_log_putc()/loader_log_line() come from
 *    sys/vayu_loader.h.
 *
 * The safety rules of the 8796 file are unchanged: every write that matters is read back, every poll is bounded, a
 * GDSC, branch, PLL or match register that somebody else has is left alone, a shared rail or a whole-system BCM is
 * never voted down, on any failure the teardown runs in reverse, and the firmware is stopped before its memory,
 * its SMMU context or its clocks are touched.
 */
/*
 * The hardware video encoder of the POCO X3 Pro (vayu, SM8150-AC): Venus / IRIS1.
 * bsd/sys/vayu_venus.h is the interface and the boot-args.  Nothing here is touched unless
 * boot-arg vayu_venus asks for it.  Level 1 does M1 only: power, firmware through PAS, the
 * HFI queues behind our own apps-SMMU context, SYS_INIT and the version string, then
 * everything down again; it opens no session and moves no frame.  Level 2 adds one encode
 * session and one generated NV12 frame (M2/M3): SESSION_INIT, the encoder's properties, the
 * firmware's BUFFER_REQUIREMENTS, SET_BUFFERS, LOAD_RESOURCES, START, EMPTY_BUFFER and
 * FILL_BUFFER, and logs the bitstream's NAL units, its first 64 bytes and, if it can, writes
 * it to /private/var/tmp/venus_out.h265.
 *
 * The hardware, with its sources (FACT unless marked HYPOTHESIS):
 *
 *   block       0x0aa00000, 0x200000 bytes (vendor sm8150-vidc.dtsi:18-21, reg and
 *               interrupts = GIC_SPI 174 level-high).  The wrapper is at +0xe0000
 *               (mainline hfi_venus_io.h:77-78), the CPU's control/status page at
 *               +0xc0000+0x12000 and its interrupt controller at +0xc0000+0x1f000
 *               (hfi_venus_io.h:18-21).  HFI 4xx, not 6xx: the vendor block is the v4
 *               register map (wrapper 0xe0000, CPU 0xc0000), the vendor driver is HFI 4xx,
 *               and the mvs0/mvs1/mvsc GDSCs are the v4 split (sm8150-vidc.dtsi:29-31).
 *               Mainline has no sm8150 resource entry; its HFI 4XX entries are sdm845-v2
 *               and sc7180 (core.c:696-765), while sm8250 is HFI 6XX (core.c:799-824) --
 *               the "sm8250" of the task is a 6xx/IRIS2 part, not this one.  That SM8150
 *               is IRIS1 is a HYPOTHESIS; the v4 programming used here does not depend on
 *               the name, only on the non-V6 offsets.
 *
 *   clocks      GCC video AHB CBCR 0xb004 bit 0, critical (gcc-sm8150.c:3841-3855); GCC
 *               video XO 0xb040 (gcc-sm8150.c:3896-3906); GCC video axic/axi0/axi1
 *               0xb02c/0xb024/0xb028 (gcc-sm8150.c:3857-3894).  video_cc's iris RCG at
 *               0x7f0 (videocc-sm8150.c:174-197), its AHB branch 0x8f4, mvsc core 0x850,
 *               mvs0 core 0x890, mvs1 core 0x8d0 and XO 0x984 (videocc-sm8150.c:199-283).
 *               CBCR bit 0 enable, bit 31 clock-off (clk-branch.c:55, :60-77).  PLL0 is a
 *               Trion PLL at 0x42c, L 0x14 / alpha 0xD555 for 400 MHz (2 x the 200 MHz iris
 *               rate), the DT's lowest rate (videocc-sm8150.c:106-118, :131-152, :154-161).
 *
 *   GDSCs       mvsc 0xab00814, mvs0 0xab00874, mvs1 0xab008b4 (sm8150-gdsc.dtsi:239-259,
 *               live.dts:726-775), all parent-supply VDD_MMCX_LEVEL (sm8150.dtsi:4116-4156).
 *               GDSCR bit 31 PWR_ON, bit 1 HW_CONTROL (the hardware trigger), bit 2
 *               SW_OVERRIDE, bit 0 SW_COLLAPSE (gdsc.c:26-32).  mvs0 and mvs1 carry
 *               "qcom,support-hw-trigger" on this phone (live.dts:742-775), so the vendor
 *               driver clears HW_CONTROL before touching SW_COLLAPSE and sets it again after
 *               the domain is up (gdsc.c:59-64, :197-210, :222-241) -- the firmware then
 *               collapses the core itself.  mvs0/mvs1 also need the wrapper's MMCC
 *               handshake: write 0 to control and poll status bit 1 (hfi_venus_io.h:139-144,
 *               pm_helpers.c:409-440).
 *
 *   rails       mmcx.lvl is PM8150L S5, "the VDD_MM_CX supply" (sm8150-regulator.dtsi:578-
 *               601, live.dts:18385-18399), parent mx.lvl (PM8150L S4, :526-567,
 *               live.dts:18340-18353); both are shared and are never voted down from here.
 *
 *   buses       the video path crosses four RPMh BCMs, and no clock in this file makes it
 *               usable: VIDEO_P0/VIDEO_PROC are on MM3 (sm8150-bus.dtsi:1199-1242), the LLCC
 *               slave on SH0 (:1977-1985), DDR (slv-ebi) on MC0 and ACV (:2004-2012).  The
 *               vendor resolves those names in the RPMh command DB (msm_bus_fabric_rpmh.c:
 *               1195-1205); the command is commit/valid plus two 14-bit votes, and this
 *               port's hakios.cpufreq.c already uses those four resources on this phone
 *               with the values copied here (its :433-437, :515-521).  MM3 is raised and
 *               given back; SH0/MC0/ACV are the whole system's memory path and are only
 *               ever raised here, like the rails.  (HYPOTHESIS: the bootloader does not
 *               leave the video NoC voted for a kernel that boots from UEFI, and without it
 *               the ARM9 cannot fetch its image.)
 *
 *   SMMU        the apps SMMU at 0x15000000 (vayu_camera.c's smmu_find()/smmu_up(), the same
 *               block and the same IDR0/IDR1-driven layout this file reuses).  The non-secure
 *               Venus context is **stream 0x2300, mask 0x60** on this phone: the live device
 *               tree says iommus = <&apps_smmu 0x2300 0x60> (live.dts:25266-25271), while
 *               the vendor sm8150-vidc.dtsi:95-101 still prints 0x1300 -- the DT that UEFI
 *               hands the kernel is the 0x2300 one and is what the firmware's SID decodes to.
 *               Virtual-addr-pool 0x25800000 + 0xba800000 (both).  The queue table and the
 *               three queues are one 38 MB contiguous block behind IOVA 0x25800000, normal
 *               non-cacheable, outer shareable, exactly the camera step-3 PTE
 *               (vayu_camera.c's CAM_PTE).  On our side that memory is write-back DMA RAM on this
 *               base (vayu_dma_alloc(), sys/vayu_dma_compat.h), synced by hand around every
 *               hand-off; the 8796 line mapped it VM_WIMG_WCOMB instead.
 *
 *   firmware    venus.mdt + venus.b00-b04, ELF32 ARM, entry 0xf500000; the loadable
 *               segments are paddr 0xf500000 (0x103118), 0xf604000 (file 0x9e44, mem
 *               0x3f4000) and 0xf9ff000 (0x20), the hash segment at 0xfa00000 (0x1a98,
 *               mem 0x2000); all loadable segments carry BIT(27) (QCOM_MDT_RELOCATABLE), so
 *               the image is placed at the start of its memory and its extent is exactly
 *               0x500000, the size of pil_video_region@97600000 (sm8150.dtsi:639-643).
 *               The image is split (the .mdt is 7020 bytes; b02/b03/b04 are the three
 *               loadable files); venus.b00 (0xd4) is the header's first phdr and venus.b01
 *               (0x1a98) the hash segment -- vayu_pas.c does not load either separately.
 *               SHA-256 and the exact paths are in notes/VENUS_DESIGN.md section 2.
 *
 *   PAS         venus@aae0000 is qcom,pil-tz-generic, pas-id 9, firmware-name "venus",
 *               memory-region pil_video_mem, clocks xo/core/ahb at 200 MHz
 *               (sm8150.dtsi:1911-1938); mainline VENUS_PAS_ID is 9 (firmware.c:24).  Its
 *               image is loaded by vayu_pas_load() (INIT_IMAGE, MEM_SETUP, write+readback);
 *               AUTH_AND_RESET is the one step vayu_pas.c does not export for a processor
 *               without an SMP2P item, so it is done here with the same SMC encoding
 *               (vayu_pas.c:1127-1139).  After it, mainline's venus_boot() calls
 *               qcom_scm_set_remote_state(1, 0) (firmware.c:210-264, qcom_scm.c:394-411);
 *               that call is made here too and ignored if TrustZone refuses it (HYPOTHESIS
 *               that it is optional for Venus; mainline ignores -EINVAL).
 *
 *   HFI         three queues (cmd 0, msg 1, dbg 2), 1024-byte packets, 50 buffers, 16
 *               clients: a 24-byte table header, three 56-byte queue headers, then three
 *               0xc8000-byte rings; table header {version 0, size 0xc0, qhdr0 0x18,
 *               qhdr_size 0x38, num_q 3, num_active_q 3}, each queue header {status 1,
 *               start_addr, type 0x01010000|i, q_size 0x32000 dwords, pkt_size 0, ...,
 *               rx_req 1, read/write 0} (mainline hfi_venus.c:32-94, :747-783, :817-821).
 *               UC_REGION_ADDR 0x64 = table IOVA, UC_REGION_SIZE 0x68 = 0x2600000,
 *               CPU_CS_SCIACMDARG2 0x54 = table IOVA, ARG1 0x50 = 1, SFR_ADDR 0x5c = SFR
 *               IOVA, VIDC_CTRL_INIT 0x48 = 1, poll CPU_CS_SCIACMDARG0 0x4c
 *               (hfi_venus_io.h:28-57, hfi_venus.c:521-556).  The host-to-firmware
 *               doorbell is CPU_IC_SOFTINT 0x18 bit 15 (hfi_venus_io.h:69-73,
 *               hfi_venus.c:368-378).
 *
 *   packets     SYS_INIT {12, 0x10001, HFI_VIDEO_ARCH_OX = 1}; SYS_INIT done
 *               {size, 0x20001, error_type, num_properties, data...}; SYS_SET_PROPERTY
 *               debug {24, 0x10005, 1, HFI_PROPERTY_SYS_DEBUG_CONFIG = 1, config, mode}
 *               and codec power plane {20, 0x10005, 1, 5, enable}; SYS_GET_PROPERTY
 *               {16, 0x10006, 1, HFI_PROPERTY_SYS_IMAGE_VERSION = 6}; its answer is
 *               {size, 0x2000a, num_properties, 6, data...} (hfi_cmds.c:14-19, :38-50,
 *               :125-134, :154-160; hfi_cmds.h:46-79; hfi_msgs.h:10-18, :62-67, :113-118;
 *               hfi_helper.h:15, :423-428, :624-629).  SYS_PING {12, 0x210002, 0xbeef}
 *               and its ack {12, 0x220002, 0xbeef} (hfi_cmds.c:145-152, hfi_msgs.c:330-350)
 *               are a liveness check.
 *
 * The firmware-to-host line is left MASKED in the wrapper (WRAPPER_INTR_MASK 0x10 = 0)
 * and the message queue is polled: there is no GIC handler for SPI 174 yet, and a level
 * line left asserted on an unhandled SPI is a boot hazard.  M2 installs the handler and
 * unmasks A2HVCODEC (0x8) (hfi_venus.c:456-500).
 *
 * The power-up order is a plan the host test checks: sys/vayu_venus_pwr.h lists the steps and
 * vayu_venus_power_plan() orders them.  vayu_venus_pwr=0 is the order above (k25); the phone
 * stopped in it at the mvs0 MMCC handshake, so 1..3 move the video_cc core and the GCC AXI
 * clocks before the GDSCs and/or turn the handshake's request from 0 to 1 -- one variable per
 * run, and the k25 path stays byte-for-byte what it was.
 *
 * vayu_venus27_voted=1 (default 0: the check of a BRANCH_HALT_VOTED branch is what it was) takes
 * a voted branch's halt status as its answer: the enable bit of such a branch may refuse the
 * write (a hardware-gated branch leaves it 0, and so does one whose enable is a vote register of
 * the block), while CLK_OFF clear is the branch saying it is not halted.  i27-f12-perf-gl-1
 * stopped at video_cc_iris_ahb with cbcr 0x8f4 = 0 for exactly that reason; the steps after it
 * are what then says whether the clock is really running.  Nothing is written differently either
 * way.
 *
 * The packets and the queue table are built and parsed by sys/vayu_venus_hfi.h, which
 * tools/venus-hfi compiles and checks word for word on the build machine: the bytes here
 * are the bytes tested there.
 *
 * The safety rules: every write that matters is read back; every poll is bounded; a GDSC,
 * branch, PLL or match register that somebody else has is left alone; a shared rail is
 * never voted down; on any failure the teardown runs in reverse and logs the step; the
 * firmware is stopped before its memory, SMMU or clocks are touched.
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_dma_compat.h>        /* vayu_dma_alloc(), vayu_dma_sync_*(), ml_io_map(), kmem_alloc() */
#include <sys/vayu_locks.h>             /* hakios_smmu_lock()/unlock(), one owner on this base */
#include <sys/vayu_loader.h>            /* loader_log_putc(), loader_log_line(), loader_quiesce_register() */
#include <sys/vayu_i27_f46_13_logic.h>  /* F46_13_VENUS_SAY_INC */
#include <sys/vayu_pas.h>               /* the PAS/RPMh base: struct vayu_rproc, vayu_pas_load(), vayu_rpmh_*() */
#include <sys/vayu_scm.h>
/* N03_VENUS_VT_BEGIN */
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/vayu_venus.h>
#include <sys/vayu_venus_hfi.h>
#include <sys/vayu_venus_hfi_ext.h>
/* F46_08_VENUS_M2_INCLUDE */
#include <sys/vayu_venus_m2_f46_logic.h>
static uint32_t g_vpu5_m2;
/* F47_01_VENUS_RECON_INCLUDE */
#include <sys/vayu_venus_f47_recon_logic.h>
static struct vayu_venus_f47_cfg g_f47_cfg;
#include <sys/vayu_venus_ioctl.h>
#include <sys/vayu_venus_pwr.h>

extern void IOSleep(unsigned int ms);
extern void delay(int us);

/* Every line also goes into the loader's log (as vayu_slpi.c's say() does). */
static bool g_leaving;                  /* on the loader-return path: the loader's log only, no printf */
static int say(const char *format, ...) __printflike(1, 2);

/* F46_13_VENUS_SAY_DEDUP: opt-in vayu_venus_log_dedup=1 avoids doubling every line in loader_log via printf->sweet_log_append */
static int g_venus_log_dedup = -1;

static bool
vayu_venus_log_dedup_on(void)
{
	if (g_venus_log_dedup < 0) {
		uint32_t v = 0;
		g_venus_log_dedup = (PE_parse_boot_argn("vayu_venus_log_dedup", &v, sizeof(v)) && v != 0) ? 1 : 0;
	}
	return g_venus_log_dedup != 0;
}

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;
	enum vayu_f46_13_venus_log_sink sink;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	sink = vayu_f46_13_venus_log_sink_pick(g_leaving, vayu_venus_log_dedup_on());
	if (sink == VAYU_VENUS_LOG_LOADER_ONLY) {
		loader_log_line(line);
	} else if (sink == VAYU_VENUS_LOG_PRINTF_ONLY) {
		printf("%s", line);
	} else {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		printf("%s", line);
	}
	return length;
}

/* ---- the blocks --------------------------------------------------------------------------------- */

#define VENUS_PHYS              0x0aa00000UL    /* dt: qcom,vidc@aa00000 (sm8150-vidc.dtsi:18-21) */
#define VENUS_SIZE              0x100000UL      /* the DT says 0x200000, which would overlap video_cc at
                                                 * 0xab00000 (sm8150.dtsi:1436); the last register used
                                                 * is 0xdf01c, so 1 MB is the whole block we touch */
#define GCC_PHYS                0x00100000UL    /* vayu_camera.c:368, vayu_bt.c:66 */
#define GCC_SIZE                0x80000UL
#define VIDEOC_PHYS             0x0ab00000UL    /* sm8150.dtsi:1434-1436 */
#define VIDEOC_SIZE             0x10000UL
#define APPS_SMMU_PHYS          0x15000000UL    /* vayu_camera.c:2317 */
#define APPS_SMMU_SIZE          0x2000UL

#define WRAPPER_BASE            0x000e0000      /* hfi_venus_io.h:77-78, the v4 layout */
#define WRAPPER_HW_VERSION      0x00
#define WRAPPER_INTR_STATUS     0x0c
#define WRAPPER_INTR_MASK       0x10
/* F44_01_VENUS_WRAPPER_INTR_MASK */
#define WRAPPER_INTR_MASK_A2HVCODEC_MASK (1u << 3) /* 0x8: mask A2HVCODEC (Linux hfi_venus.c) */
#define WRAPPER_INTR_CLEAR      0x14
#define WRAPPER_POWER_STATUS    0x44            /* hfi_venus_io.h:116 */
#define WRAPPER_CPU_CGC_DIS     0x2010          /* hfi_venus_io.h:129 */
#define WRAPPER_CPU_STATUS      0x2014          /* hfi_venus_io.h:130; bit 0 WFI */
#define WRAPPER_CPU_STATUS_WFI  (1u << 0)
#define WRAPPER_VCODEC0_STATUS  0x90            /* hfi_venus_io.h:139-144 */
#define WRAPPER_VCODEC0_CTRL    0x94
#define WRAPPER_VCODEC1_STATUS  0x110
#define WRAPPER_VCODEC1_CTRL    0x114

#define CPU_BASE                0x000c0000      /* hfi_venus_io.h:18-21 */
#define CPU_CS_BASE             (CPU_BASE + 0x12000)
#define CPU_IC_BASE             (CPU_BASE + 0x1f000)
#define CPU_CS_A2HSOFTINTCLR    0x1c
#define CPU_IC_SOFTINT          0x18
#define CPU_IC_SOFTINT_H2A      (1u << 15)
#define VIDC_CTRL_INIT          0x48
#define CPU_CS_SCIACMDARG0      0x4c
#define CPU_CS_SCIACMDARG1      0x50
#define CPU_CS_SCIACMDARG2      0x54
#define SFR_ADDR                0x5c
#define UC_REGION_ADDR          0x64
#define UC_REGION_SIZE          0x68

#define VENUS_INTR_ALL          0x1c            /* A2HWD | A2HVCODEC | A2HCPU; mask all for M1 */

/* ---- small register helpers (as vayu_camera.c's) ------------------------------------------------- */

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
	__asm__ volatile ("dmb sy" : : : "memory");
}

/* Wait for (value & mask) == mask (set) or == 0 (!set); bounded at us microseconds. */
static bool
wait_bits(vm_offset_t base, uint32_t offset, uint32_t mask, bool set, unsigned us, uint32_t *last)
{
	for (unsigned i = 0; i < us / 10 + 1; i++) {
		uint32_t value = rd(base + offset);

		if (set ? (value & mask) == mask : (value & mask) == 0) {
			*last = value;
			return true;
		}
		delay(10);
	}
	*last = rd(base + offset);
	return false;
}

/* A register written, then read back under `check'; false and a line if it did not take. */
static bool
put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, uint32_t check)
{
	wr(base + offset, value);
	if ((rd(base + offset) & check) != (value & check)) {
		say("vayu-venus: %s %#x <- %#x, but it reads %#x\n", what, offset, value, rd(base + offset));
		return false;
	}
	return true;
}

/* ---- what the boot args asked for ----------------------------------------------------------------- */

static uint32_t g_level;                /* vayu_venus27: 0 off, 1 M1, 2 M1+M2+M3 (one frame) */
static uint32_t g_hfi;                  /* vayu_venus_hfi=1: the HFI handshake (see the port note) */
static uint32_t g_real;                 /* vayu_venus_real: 0 the compile-time stream, 1 its report, 2 the other family */
static uint32_t g_wait_ms = 3000;       /* vayu_venus_wait */
static uint32_t g_secs = 2;             /* vayu_venus_secs */
static uint32_t g_rails = 1;            /* vayu_venus_rails */
static uint32_t g_rail_level = 384;     /* vayu_venus_level: RPMH_REGULATOR_LEVEL_TURBO */
static uint32_t g_rate_mhz = 200;       /* vayu_venus_rate */
static uint32_t g_xo;                   /* vayu_venus_xo=1: no PLL0 */
static uint32_t g_gdsc_mask = 1;        /* vayu_venus_gdsc: bit 0 mvsc, 1 mvs0, 2 mvs1 */
static uint32_t g_debug = 0x18;         /* vayu_venus_debug: ERROR | FATAL */
static uint32_t g_bcm = 1;              /* vayu_venus_bcm=0: no video NoC/DDR BCM vote */
static uint32_t g_pwr = VAYU_VENUS_POWER_LEGACY;  /* vayu_venus_pwr: the power-up order and MMCC polarity */
static uint32_t g_memprot;              /* vayu_venus_memprot: 0 none, 1/2 the CP ranges of TrustZone */
static uint32_t g_regs;                 /* vayu_venus_regs=1: dump the power registers after a good power-up */
/* N03_VENUS_VT_STATE */
static uint32_t g_vt_mode;              /* vayu_venus_vt=1: opt-in /dev/vayu-venus service mode (default 0) */
static volatile uint32_t g_vt_state = VAYU_VENUS_STATE_OFF;
static uint32_t g_vt_hw_version;
static uint32_t g_vt_smmu_fault_cnt;
static char g_vt_fw_version[64];
static lck_grp_t *g_vt_lock_grp;
static lck_mtx_t *g_vt_lock;
static bool g_vt_node_made;
static bool g_vt_session_active;
static struct proc *g_vt_owner_proc;
static uint32_t g_vt_next_sid = 0x5e551001u;
static struct vayu_venus_session_cfg g_vt_cfg;
static struct vayu_venus_pool g_vt_pool;
static bool g_vt_port_recfg;
static uint32_t g_vt_recfg_w, g_vt_recfg_h;
/* F45_07_VENUS_C_FTB_AND_PORTRAIT */
static bool g_vt_out_primed;
static uint32_t g_vt_requeue_idx;
static bool g_vt_need_requeue;
static uint32_t g_voted;                /* vayu_venus27_voted=1: a voted branch is on when CLK_OFF is clear */

/* The one frame of M3: 1080p30 NV12 to HEVC unless the boot args say otherwise. */
static uint32_t g_codec = VAYU_HFI_CODEC_HEVC;  /* vayu_venus_codec: 0 H.264, 1 HEVC */
static uint32_t g_width = 1920;         /* vayu_venus_width */
static uint32_t g_height = 1080;        /* vayu_venus_height */
static uint32_t g_fps = 30;             /* vayu_venus_fps */
static uint32_t g_bitrate = 8000000;    /* vayu_venus_bitrate, bits per second */
static uint32_t g_frame_ms = 3000;      /* vayu_venus_frame_ms: the wait for FILL_BUFFER done */
static uint32_t g_dump = 1;             /* vayu_venus_dump=0: do not write /private/var/tmp/venus_out.h265 */

/* ---- state, so the teardown knows exactly what to put back ---------------------------------------- */

static vm_offset_t gcc_va, videoc_va, venus_va;

static const char *const g_rails_names[2] = { "mmcx.lvl", "mx.lvl" };
static bool g_rails_voted;

static bool g_gcc_ahb, g_gcc_xo, g_gcc_axic, g_gcc_axi0, g_gcc_axi1;
static bool g_gdsc_ours[3], g_wrapper_ours[3];
static bool g_gdsc_hw_old[3];           /* HW_CONTROL (bit 1) as it was found */
static uint32_t g_wrapper_old[3];
static bool g_pll0_ours, g_rcg_set;
static uint32_t g_rcg_old;
static bool g_br_iris_ahb, g_br_mvsc_core, g_br_mvs0_core, g_br_mvs1_core;
static bool g_br_video_cc_xo;

/* The BCMs voted (their cmd-db addresses, 0: the name is not in the database). */
static uint32_t g_bcm_address[4];
static bool g_bcm_voted;

static bool g_power_started, g_power_up;
static bool g_smmu_on;
static uint32_t g_smmu_match = ~0u, g_smmu_context_n, g_smmu_old_smr, g_smmu_old_s2cr, g_smmu_old_sctlr;
static uint32_t g_smmu_sid, g_smmu_sid_mask;    /* the stream family, VENUS_SID/VENUS_SID_MASK at :1256 unless vayu_venus_real=2 */
static vm_offset_t g_smmu_va, g_smmu_second, g_smmu_context, g_smmu_tables;
static uint64_t g_smmu_tables_bytes;

/* F44_01_VENUS_NC_STATE */
extern bool vayu_venus_nc_handoff_get(uint64_t *pa, uint64_t *size);

static vm_offset_t g_shared_kva;        /* HFI block VA: Normal-NC handoff (vayu_venus_nc=1) or WB vayu_dma_alloc() */
static vm_offset_t g_shared_nc_kva;     /* cached permanent ml_io_map_wcomb() VA for vayu_venus_nc=1 */
static bool g_shared_is_nc;             /* true: alias-free Normal-NC handoff (pure dsb sy, zero dc civac) */
static uint32_t g_nc_req;               /* vayu_venus_nc=1 boot-arg mirror for startup log */
static uint64_t g_shared_pa, g_shared_bytes;
static uint32_t g_table_iova, g_sfr_iova;

/*
 * M2/M3's buffers: one contiguous block of ours, right after the 3 MB HFI block in the same
 * venus_ns IOVA pool (0x25b00000 = 0x25800000 + 0x300000), mapped by the same SMMU context.
 * The CPU alias is cached WB RAM: every hand-off does its own cache maintenance (clean before the
 * firmware reads, invalidate before we read what it wrote).
 */
static vm_offset_t g_pool_kva;
static uint64_t g_pool_pa, g_pool_bytes, g_pool_used;
static uint32_t g_pool_iova;

static bool g_queues_ready, g_firmware_up, g_inited;

/* The PAS description is filled in below; the firmware path needs it before that. */
static struct vayu_rproc venus;

/* ---- RPMh: mmcx.lvl and mx.lvl, shared, never given back ----------------------------------------- */

static bool
rails_up(void)
{
	if (g_rails == 0) {
		say("vayu-venus: 1: RPMh: not voted (vayu_venus_rails=0); the island's rails are taken as found\n");
		return true;
	}
	if (!vayu_rpmh_vote(g_rails_names, 2, g_rail_level)) {
		say("vayu-venus: 1: FAILED: RPMh did not take mmcx.lvl/mx.lvl at level %u\n", g_rail_level);
		return false;
	}
	g_rails_voted = true;
	say("vayu-venus: 1: RPMh: mmcx.lvl and mx.lvl at level %u; shared, never voted down from here\n", g_rail_level);
	return true;
}

/* ---- RPMh: the video NoC and DDR BCMs ------------------------------------------------------------ */

/*
 * The BCM command is "commit, valid, average and peak, 14 bits each" (Linux icc-bcm-voter,
 * quoted in this port's hakios.cpufreq.c:420-424): commit is bit 30, valid bit 29, the two
 * votes bits 27:14 and 13:0.  The values below are the ones that file already puts on this
 * phone's MC0/SH0/ACV on real hardware (hakios.cpufreq.c:433-437, :515-521), and its measured
 * effect is recorded there (12.4 -> 15.4 GB/s writing with the maximum).  "No request" is
 * commit with valid clear (:558).
 */
#define VENUS_BCM_VOTE(x, y)    (0x40000000u | 0x20000000u | \
	                        ((uint32_t)(x) & 0x3fffu) << 14 | ((uint32_t)(y) & 0x3fffu))
#define VENUS_BCM_OFF           0x40000000u

/*
 * The four bus clock managers the video path crosses (vendor sm8150-bus.dtsi):
 *   MM3  mas-qxm-venus0 and mas-qxm-venus-arm9, the two video masters on the MMSS NoC (:1199-1242);
 *   SH0  slv-qns-llcc, the LLCC slave every master with a cache slice goes through (:1977-1985);
 *   MC0  slv-ebi, the DDR controller (:2004-2012);
 *   ACV  the DDR voltage corner voted with MC0 (:2004-2012).
 * Their addresses are not in the DT: the vendor driver looks each name up in the RPMh command
 * database (msm_bus_fabric_rpmh.c:1205 cmd_db_get_addr()).  A name the database does not have is
 * logged and skipped, and M1 goes on: the bootloader may have left the path voted (HYPOTHESIS).
 *
 * MM3 is the video's own and is given back when M1 ends.  SH0/MC0/ACV are the whole system's
 * memory path (hakios.cpufreq.c votes them for the GPU and the cores, and the loader needs them):
 * M1 only ever raises them, exactly as it leaves mmcx.lvl alone, and never votes them down.
 */
static const char *const g_bcm_names[4] = { "MM3", "SH0", "MC0", "ACV" };
static const uint32_t g_bcm_values[4] = {
	VENUS_BCM_VOTE(0x3fff, 0x3fff),         /* MM3: the highest average and peak (msm_bus clamps both to 14 bits) */
	VENUS_BCM_VOTE(0x3fff, 0x3fff),         /* SH0: as hakios.cpufreq.c's ddr vote */
	VENUS_BCM_VOTE(0x3fff, 0x3fff),         /* MC0: the same */
	VENUS_BCM_VOTE(0, 8),                   /* ACV: the apps' corner bit only (BCM_ACV_APPS) */
};

static bool
bcm_up(void)
{
	uint32_t addresses[4], values[4];
	unsigned found = 0;

	if (g_bcm == 0) {
		say("vayu-venus: 1: BCM: not voted (vayu_venus_bcm=0); the video NoC/DDR path is taken as found\n");
		return true;
	}
	for (unsigned i = 0; i < 4; i++) {
		g_bcm_address[i] = vayu_rpmh_address(g_bcm_names[i]);
		if (g_bcm_address[i] != 0) {
			addresses[found] = g_bcm_address[i];
			values[found] = g_bcm_values[i];
			found++;
		} else {
			say("vayu-venus: 1: BCM %s is not in the command database: left as found\n", g_bcm_names[i]);
		}
	}
	if (found == 0) {
		say("vayu-venus: 1: BCM: none of MM3/SH0/MC0/ACV is known here; going on without a vote\n");
		return true;
	}
	if (!vayu_rpmh_send(addresses, values, found, "venus video NoC/DDR")) {
		say("vayu-venus: 1: FAILED: RPMh did not take the video NoC/DDR BCM votes (%u of 4 asked)\n", found);
		return false;
	}
	g_bcm_voted = true;
	say("vayu-venus: 1: BCM: %u of 4 voted (MM3 %#x, SH0/MC0 %#x, ACV %#x); SH0/MC0/ACV are shared and stay\n",
	    found, g_bcm_values[0], g_bcm_values[1], g_bcm_values[3]);
	return true;
}

static void
bcm_down(void)
{
	uint32_t value = VENUS_BCM_OFF;

	if (!g_bcm_voted) {
		return;
	}
	g_bcm_voted = false;
	if (g_bcm_address[0] == 0) {
		return;                         /* MM3 was not there: nothing of this file's to give back */
	}
	if (!vayu_rpmh_send(&g_bcm_address[0], &value, 1, "venus MM3 off")) {
		say("vayu-venus: 1: the video NoC's MM3 vote could not be given back\n");
	} else {
		say("vayu-venus: 1: BCM: MM3 given back; SH0/MC0/ACV left (the whole system's memory path)\n");
	}
}

/* ---- GCC video branches --------------------------------------------------------------------------- */

struct venus_gcc_branch {
	const char *name;
	uint32_t cbcr;
	bool *ours;
	bool delay;             /* BRANCH_HALT_DELAY (AHB, XO): no status poll on enable */
};

static struct venus_gcc_branch g_gcc[] = {
	{ "gcc video_ahb",  0xb004, &g_gcc_ahb,  true  },       /* gcc-sm8150.c:3841-3855 */
	{ "gcc video_xo",   0xb040, &g_gcc_xo,   true  },       /* gcc-sm8150.c:3896-3906 */
	{ "gcc video_axic", 0xb02c, &g_gcc_axic, false },       /* gcc-sm8150.c:3883-3894 */
	{ "gcc video_axi0", 0xb024, &g_gcc_axi0, false },       /* gcc-sm8150.c:3857-3868 */
	{ "gcc video_axi1", 0xb028, &g_gcc_axi1, false },       /* gcc-sm8150.c:3870-3881 */
};

static bool
gcc_branch_up(struct venus_gcc_branch *b)
{
	uint32_t value = rd(gcc_va + b->cbcr);

	if ((value & 1u) != 0) {
		say("vayu-venus: 1: %s: cbcr %#x = %#x (on already, left on)\n", b->name, b->cbcr, value);
		return true;
	}
	*b->ours = true;
	wr(gcc_va + b->cbcr, value | 1u);
	if (b->delay) {
		delay(10);
		value = rd(gcc_va + b->cbcr);
		/* A hardware-gated branch may leave the enable bit 0 while CLK_OFF is 0. */
		if ((value & 1u) == 0 && (value & (1u << 31)) != 0) {
			say("vayu-venus: 1: FAILED: %s does not take its enable (cbcr %#x = %#x)\n",
			    b->name, b->cbcr, value);
			return false;
		}
	} else if (!wait_bits(gcc_va, b->cbcr, 1u << 31, false, 500, &value)) {
		say("vayu-venus: 1: FAILED: %s does not come on (cbcr %#x = %#x)\n", b->name, b->cbcr, value);
		return false;
	}
	say("vayu-venus: 1: %s: cbcr %#x -> %#x (on)\n", b->name, b->cbcr, value);
	return true;
}

/* The AHB first (video_cc's registers sit behind it), then, after the GDSCs, the rest. */
static bool
gcc_video_ahb_up(void)
{
	return gcc_branch_up(&g_gcc[0]);
}

/* F42_06_VENUS_GCC_GATING */
static void
gcc_branch_down(struct venus_gcc_branch *b)
{
	uint32_t value;

	if (!*b->ours) {
		return;
	}
	value = rd(gcc_va + b->cbcr);
	wr(gcc_va + b->cbcr, value & ~1u);
	if (!b->delay) {
		(void)wait_bits(gcc_va, b->cbcr, 1u << 31, true, 500, &value);
	} else {
		delay(10);
		value = rd(gcc_va + b->cbcr);
	}
	say("vayu-venus: 1: %s off (cbcr %#x = %#x)\n", b->name, b->cbcr, value);
	*b->ours = false;
}

static bool
gcc_video_rest_up(void)
{
	for (unsigned i = 1; i < sizeof(g_gcc) / sizeof(g_gcc[0]); i++) {
		if (g_gcc[i].cbcr == 0xb024 && (g_gdsc_mask & 2u) == 0) {
			say("vayu-venus: 1: %s: not asked for (vayu_venus_gdsc %#x), left as found\n",
			    g_gcc[i].name, g_gdsc_mask);
			continue;
		}
		if (g_gcc[i].cbcr == 0xb028 && (g_gdsc_mask & 4u) == 0) {
			say("vayu-venus: 1: %s: not asked for (vayu_venus_gdsc %#x), left as found\n",
			    g_gcc[i].name, g_gdsc_mask);
			continue;
		}
		if (!gcc_branch_up(&g_gcc[i])) {
			return false;
		}
	}
	return true;
}

static void
gcc_video_down(void)
{
	for (int i = (int)(sizeof(g_gcc) / sizeof(g_gcc[0])) - 1; i >= 0; i--) {
		gcc_branch_down(&g_gcc[i]);
	}
}

/*
 * A block reset (BCR): reset.c's assert sets the bit, deassert clears it, and the vendor
 * reset map puts the video core's at video_cc 0x850 bit 2 and the three AXI bridges' at
 * GCC 0xb02c/0xb024/0xb028 bit 2 (videocc-sm8150.c:303-305, gcc-sm8150.c:4164-4166).
 * Pulse each one after the clocks are on and before the ARM9 is released.
 */
static void
venus_reset_pulse(vm_offset_t base, const char *name, uint32_t offset)
{
	uint32_t before = rd(base + offset), after;

	wr(base + offset, before | (1u << 2));
	delay(200);
	wr(base + offset, rd(base + offset) & ~(1u << 2));
	delay(200);
	after = rd(base + offset);
	say("vayu-venus: 1: reset %s (%#x): %#x -> %#x, bit 2 %s\n", name, offset, before, after,
	    (after & (1u << 2)) == 0 ? "released" : "STILL ASSERTED");
}

/* ---- video_cc's GDSCs ----------------------------------------------------------------------------- */

/*
 * GDSCR bits (gdsc.c:26-32): 31 PWR_ON, 2 SW_OVERRIDE, 1 HW_CONTROL, 0 SW_COLLAPSE.
 * mvs0 and mvs1 carry "qcom,support-hw-trigger" on vayu (live.dts:742-762), so while
 * HW_CONTROL is set SW_COLLAPSE is not the master: the vendor driver clears HW_CONTROL,
 * toggles the switch, polls PWR_ON and then sets HW_CONTROL again (gdsc.c:59-64,
 * :197-210, :222-241 -> gdsc-regulator.c:911-913).  The old code wrote SW_COLLAPSE with
 * bit 1 still set, which the hardware ignores: that is the first thing this port fixes.
 */
struct venus_gdsc {
	const char *name;
	uint32_t offset;        /* in video_cc */
	uint32_t mask;          /* the vayu_venus_gdsc bit that asks for it */
	uint32_t ctrl;          /* wrapper MMCC control, 0: none */
	uint32_t status;        /* wrapper MMCC status */
	bool hw_trigger;        /* dt: qcom,support-hw-trigger */
};

static struct venus_gdsc g_gdsc[] = {
	{ "mvsc (iris-ctl)", 0x814, 1u << 0, 0,          0,    false },  /* sm8150-gdsc.dtsi:239-245, live.dts:726-740 */
	{ "mvs0 (vcodec)",   0x874, 1u << 1, 0x94,       0x90, true  },  /* sm8150-gdsc.dtsi:246-252, live.dts:742-757 */
	{ "mvs1 (cvp)",      0x8b4, 1u << 2, 0x114,      0x110, true },  /* sm8150-gdsc.dtsi:253-259, live.dts:759-775 */
};

/* Record whether the hardware trigger was on, and take it off for SW_COLLAPSE to be obeyed. */
static void
gdsc_hw_record(struct venus_gdsc *g, unsigned index)
{
	uint32_t value = rd(videoc_va + g->offset);

	g_gdsc_hw_old[index] = (value & (1u << 1)) != 0;
	if (g_gdsc_hw_old[index]) {
		wr(videoc_va + g->offset, value & ~(1u << 1));
		delay(1);
	}
}

/* Take HW_CONTROL off without touching what was found (the way down). */
static void
gdsc_hw_clear(struct venus_gdsc *g)
{
	uint32_t value = rd(videoc_va + g->offset);

	if ((value & (1u << 1)) != 0) {
		wr(videoc_va + g->offset, value & ~(1u << 1));
		delay(1);
	}
}

static void
gdsc_hw_restore(struct venus_gdsc *g, unsigned index)
{
	if (g_gdsc_hw_old[index]) {
		wr(videoc_va + g->offset, rd(videoc_va + g->offset) | (1u << 1));
	}
}

/* F42_06_VENUS_DEFERRED_MMCC */
static bool
gdsc_mmcc_handshake(struct venus_gdsc *g)
{
	uint32_t value;
	unsigned index = (unsigned)(g - g_gdsc);
	int mmcc = vayu_venus_mmcc_control(g_pwr);
	bool acked = false;

	if ((g_gdsc_mask & g->mask) == 0 || g->ctrl == 0) {
		return true;
	}
	/* F47_01_MVS0_SW_HANDSHAKE: keep mvs0 GDSC SW-powered (PWR_ON=1, no HW_CONTROL collapse) */
	if (g_f47_cfg.mvs0_sw && index == 1u) {
		say("vayu-venus: 1: %s MMCC/HW_CONTROL skipped (vayu_venus_mvs0_sw=1: keeping SW PWR_ON, "
		    "gdscr %#x, mmcc status %#x ctrl %#x)\n", g->name,
		    rd(videoc_va + g->offset), rd(venus_va + WRAPPER_BASE + g->status),
		    rd(venus_va + WRAPPER_BASE + g->ctrl));
		return true;
	}
	g_wrapper_old[index] = rd(venus_va + WRAPPER_BASE + g->ctrl);
	g_wrapper_ours[index] = true;
	say("vayu-venus: 1: %s MMCC: status %#x, control %#x before; writing %d%s\n", g->name,
	    rd(venus_va + WRAPPER_BASE + g->status), g_wrapper_old[index],
	    mmcc < 0 ? 0 : mmcc, mmcc < 0 ? " (the k25 handshake, a missing ack is fatal)" : "");
	wr(venus_va + WRAPPER_BASE + g->ctrl, mmcc < 0 ? 0 : (uint32_t)mmcc);
	acked = wait_bits(venus_va + WRAPPER_BASE, g->status, 1u << 1, true,
	    mmcc < 0 ? 1000 : 2000, &value);
	if (!acked) {
		if (mmcc < 0) {
			say("vayu-venus: 1: FAILED: %s MMCC handshake did not acknowledge (status %#x)\n",
			    g->name, value);
			return false;
		}
		/*
		 * The tolerant modes go on: PWR_ON is what the ARM9 and its AXI port need, and a
		 * missing ack must not hide the rest of the bring-up (VIDC_CTRL_INIT, SYS_INIT).
		 * The domain stays under software control, never handed to HW_CONTROL (bit 1).
		 */
		say("vayu-venus: 1: %s MMCC handshake: control %d, status %#x after 2 ms: NO ACK; "
		    "the domain stays under software control (gdscr %#x)\n", g->name,
		    mmcc < 0 ? 0 : mmcc, value, rd(videoc_va + g->offset));
		return true;
	}
	say("vayu-venus: 1: %s MMCC handshake: control %#x -> %d, status %#x (acknowledged)\n",
	    g->name, g_wrapper_old[index], mmcc < 0 ? 0 : mmcc, value);
	if (g->hw_trigger && mmcc >= 0 && g_gdsc_ours[index]) {
		wr(videoc_va + g->offset, rd(videoc_va + g->offset) | (1u << 1));
		delay(1);
		say("vayu-venus: 1: %s GDSC hardware trigger on after the handshake (gdscr %#x)\n", g->name,
		    rd(videoc_va + g->offset));
	}
	return true;
}

static void
gdsc_mmcc_down(struct venus_gdsc *g)
{
	uint32_t value;
	unsigned index = (unsigned)(g - g_gdsc);

	if (g_wrapper_ours[index] && g->ctrl != 0) {
		wr(venus_va + WRAPPER_BASE + g->ctrl, g_wrapper_old[index]);
		(void)wait_bits(venus_va + WRAPPER_BASE, g->status, 1u << 1,
		    g_wrapper_old[index] == 0, 1000, &value);
		g_wrapper_ours[index] = false;
		say("vayu-venus: 1: %s MMCC handshake put back to %#x (status %#x)\n",
		    g->name, g_wrapper_old[index], value);
	}
}

static bool
gdsc_up(struct venus_gdsc *g)
{
	uint32_t value;
	unsigned index = (unsigned)(g - g_gdsc);
	int mmcc = vayu_venus_mmcc_control(g_pwr);

	if ((g_gdsc_mask & g->mask) == 0) {
		say("vayu-venus: 1: %s GDSC: not asked for (vayu_venus_gdsc %#x), left as found (%#x)\n",
		    g->name, g_gdsc_mask, rd(videoc_va + g->offset));
		return true;
	}
	value = rd(videoc_va + g->offset);
	if ((value & (1u << 31)) != 0) {
		say("vayu-venus: 1: %s GDSC: on already (%#x), left on\n", g->name, value);
	} else {
		g_gdsc_ours[index] = true;
		if (g->hw_trigger) {
			gdsc_hw_record(g, index);
		}
		/* SW_COLLAPSE cleared, and SW_OVERRIDE (bit 2) too: the hardware state machine sequences. */
		value = rd(videoc_va + g->offset);
		wr(videoc_va + g->offset, value & ~(1u | 1u << 2));
		if (!wait_bits(videoc_va, g->offset, 1u << 31, true, 5000, &value)) {
			say("vayu-venus: 1: FAILED: %s GDSC did not come on (%#x)\n", g->name, value);
			return false;
		}
		say("vayu-venus: 1: %s GDSC on (%#x)\n", g->name, value);
		/*
		 * The k25 order handed the domain back to the hardware trigger here.  With tolerant
		 * modes (1..4), HW_CONTROL is only set after MMCC acknowledges (and in mode 4,
		 * MMCC itself is deferred until after core + AXI clocks are running).
		 */
		if (g->hw_trigger && mmcc < 0) {
			wr(videoc_va + g->offset, rd(videoc_va + g->offset) | (1u << 1));
			delay(1);
			say("vayu-venus: 1: %s GDSC hardware trigger on (gdscr %#x)\n", g->name,
			    rd(videoc_va + g->offset));
		}
	}
	if (g->ctrl != 0 && vayu_venus_mmcc_deferred(g_pwr)) {
		say("vayu-venus: 1: %s MMCC handshake and HW_CONTROL deferred until after core+AXI clocks\n",
		    g->name);
		return true;
	}
	return gdsc_mmcc_handshake(g);
}

static void
gdsc_down(struct venus_gdsc *g)
{
	uint32_t value;
	unsigned index = (unsigned)(g - g_gdsc);

	gdsc_mmcc_down(g);
	if (!g_gdsc_ours[index]) {
		return;
	}
	if (g->hw_trigger) {
		gdsc_hw_clear(g);               /* hardware trigger off before the collapse */
		(void)wait_bits(videoc_va, g->offset, 1u << 31, true, 1000, &value);
	}
	wr(videoc_va + g->offset, rd(videoc_va + g->offset) | 1u);
	if (!wait_bits(videoc_va, g->offset, 1u << 31, false, 5000, &value)) {
		say("vayu-venus: 1: %s GDSC DID NOT COLLAPSE (%#x)\n", g->name, value);
	} else {
		say("vayu-venus: 1: %s GDSC off (%#x)\n", g->name, value);
	}
	if (g->hw_trigger) {
		gdsc_hw_restore(g, index);      /* if it was hardware-triggered before us, it is again */
	}
	g_gdsc_ours[index] = false;
}

/* ---- video_cc's PLL0 and iris_clk_src -------------------------------------------------------------- */

#define VIDEOC_PLL0             0x42c           /* videocc-sm8150.c:131-136 */
#define PLL_MODE                0x00
#define PLL_L_VAL               0x04
#define PLL_CAL_L_VAL           0x08            /* TRION_PLL_CAL_L_VAL, clk-alpha-pll.c:79 */
#define PLL_USER_CTL            0x0c
#define PLL_USER_CTL_U          0x10
#define PLL_USER_CTL_U1         0x14
#define PLL_CONFIG_CTL          0x18
#define PLL_CONFIG_CTL_U        0x1c
#define PLL_CONFIG_CTL_U1       0x20
#define PLL_TEST_CTL            0x24
#define PLL_TEST_CTL_U          0x28
#define PLL_TEST_CTL_U1         0x2c
#define PLL_OPMODE              0x38
#define PLL_ALPHA_VAL           0x40
#define PLL_OUTCTRL             (1u << 0)
#define PLL_RESET_N             (1u << 2)
#define PLL_HW_UPDATE_BYPASS    (1u << 23)
#define PLL_LOCKED              (1u << 31)
#define PLL_STANDBY             0u
#define PLL_RUN                 1u
#define PLL_OUT_MASK            0x7u

#define VIDEOC_IRIS_CMD         0x7f0           /* videocc-sm8150.c:174-197 */
#define VIDEOC_IRIS_CFG         (VIDEOC_IRIS_CMD + 4)
#define VIDEOC_CFG_MASK         0x371fu         /* [4:0] div, [10:8] src, [13:12] mode */
#define VIDEOC_CMD_UPDATE       (1u << 0)

/* 2 x rate = 19.2 MHz * (L + alpha/65536); the RCG then divides by two (field 3). */
static bool
pll0_rates(uint32_t mhz, uint32_t *l, uint32_t *alpha)
{
	uint64_t vco_khz = (uint64_t)mhz * 2000u;
	uint32_t l_val = (uint32_t)(vco_khz / 19200u);
	uint32_t frac = (uint32_t)(((vco_khz % 19200u) << 16) / 19200u);

	if (mhz < 125 || mhz > 1000 || l_val == 0) {
		return false;
	}
	*l = l_val;
	*alpha = frac;
	return true;
}

static bool
pll0_up(void)
{
	uint32_t l, alpha, mode, opmode, value;
	bool ok = true;

	if (g_xo) {
		say("vayu-venus: 1: PLL0: not started (vayu_venus_xo=1); the iris RCG comes from XO\n");
		return true;
	}
	if (!pll0_rates(g_rate_mhz, &l, &alpha)) {
		say("vayu-venus: 1: FAILED: %u MHz is not a rate this PLL table takes\n", g_rate_mhz);
		return false;
	}
	mode = rd(videoc_va + VIDEOC_PLL0 + PLL_MODE);
	opmode = rd(videoc_va + VIDEOC_PLL0 + PLL_OPMODE);
	if ((mode & PLL_OUTCTRL) != 0 || (opmode & PLL_RUN) != 0) {
		uint32_t have_l = rd(videoc_va + VIDEOC_PLL0 + PLL_L_VAL);
		uint32_t have_a = rd(videoc_va + VIDEOC_PLL0 + PLL_ALPHA_VAL);

		if (have_l == l && have_a == alpha) {
			say("vayu-venus: 1: PLL0 runs already at 2 x %u MHz (L %#x, alpha %#x): used, not ours\n",
			    g_rate_mhz, have_l, have_a);
			return true;
		}
		say("vayu-venus: 1: FAILED: PLL0 is somebody else's (mode %#x, L %#x, alpha %#x; wanted L %#x, alpha %#x)\n",
		    mode, have_l, have_a, l, alpha);
		return false;
	}
	g_pll0_ours = true;
	ok = put(videoc_va, "pll0 L", VIDEOC_PLL0 + PLL_L_VAL, l, ~0u) &&
	    put(videoc_va, "pll0 cal L", VIDEOC_PLL0 + PLL_CAL_L_VAL, 0x44, ~0u) &&
	    put(videoc_va, "pll0 alpha", VIDEOC_PLL0 + PLL_ALPHA_VAL, alpha, ~0u) &&
	    put(videoc_va, "pll0 config", VIDEOC_PLL0 + PLL_CONFIG_CTL, 0x20485699, ~0u) &&
	    put(videoc_va, "pll0 config U", VIDEOC_PLL0 + PLL_CONFIG_CTL_U, 0x2267, ~0u) &&
	    put(videoc_va, "pll0 config U1", VIDEOC_PLL0 + PLL_CONFIG_CTL_U1, 0x24, ~0u) &&
	    put(videoc_va, "pll0 test", VIDEOC_PLL0 + PLL_TEST_CTL, 0, ~0u) &&
	    put(videoc_va, "pll0 test U", VIDEOC_PLL0 + PLL_TEST_CTL_U, 0x2, ~0u) &&
	    put(videoc_va, "pll0 test U1", VIDEOC_PLL0 + PLL_TEST_CTL_U1, 0, ~0u) &&
	    put(videoc_va, "pll0 user U", VIDEOC_PLL0 + PLL_USER_CTL_U, 0x805, ~0u) &&
	    put(videoc_va, "pll0 user U1", VIDEOC_PLL0 + PLL_USER_CTL_U1, 0xd0, ~0u);
	if (ok) {
		mode = rd(videoc_va + VIDEOC_PLL0 + PLL_MODE);
		ok = put(videoc_va, "pll0 mode", VIDEOC_PLL0 + PLL_MODE, mode | PLL_HW_UPDATE_BYPASS,
		    PLL_HW_UPDATE_BYPASS) &&
		    put(videoc_va, "pll0 mode", VIDEOC_PLL0 + PLL_MODE,
		    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) & ~PLL_OUTCTRL, PLL_OUTCTRL) &&
		    put(videoc_va, "pll0 opmode", VIDEOC_PLL0 + PLL_OPMODE, PLL_STANDBY, ~0u) &&
		    put(videoc_va, "pll0 mode", VIDEOC_PLL0 + PLL_MODE,
		    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) | PLL_RESET_N, PLL_RESET_N);
	}
	if (ok) {
		ok = put(videoc_va, "pll0 opmode", VIDEOC_PLL0 + PLL_OPMODE, PLL_RUN, ~0u);
	}
	if (ok && !wait_bits(videoc_va, VIDEOC_PLL0 + PLL_MODE, PLL_LOCKED, true, 1000, &value)) {
		say("vayu-venus: 1: FAILED: PLL0 does not lock (mode %#x)\n", value);
		ok = false;
	}
	if (ok) {
		ok = put(videoc_va, "pll0 user", VIDEOC_PLL0 + PLL_USER_CTL,
		    rd(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL) | PLL_OUT_MASK, PLL_OUT_MASK) &&
		    put(videoc_va, "pll0 mode", VIDEOC_PLL0 + PLL_MODE,
		    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) | PLL_OUTCTRL, PLL_OUTCTRL);
	}
	if (!ok) {
		return false;
	}
	say("vayu-venus: 1: PLL0 locked: 2 x %u MHz (L %#x, alpha %#x, mode %#x)\n", g_rate_mhz, l, alpha,
	    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE));
	return true;
}

static void
pll0_down(void)
{
	uint32_t value;

	if (!g_pll0_ours) {
		return;
	}
	(void)put(videoc_va, "pll0 mode", VIDEOC_PLL0 + PLL_MODE,
	    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) & ~PLL_OUTCTRL, PLL_OUTCTRL);
	(void)put(videoc_va, "pll0 user", VIDEOC_PLL0 + PLL_USER_CTL,
	    rd(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL) & ~PLL_OUT_MASK, PLL_OUT_MASK);
	(void)put(videoc_va, "pll0 opmode", VIDEOC_PLL0 + PLL_OPMODE, PLL_STANDBY, ~0u);
	wr(videoc_va + VIDEOC_PLL0 + PLL_MODE, rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) | PLL_RESET_N);
	value = rd(videoc_va + VIDEOC_PLL0 + PLL_MODE);
	g_pll0_ours = false;
	say("vayu-venus: 1: PLL0 off (mode %#x)\n", value);
}

/* The iris RCG: source 1 = PLL0 main, field 3 = /2; or source 0 (XO) with the bypass field. */
static bool
iris_rcg_up(void)
{
	uint32_t found = rd(videoc_va + VIDEOC_IRIS_CFG);
	uint32_t want = (found & ~VIDEOC_CFG_MASK) | (g_xo ? 0x001u : (1u << 8 | 3u));
	uint32_t value;

	g_rcg_old = found;
	g_rcg_set = true;
	if (!put(videoc_va, "iris rcg cfg", VIDEOC_IRIS_CFG, want, VIDEOC_CFG_MASK)) {
		return false;
	}
	wr(videoc_va + VIDEOC_IRIS_CMD, rd(videoc_va + VIDEOC_IRIS_CMD) | VIDEOC_CMD_UPDATE);
	if (!wait_bits(videoc_va, VIDEOC_IRIS_CMD, VIDEOC_CMD_UPDATE, false, 500, &value)) {
		say("vayu-venus: 1: FAILED: iris RCG does not take %#x (cmd %#x)\n", want, value);
		return false;
	}
	say("vayu-venus: 1: iris RCG: cfg %#x -> %#x (source %u, field %u)%s\n", found,
	    rd(videoc_va + VIDEOC_IRIS_CFG), (rd(videoc_va + VIDEOC_IRIS_CFG) >> 8) & 7,
	    rd(videoc_va + VIDEOC_IRIS_CFG) & 0x1f, g_xo ? ", XO 19.2 MHz" : ", PLL0/2");
	return true;
}

static void
iris_rcg_down(void)
{
	uint32_t value;

	if (!g_rcg_set) {
		return;
	}
	wr(videoc_va + VIDEOC_IRIS_CFG, g_rcg_old);
	wr(videoc_va + VIDEOC_IRIS_CMD, rd(videoc_va + VIDEOC_IRIS_CMD) | VIDEOC_CMD_UPDATE);
	(void)wait_bits(videoc_va, VIDEOC_IRIS_CMD, VIDEOC_CMD_UPDATE, false, 500, &value);
	g_rcg_set = false;
	say("vayu-venus: 1: iris RCG put back: cfg %#x (cmd %#x)\n", rd(videoc_va + VIDEOC_IRIS_CFG), value);
}

/* ---- video_cc branches ---------------------------------------------------------------------------- */

struct venus_cc_branch {
	const char *name;
	uint32_t cbcr;
	bool *ours;
	bool voted;             /* BRANCH_VOTED: no clock-off status on disable */
};

static struct venus_cc_branch g_cc[] = {
	{ "video_cc_xo",        0x984, &g_br_video_cc_xo, false },     /* videocc-sm8150.c:271-283 */
	{ "video_cc_iris_ahb",  0x8f4, &g_br_iris_ahb,    true  },     /* videocc-sm8150.c:199-215 */
	{ "video_cc_mvsc_core", 0x850, &g_br_mvsc_core,   false },     /* videocc-sm8150.c:253-269 */
	{ "video_cc_mvs0_core", 0x890, &g_br_mvs0_core,   true  },     /* videocc-sm8150.c:217-233 */
	{ "video_cc_mvs1_core", 0x8d0, &g_br_mvs1_core,   true  },     /* videocc-sm8150.c:235-251 */
};

static bool
cc_branch_up(struct venus_cc_branch *b)
{
	uint32_t value = rd(videoc_va + b->cbcr);

	if ((value & 1u) != 0) {
		say("vayu-venus: 1: %s: cbcr %#x = %#x (on already, left on)\n", b->name, b->cbcr, value);
		return true;
	}
	*b->ours = true;
	wr(videoc_va + b->cbcr, value | 1u);
	if (b->voted) {
		/*
		 * BRANCH_HALT_VOTED: the CBCR has no CLK_OFF bit to poll (the vendor driver's
		 * clk_branch does not wait on one either); the enable bit is the whole answer.
		 * k25 waited on bit 31 here, which a voted branch never sets.
		 *
		 * i27-f12-perf-gl-1 (vayu_venus27=1, the 15-step plan) stopped here at the
		 * eleventh step of fifteen: "video_cc_iris_ahb does not take its enable
		 * (voted branch, cbcr 0x8f4 = 0)". The register read 0 *after* the write --
		 * not even the CLK_OFF bit, whose clear state is what says the branch is not
		 * halted -- so either the branch is hardware gated (the file's own
		 * gcc_branch_up() knows that pattern: "a hardware-gated branch may leave the
		 * enable bit 0 while CLK_OFF is 0") or its enable is a vote register of this
		 * block that this port does not know, as the vendor's BRANCH_HALT_VOTED
		 * branches have. What the whole register at 0 does say is that the branch is
		 * *not* halted.
		 *
		 * vayu_venus27_voted=1 (default 0: the check below is exactly what it was)
		 * takes that halt status as the answer and says which evidence it used; the
		 * steps after this one (mvsc_core, the GDSCs, the MMCC handshake, the ARM9)
		 * are what then says whether the clock is really there. Nothing is written
		 * differently either way -- only what counts as on.
		 */
		delay(10);
		value = rd(videoc_va + b->cbcr);
		if ((value & 1u) == 0) {
			if (g_voted != 0 && (value & (1u << 31)) == 0) {
				say("vayu-venus: 1: %s: cbcr %#x = %#x (the enable bit does not take the write, but "
				    "CLK_OFF is clear: not halted, taken as on; vayu_venus27_voted=1)\n", b->name, b->cbcr,
				    value);
				return true;
			}
			say("vayu-venus: 1: FAILED: %s does not take its enable (voted branch, cbcr %#x = %#x)\n",
			    b->name, b->cbcr, value);
			return false;
		}
		say("vayu-venus: 1: %s: cbcr %#x -> %#x (on, voted branch)\n", b->name, b->cbcr, value);
		return true;
	}
	if (!wait_bits(videoc_va, b->cbcr, 1u << 31, false, 500, &value)) {
		say("vayu-venus: 1: FAILED: %s does not come on (cbcr %#x = %#x)\n", b->name, b->cbcr, value);
		return false;
	}
	say("vayu-venus: 1: %s: cbcr %#x -> %#x (on)\n", b->name, b->cbcr, value);
	return true;
}

static void
cc_branch_down(struct venus_cc_branch *b)
{
	uint32_t value;

	if (!*b->ours) {
		return;
	}
	value = rd(videoc_va + b->cbcr);
	wr(videoc_va + b->cbcr, value & ~1u);
	if (b->voted) {
		delay(10);
		value = rd(videoc_va + b->cbcr);
	} else {
		(void)wait_bits(videoc_va, b->cbcr, 1u << 31, true, 500, &value);
	}
	say("vayu-venus: 1: %s off (cbcr %#x = %#x)\n", b->name, b->cbcr, value);
	*b->ours = false;
}

/* ---- the power-up and its reverse ----------------------------------------------------------------- */

static bool
blocks_map(void)
{
	gcc_va = ml_io_map(GCC_PHYS, GCC_SIZE);
	videoc_va = ml_io_map(VIDEOC_PHYS, VIDEOC_SIZE);
	venus_va = ml_io_map(VENUS_PHYS, VENUS_SIZE);
	if (gcc_va == 0 || videoc_va == 0 || venus_va == 0) {
		say("vayu-venus: 1: FAILED: GCC %#lx, video_cc %#lx or venus %#lx cannot be mapped\n",
		    (unsigned long)GCC_PHYS, (unsigned long)VIDEOC_PHYS, (unsigned long)VENUS_PHYS);
		return false;
	}
	say("vayu-venus: 1: blocks: GCC %#lx, video_cc %#lx, venus %#lx (registers only)\n",
	    (unsigned long)GCC_PHYS, (unsigned long)VIDEOC_PHYS, (unsigned long)VENUS_PHYS);
	return true;
}

/*
 * The one-line-per-block picture a failure needs: what every branch, GDSC, PLL and wrapper
 * register reads at this moment.  Called on the failure paths and, with vayu_venus_regs=1, at
 * the end of a good power-up too (a run that works is the baseline the next one is read against).
 */
static void
venus_regs_dump(const char *when)
{
	if (gcc_va != 0) {
		say("vayu-venus: 1: regs (%s) gcc: ahb %#x, xo %#x, axic %#x, axi0 %#x, axi1 %#x\n", when,
		    rd(gcc_va + 0xb004), rd(gcc_va + 0xb040), rd(gcc_va + 0xb02c), rd(gcc_va + 0xb024),
		    rd(gcc_va + 0xb028));
	}
	if (videoc_va != 0) {
		say("vayu-venus: 1: regs (%s) video_cc: xo %#x, iris_ahb %#x, mvsc %#x, mvs0 %#x, mvs1 %#x\n", when,
		    rd(videoc_va + 0x984), rd(videoc_va + 0x8f4), rd(videoc_va + 0x850), rd(videoc_va + 0x890),
		    rd(videoc_va + 0x8d0));
		say("vayu-venus: 1: regs (%s) video_cc: pll0 mode %#x, iris cfg %#x, gdscr mvsc %#x, mvs0 %#x, mvs1 %#x\n",
		    when, rd(videoc_va + VIDEOC_PLL0 + PLL_MODE), rd(videoc_va + VIDEOC_IRIS_CFG),
		    rd(videoc_va + 0x814), rd(videoc_va + 0x874), rd(videoc_va + 0x8b4));
	}
	if (venus_va != 0) {
		say("vayu-venus: 1: regs (%s) wrapper: hw %#x, power %#x, mmcc0 status %#x control %#x, "
		    "mmcc1 status %#x control %#x, intr status %#x mask %#x\n", when,
		    rd(venus_va + WRAPPER_BASE + WRAPPER_HW_VERSION), rd(venus_va + WRAPPER_BASE + WRAPPER_POWER_STATUS),
		    rd(venus_va + WRAPPER_BASE + WRAPPER_VCODEC0_STATUS), rd(venus_va + WRAPPER_BASE + WRAPPER_VCODEC0_CTRL),
		    rd(venus_va + WRAPPER_BASE + WRAPPER_VCODEC1_STATUS), rd(venus_va + WRAPPER_BASE + WRAPPER_VCODEC1_CTRL),
		    rd(venus_va + WRAPPER_BASE + WRAPPER_INTR_STATUS), rd(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK));
		say("vayu-venus: 1: regs (%s) bounds: cpa %#x..%#x, fw %#x..%#x, nonpix %#x..%#x, a9ss_rst %#x\n",
		    when,
		    rd(venus_va + WRAPPER_BASE + 0x1020), rd(venus_va + WRAPPER_BASE + 0x1024),
		    rd(venus_va + WRAPPER_BASE + 0x1028), rd(venus_va + WRAPPER_BASE + 0x102c),
		    rd(venus_va + WRAPPER_BASE + 0x1030), rd(venus_va + WRAPPER_BASE + 0x1034),
		    rd(venus_va + WRAPPER_BASE + 0x3000));
		if (g_power_up) {
			say("vayu-venus: 1: regs (%s) cpu: arg0 %#x, arg1 %#x, arg2 %#x, uc %#x/%#x, sfr %#x, "
			    "status %#x%s, cgc_dis %#x, clk_cfg %#x\n", when,
			    rd(venus_va + CPU_CS_BASE + CPU_CS_SCIACMDARG0), rd(venus_va + CPU_CS_BASE + CPU_CS_SCIACMDARG1),
			    rd(venus_va + CPU_CS_BASE + CPU_CS_SCIACMDARG2), rd(venus_va + CPU_CS_BASE + UC_REGION_ADDR),
			    rd(venus_va + CPU_CS_BASE + UC_REGION_SIZE), rd(venus_va + CPU_CS_BASE + SFR_ADDR),
			    rd(venus_va + WRAPPER_BASE + WRAPPER_CPU_STATUS),
			    (rd(venus_va + WRAPPER_BASE + WRAPPER_CPU_STATUS) & WRAPPER_CPU_STATUS_WFI) != 0 ? " (WFI)" : "",
			    rd(venus_va + WRAPPER_BASE + WRAPPER_CPU_CGC_DIS),
			    rd(venus_va + WRAPPER_BASE + 0x2000));
		}
	}
}

/* F42_06_VENUS_MODE4_EXEC */
/* The active block resets (gated on g_gdsc_mask), then the firmware's line masked and acked. */
static void
venus_resets(void)
{
	venus_reset_pulse(gcc_va, "gcc video_axic", 0xb02c);
	venus_reset_pulse(videoc_va, "video_cc mvsc_core", 0x850);
	if ((g_gdsc_mask & 2u) != 0) {
		venus_reset_pulse(gcc_va, "gcc video_axi0", 0xb024);
	} else {
		say("vayu-venus: 1: reset gcc video_axi0 (0xb024): skipped (vayu_venus_gdsc %#x)\n",
		    g_gdsc_mask);
	}
	if ((g_gdsc_mask & 4u) != 0) {
		venus_reset_pulse(gcc_va, "gcc video_axi1", 0xb028);
	} else {
		say("vayu-venus: 1: reset gcc video_axi1 (0xb028): skipped (vayu_venus_gdsc %#x)\n",
		    g_gdsc_mask);
	}
	/* F44C_VPU5: Xiaomi vayu clock_config_on_enable_vpu5() + VPU5 masked-all reset value 0x1f6 */
	wr(venus_va + WRAPPER_BASE + WRAPPER_CPU_CGC_DIS, 0);
	wr(venus_va + WRAPPER_BASE + 0x2000, 0); /* VIDC_WRAPPER_CPU_CLOCK_CONFIG = 0 */
	wr(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK, 0x1f6);
	wr(venus_va + CPU_CS_BASE + CPU_CS_A2HSOFTINTCLR, 1);
	wr(venus_va + WRAPPER_BASE + WRAPPER_INTR_CLEAR, VENUS_INTR_ALL);
}

/* One step of vayu_venus_power_plan().  False stops the power-up; the teardown runs in reverse. */
static bool
venus_power_step(uint32_t step)
{
	switch (step) {
	case VAYU_VENUS_POWER_RAILS:
		return rails_up();
	case VAYU_VENUS_POWER_BCM:
		return bcm_up();
	case VAYU_VENUS_POWER_GCC_AHB:
		return gcc_video_ahb_up();
	case VAYU_VENUS_POWER_GCC_REST:
		return gcc_video_rest_up();
	case VAYU_VENUS_POWER_GCC_XO:
		return gcc_branch_up(&g_gcc[1]);
	case VAYU_VENUS_POWER_GCC_AXIC:
		return gcc_branch_up(&g_gcc[2]);
	case VAYU_VENUS_POWER_GCC_AXI0:
		if ((g_gdsc_mask & 2u) == 0) {
			say("vayu-venus: 1: gcc video_axi0: not asked for (vayu_venus_gdsc %#x), left as found\n",
			    g_gdsc_mask);
			return true;
		}
		return gcc_branch_up(&g_gcc[3]);
	case VAYU_VENUS_POWER_GCC_AXI1:
		if ((g_gdsc_mask & 4u) == 0) {
			say("vayu-venus: 1: gcc video_axi1: not asked for (vayu_venus_gdsc %#x), left as found\n",
			    g_gdsc_mask);
			return true;
		}
		return gcc_branch_up(&g_gcc[4]);
	case VAYU_VENUS_POWER_CC_XO:
		return cc_branch_up(&g_cc[0]);
	case VAYU_VENUS_POWER_PLL0:
		return pll0_up();
	case VAYU_VENUS_POWER_IRIS_RCG:
		return iris_rcg_up();
	case VAYU_VENUS_POWER_IRIS_AHB:
		return cc_branch_up(&g_cc[1]);
	case VAYU_VENUS_POWER_MVSC_CORE:
		return cc_branch_up(&g_cc[2]);
	case VAYU_VENUS_POWER_MVS0_CORE:
		if ((g_gdsc_mask & 2u) == 0) {
			say("vayu-venus: 1: video_cc_mvs0_core: not asked for (vayu_venus_gdsc %#x), left as found\n",
			    g_gdsc_mask);
			return true;
		}
		return cc_branch_up(&g_cc[3]);
	case VAYU_VENUS_POWER_MVS1_CORE:
		if ((g_gdsc_mask & 4u) == 0) {
			say("vayu-venus: 1: video_cc_mvs1_core: not asked for (vayu_venus_gdsc %#x), left as found\n",
			    g_gdsc_mask);
			return true;
		}
		return cc_branch_up(&g_cc[4]);
	case VAYU_VENUS_POWER_GDSC_MVSC:
		return gdsc_up(&g_gdsc[0]);
	case VAYU_VENUS_POWER_GDSC_MVS0:
		return gdsc_up(&g_gdsc[1]);
	case VAYU_VENUS_POWER_GDSC_MVS1:
		return gdsc_up(&g_gdsc[2]);
	case VAYU_VENUS_POWER_MMCC_HANDSHAKE:
		if (!gdsc_mmcc_handshake(&g_gdsc[1])) {
			return false;
		}
		return gdsc_mmcc_handshake(&g_gdsc[2]);
	case VAYU_VENUS_POWER_RESETS:
		venus_resets();
		return true;
	default:
		say("vayu-venus: 1: FAILED: power step %u is not one of the plan's\n", step);
		return false;
	}
}

static bool
venus_power_up(void)
{
	uint8_t plan[VAYU_VENUS_POWER_STEPS];
	unsigned steps;

	if (!blocks_map()) {
		return false;
	}
	g_power_started = true;
	steps = vayu_venus_power_plan(g_pwr, plan, sizeof(plan));
	if (steps == 0) {
		say("vayu-venus: 1: FAILED: no power plan for vayu_venus_pwr=%u\n", g_pwr);
		return false;
	}
	say("vayu-venus: 1: power-up plan %u (%s, MMCC control %d): %u steps\n", g_pwr,
	    vayu_venus_power_mode_name(g_pwr), vayu_venus_mmcc_control(g_pwr), steps);
	for (unsigned i = 0; i < steps; i++) {
		say("vayu-venus: 1: power step %u/%u: %s\n", i + 1, steps,
		    vayu_venus_power_step_name(plan[i]));
		if (!venus_power_step(plan[i])) {
			say("vayu-venus: 1: FAILED: power step %u/%u (%s); the teardown runs in reverse\n",
			    i + 1, steps, vayu_venus_power_step_name(plan[i]));
			venus_regs_dump("the failed step");
			return false;
		}
	}
	g_power_up = true;
	if (g_regs) {
		venus_regs_dump("after power-up");
	}
	say("vayu-venus: 1: powered: rails, BCM%s, GCC, GDSCs %#x, PLL0 %s, iris RCG, branches, %u-step "
	    "plan %u; the firmware's interrupt is masked\n", g_bcm_voted ? " (video NoC/DDR)" : "", g_gdsc_mask,
	    g_xo ? "skipped" : "at 2 x the iris rate", steps, g_pwr);
	return true;
}

static void
venus_power_down(void)
{
	if (vayu_venus_mmcc_deferred(g_pwr)) {
		/* Exact reverse teardown of mode 4 (steps 11 -> 1): wrapper MMCC -> per-domain AXI/core/GDSC -> base clks -> BCM */
		gdsc_mmcc_down(&g_gdsc[2]);
		gdsc_mmcc_down(&g_gdsc[1]);
		gcc_branch_down(&g_gcc[4]);     /* gcc video_axi1 */
		cc_branch_down(&g_cc[4]);       /* video_cc_mvs1_core */
		gdsc_down(&g_gdsc[2]);          /* GDSC mvs1 */
		gcc_branch_down(&g_gcc[3]);     /* gcc video_axi0 */
		cc_branch_down(&g_cc[3]);       /* video_cc_mvs0_core */
		gdsc_down(&g_gdsc[1]);          /* GDSC mvs0 */
		gcc_branch_down(&g_gcc[2]);     /* gcc video_axic */
		cc_branch_down(&g_cc[2]);       /* video_cc_mvsc_core */
		gdsc_down(&g_gdsc[0]);          /* GDSC mvsc */
		cc_branch_down(&g_cc[1]);       /* video_cc_iris_ahb */
		iris_rcg_down();
		pll0_down();
		gcc_branch_down(&g_gcc[1]);     /* gcc video_xo */
		cc_branch_down(&g_cc[0]);       /* video_cc_xo */
		gcc_branch_down(&g_gcc[0]);     /* gcc video_ahb */
	} else {
		for (int i = (int)(sizeof(g_cc) / sizeof(g_cc[0])) - 1; i >= 0; i--) {
			cc_branch_down(&g_cc[i]);
		}
		iris_rcg_down();
		pll0_down();
		for (int i = (int)(sizeof(g_gdsc) / sizeof(g_gdsc[0])) - 1; i >= 0; i--) {
			gdsc_down(&g_gdsc[i]);
		}
		gcc_video_down();
	}
	bcm_down();                             /* last: nothing above may touch DDR after this */
	if (g_rails_voted) {
		say("vayu-venus: 1: RPMh: mmcx.lvl/mx.lvl left at level %u: a shared rail, never voted down\n",
		    g_rail_level);
	}
	g_power_started = false;
	g_power_up = false;
}

/* ---- the apps SMMU: one free match register and one free context, our own tables ---------------- */

#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define VENUS_PTE               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)

/*
 * The non-secure Venus context: stream 0x2300 under mask 0x60 on this phone.  The vendor
 * sm8150-vidc.dtsi:95-101 and its own comment print 0x1300, but the device tree this phone
 * actually boots with (and that the stashed recovery DT in firmware/vayu/dt has) gives
 * 0x2300 in the same bank: live.dts:25266-25271 "iommus = <0x26 0x2300 0x60>"; the other
 * three banks move with it (0x2301/0x2303/0x2304).  An SMR left for 0x1300 would never see
 * the firmware's traffic.
 */
#define VENUS_SID               0x2300          /* live.dts:25268; vendor dtsi says 0x1300 */
#define VENUS_SID_VENDOR        0x1300          /* sm8150-vidc.dtsi:95-101: the family vayu_venus_real=2 programmes */
#define VENUS_SID_MASK          0x60
#define VENUS_IOVA              0x25800000ull   /* the venus_ns pool's first address */

/*
 * vayu_venus_real: which of those two families the table in front of us carries. One read of every match register,
 * no write: a live entry here is somebody else's (TZ's, or a driver of this tree's), so this only says it, and
 * vayu_venus_real=2 programmes the vendor dtsi's family instead of the live DT's when the report says the traffic
 * is there. The vendor sm8150-vidc.dtsi and this phone's live.dts disagree (:1244-1250), and this is the only
 * source in the phone that can settle it.
 */
static void
smmu_families(uint32_t matches)
{
	const uint32_t families[2] = { VENUS_SID, VENUS_SID_VENDOR };

	for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
		bool live = false;

		/* F43_02_VENUS_SMMU_OVERLAP_FAMILIES */
		for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
			uint32_t smr = rd(g_smmu_va + SMMU_SMR(n));

			if ((smr >> 31) == 0 ||
			    ((families[i] ^ (smr & 0x7fffu)) & ~(((smr >> 16) & 0x7fffu) | VENUS_SID_MASK) & 0x7fffu) != 0) {
				continue;
			}
			live = true;
			say("vayu-venus: 1: smmu: family %#x/%#x is live at match register %u: smr %#x, s2cr %#x (type %u, "
			    "context %u)%s\n", families[i], VENUS_SID_MASK, n, smr, rd(g_smmu_va + SMMU_S2CR(n)),
			    (rd(g_smmu_va + SMMU_S2CR(n)) >> 16) & 3, rd(g_smmu_va + SMMU_S2CR(n)) & 0xff,
			    families[i] == g_smmu_sid ? "" : ": the firmware's traffic is on this family, not on the one this "
			    "run programmes (vayu_venus_real=2 programmes this one)");
		}
		if (!live) {
			say("vayu-venus: 1: smmu: family %#x/%#x has no live match\n", families[i], VENUS_SID_MASK);
		}
	}
}

/*
 * What the hypervisor did with a write that did not stay, in the terms this project's own runs have seen
 * (lab/docs/research/vayu-ds-20261103/AN_CAM_REPORT.md:106 and :122-125, run 1069: a match written as bypass read
 * back as fault, and one SMR write was dropped altogether). Called only on the failure path, so a good run says
 * nothing extra.
 */
static void
smmu_rejected(uint32_t wanted_smr, uint32_t context, uint32_t wanted_ttbr0)
{
	uint32_t smr = rd(g_smmu_va + SMMU_SMR(g_smmu_match));
	uint32_t s2cr = rd(g_smmu_va + SMMU_S2CR(g_smmu_match));
	uint32_t sctlr = rd(g_smmu_context + SMMU_CB_SCTLR);

	if (smr == 0) {
		say("vayu-venus: 1: smmu: the match register reads 0, so the write was dropped: the hypervisor did the same "
		    "to FastRPC's smr %#x\n", wanted_smr);
	} else if (smr != wanted_smr) {
		say("vayu-venus: 1: smmu: the match register kept %#x of %#x\n", smr, wanted_smr);
	}
	if (((s2cr >> 16) & 3) == 2) {
		say("vayu-venus: 1: smmu: the type reads fault (context %u), which is what the hypervisor substitutes for a "
		    "match it refuses: no stream of family %#x/%#x reaches our tables\n", s2cr & 0xff, g_smmu_sid,
		    g_smmu_sid_mask);
	} else if ((s2cr & 0xff) != context) {
		say("vayu-venus: 1: smmu: the type/context reads %#x, not context %u\n", s2cr, context);
	}
	if ((sctlr & 1) == 0) {
		say("vayu-venus: 1: smmu: the context's sctlr reads %#x: it was not left enabled\n", sctlr);
	}
	if (rd(g_smmu_context + SMMU_CB_TTBR0) != wanted_ttbr0) {
		say("vayu-venus: 1: smmu: ttbr0 reads %#x, not %#x: the hypervisor does not emulate this bank's tables\n",
		    rd(g_smmu_context + SMMU_CB_TTBR0), wanted_ttbr0);
	}
}

/* Reads only: which match register and context are free, and whether ours is somebody's already. */
static bool
smmu_find(void)
{
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts, page, pages;

	if (g_smmu_va == 0) {
		g_smmu_va = ml_io_map(APPS_SMMU_PHYS, APPS_SMMU_SIZE);
		if (g_smmu_va == 0) {
			say("vayu-venus: 1: FAILED: the apps SMMU cannot be mapped at %#lx\n", (unsigned long)APPS_SMMU_PHYS);
			return false;
		}
	}
	scr0 = rd(g_smmu_va + SMMU_SCR0);
	idr0 = rd(g_smmu_va + SMMU_IDR0);
	idr1 = rd(g_smmu_va + SMMU_IDR1);
	matches = idr0 & 0xff;
	contexts = idr1 & 0xff;
	if (g_smmu_sid_mask == 0) {
		g_smmu_sid = VENUS_SID;
		g_smmu_sid_mask = VENUS_SID_MASK;
	}
	say("vayu-venus: 1: smmu: scr0 %#x idr0 %#x idr1 %#x: %u match registers, %u contexts; this run programmes the "
	    "streams %#x/%#x\n", scr0, idr0, idr1, matches, contexts, g_smmu_sid, g_smmu_sid_mask);
	if ((scr0 & (1u << 3)) != 0) {
		say("vayu-venus: 1: FAILED: the SMMU has 16-bit stream numbers (EXIDS), which this file is not written for\n");
		return false;
	}
	if (contexts > sizeof(used) / sizeof(used[0])) {
		contexts = sizeof(used) / sizeof(used[0]);
	}
	page = (idr1 >> 31) ? 0x10000 : 0x1000;
	pages = 2u << ((idr1 >> 28) & 7);
	/* F43_02_VENUS_SMMU_FIND_SCAN */
	g_smmu_match = ~0u;
	g_smmu_context = 0;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(g_smmu_va + SMMU_SMR(n)), s2cr = rd(g_smmu_va + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fffu, mask = (smr >> 16) & 0x7fffu;

		if ((smr >> 31) != 0) {
			used[s2cr & 0xff] = true;
			if (((stream ^ g_smmu_sid) & ~(mask | g_smmu_sid_mask) & 0x7fffu) == 0) {
				say("vayu-venus: 1: FAILED: match register %u overlaps streams %#x/%#x already "
				    "(smr %#x, s2cr %#x): somebody's, left alone\n", n, g_smmu_sid, g_smmu_sid_mask, smr, s2cr);
				g_smmu_match = ~0u;
				return false;
			}
		} else if (g_smmu_match == ~0u) {
			g_smmu_match = n;
			g_smmu_old_smr = smr;
			g_smmu_old_s2cr = s2cr;
		}
	}
	if (g_real != 0) {
		smmu_families(matches);
	}
	if (g_smmu_match == ~0u) {
		say("vayu-venus: 1: FAILED: no match register left\n");
		return false;
	}
	if (g_smmu_second == 0) {
		g_smmu_second = ml_io_map(APPS_SMMU_PHYS + page, 0x1000);
	}
	if (g_smmu_second == 0) {
		say("vayu-venus: 1: FAILED: SMMU global-1 page cannot be mapped for match register %u\n",
		    g_smmu_match);
		g_smmu_match = ~0u;
		return false;
	}
	for (g_smmu_context_n = 0; g_smmu_context_n < contexts; g_smmu_context_n++) {
		vm_offset_t cb_va;
		uint32_t cb_sctlr;

		if (used[g_smmu_context_n]) {
			continue;
		}
		cb_va = ml_io_map(APPS_SMMU_PHYS + (uint64_t)(pages + g_smmu_context_n) * page, 0x1000);
		if (cb_va == 0) {
			say("vayu-venus: 1: FAILED: match register %u and context %u cannot be mapped\n",
			    g_smmu_match, g_smmu_context_n);
			g_smmu_match = ~0u;
			return false;
		}
		cb_sctlr = rd(cb_va + SMMU_CB_SCTLR);
		if ((cb_sctlr & 1u) != 0) {
			say("vayu-venus: 1: smmu: unreferenced context %u is already on (sctlr %#x); trying the next\n",
			    g_smmu_context_n, cb_sctlr);
			continue;
		}
		g_smmu_context = cb_va;
		g_smmu_old_sctlr = cb_sctlr;
		break;
	}
	if (g_smmu_context == 0 || g_smmu_context_n >= contexts) {
		say("vayu-venus: 1: FAILED: no free disabled context left (match register %u)\n", g_smmu_match);
		g_smmu_match = ~0u;
		return false;
	}
	say("vayu-venus: 1: smmu: free: match register %u (smr %#x, s2cr %#x), context %u at %#lx (sctlr %#x)\n",
	    g_smmu_match, g_smmu_old_smr, g_smmu_old_s2cr, g_smmu_context_n,
	    (unsigned long)(APPS_SMMU_PHYS + (pages + g_smmu_context_n) * page), g_smmu_old_sctlr);
	return true;
}

/*
 * The queues' and (M2) the buffer pool's physical pages at VENUS_IOVA behind a stage-1 context
 * of ours: context first, then the match register, exactly vayu_camera.c's order
 * (vayu_camera.c:2403-2521). The two blocks are contiguous in IOVA space (4 KB L3 pages; the
 * pool starts at VENUS_IOVA + VENUS_SHARED_BYTES = 0x25b00000) -- but not in physical memory.
 */
/* F44_01_VENUS_SMMU_BOUNDS */
static bool
smmu_up(uint64_t pa, uint64_t bytes, uint64_t pool_pa, uint64_t pool_bytes)
{
	/* F43_02_VENUS_SMMU_SEES_AFTER_FIND */
	uint64_t *root, *second, *third, table_pa, table_root, total;
	uint32_t thirds, pages, shared_pages, l2_start;
	uint32_t value, sees = 0;

	if ((VENUS_IOVA & 0x1fffffull) != 0 || bytes == 0 || pa == 0 || (pa & 0xfff) != 0 ||
	    (bytes & 0xfff) != 0 ||
	    (pool_bytes != 0 && (pool_pa == 0 || (pool_pa & 0xfff) != 0 || (pool_bytes & 0xfff) != 0)) ||
	    __builtin_add_overflow(bytes, pool_bytes, &total)) {
		say("vayu-venus: 1: FAILED: no queue memory to map\n");
		return false;
	}
	thirds = (uint32_t)((total + 0x1fffffull) >> 21);
	pages = (uint32_t)(total >> 12);
	shared_pages = (uint32_t)(bytes >> 12);
	l2_start = (uint32_t)((VENUS_IOVA >> 21) & 0x1ffu);
	if (thirds == 0 || l2_start + thirds > 512u) {
		say("vayu-venus: 1: FAILED: SMMU mapping %llu KB at %#llx overflows L2 table\n",
		    (unsigned long long)(total >> 10), (unsigned long long)VENUS_IOVA);
		return false;
	}
	hakios_smmu_lock();
	if (!smmu_find()) {
		hakios_smmu_unlock();
		return false;
	}
	/* Compute SMR AFTER smmu_find() has initialized g_smmu_sid/g_smmu_sid_mask, and guard HYP denylist. */
	sees = (1u << 31) | ((g_smmu_sid_mask & 0x7fffu) << 16) | (g_smmu_sid & 0x7fffu);
	if (g_smmu_sid == 0 || (g_smmu_sid & ~0x7fffu) != 0 || (g_smmu_sid_mask & ~0x7fffu) != 0 ||
	    (sees & 0x80007fffu) == 0x80000000u || (sees & 0x80007fffu) == 0x800002e0u) {
		say("vayu-venus: 1: FAILED: refusing invalid/HYP-denylisted SMR %#x (sid %#x mask %#x)\n",
		    sees, g_smmu_sid, g_smmu_sid_mask);
		g_smmu_match = ~0u;
		g_smmu_context = 0;
		hakios_smmu_unlock();
		return false;
	}
	g_smmu_tables_bytes = round_page((vm_size_t)((2 + thirds) * 4096));
	g_smmu_tables = 0;
	if (kmem_alloc(kernel_map, &g_smmu_tables, (vm_size_t)g_smmu_tables_bytes,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("vayu-venus: 1: FAILED: no memory for the SMMU page tables\n");
		g_smmu_match = ~0u;
		g_smmu_context = 0;
		hakios_smmu_unlock();
		return false;
	}
	table_pa = kvtophys(g_smmu_tables);
	if (table_pa == 0 || (table_pa & 0x0000fffffffff000ULL) != table_pa) {
		say("vayu-venus: 1: FAILED: SMMU table root PA %#llx is invalid\n", (unsigned long long)table_pa);
		kmem_free(kernel_map, g_smmu_tables, (vm_size_t)g_smmu_tables_bytes);
		g_smmu_tables = 0;
		g_smmu_tables_bytes = 0;
		g_smmu_match = ~0u;
		g_smmu_context = 0;
		hakios_smmu_unlock();
		return false;
	}
	root = (uint64_t *)g_smmu_tables;
	second = (uint64_t *)(g_smmu_tables + 4096);
	root[(VENUS_IOVA >> 30) & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	for (uint32_t t = 0; t < thirds; t++) {
		third = (uint64_t *)(g_smmu_tables + (2 + t) * 4096);

		second[((VENUS_IOVA >> 21) & 0x1ff) + t] = kvtophys((vm_offset_t)third) | 3;
		for (uint32_t p = 0; p < 512 && t * 512 + p < pages; p++) {
			uint32_t index = t * 512 + p;
			uint64_t phys = index < shared_pages ? pa + 4096ull * index :
			                pool_pa + 4096ull * (index - shared_pages);

			third[p] = phys | VENUS_PTE;
		}
	}
	for (vm_offset_t line = g_smmu_tables; line < g_smmu_tables + (2 + thirds) * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy" : : : "memory");
	table_root = table_pa | (uint64_t)g_smmu_context_n << 48;
	say("vayu-venus: 1: smmu: context %u gets our tables for %llu KB at %#llx%s; match register %u sends "
	    "streams %#x/%#x through it\n", g_smmu_context_n, (unsigned long long)(total >> 10),
	    (unsigned long long)VENUS_IOVA,
	    pool_bytes != 0 ? " and the buffer pool after them" : "",
	    g_smmu_match, g_smmu_sid, g_smmu_sid_mask);
	if (!put(g_smmu_context, "smmu sctlr", SMMU_CB_SCTLR, 0, ~0u) ||
	    !put(g_smmu_second, "smmu cba2r", SMMU_CBA2R(g_smmu_context_n), SMMU_CBA2R_64_BIT, ~0u) ||
	    !put(g_smmu_second, "smmu cbar", SMMU_CBAR(g_smmu_context_n), SMMU_CBAR_STAGE_1, 0x30000) ||
	    !put(g_smmu_context, "smmu tcr2", SMMU_CB_TCR2, SMMU_TCR2, SMMU_TCR2) ||
	    !put(g_smmu_context, "smmu tcr", SMMU_CB_TCR, SMMU_TCR_39_BITS, ~0u) ||
	    !put(g_smmu_context, "smmu ttbr0", SMMU_CB_TTBR0, (uint32_t)table_root, ~0u) ||
	    !put(g_smmu_context, "smmu ttbr0 high", SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32), ~0u) ||
	    !put(g_smmu_context, "smmu ttbr1", SMMU_CB_TTBR1, 0, ~0u) ||
	    !put(g_smmu_context, "smmu ttbr1 high", SMMU_CB_TTBR1 + 4, 0, ~0u) ||
	    !put(g_smmu_context, "smmu mair0", SMMU_CB_MAIR0, SMMU_MAIR0, ~0u) ||
	    !put(g_smmu_context, "smmu mair1", SMMU_CB_MAIR1, 0, ~0u)) {
		hakios_smmu_unlock();
		return false;
	}
	wr(g_smmu_context + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(g_smmu_context + SMMU_CB_TLBIASID, g_smmu_context_n);
	wr(g_smmu_context + SMMU_CB_TLBSYNC, 1);
	if (!wait_bits(g_smmu_context, SMMU_CB_TLBSTATUS, 1, false, 10000, &value)) {
		say("vayu-venus: 1: FAILED: the SMMU does not finish forgetting old translations (tlbstatus %#x)\n", value);
		hakios_smmu_unlock();
		return false;
	}
	if (!put(g_smmu_context, "smmu sctlr", SMMU_CB_SCTLR, SMMU_SCTLR_ON, 1)) {
		hakios_smmu_unlock();
		return false;
	}
	g_smmu_on = true;
	/* F43_02_VENUS_SMMU_POST_SMR_DSB */
	if (!put(g_smmu_va, "smmu s2cr", SMMU_S2CR(g_smmu_match), g_smmu_context_n, 0x300ff) ||
	    !put(g_smmu_va, "smmu smr", SMMU_SMR(g_smmu_match), sees, ~0u)) {
		smmu_rejected(sees, g_smmu_context_n, (uint32_t)table_root);
		hakios_smmu_unlock();
		return false;
	}
	if (rd(g_smmu_va + SMMU_SMR(g_smmu_match)) != sees ||
	    (rd(g_smmu_va + SMMU_S2CR(g_smmu_match)) & 0x300ff) != g_smmu_context_n ||
	    (rd(g_smmu_context + SMMU_CB_SCTLR) & 1) == 0 ||
	    rd(g_smmu_context + SMMU_CB_TTBR0) != (uint32_t)table_root) {
		say("vayu-venus: 1: FAILED: the SMMU did not take what was written (smr %#x s2cr %#x sctlr %#x ttbr0 %#x): "
		    "the hypervisor may own it\n", rd(g_smmu_va + SMMU_SMR(g_smmu_match)),
		    rd(g_smmu_va + SMMU_S2CR(g_smmu_match)), rd(g_smmu_context + SMMU_CB_SCTLR),
		    rd(g_smmu_context + SMMU_CB_TTBR0));
		smmu_rejected(sees, g_smmu_context_n, (uint32_t)table_root);
		hakios_smmu_unlock();
		return false;
	}
	__asm__ volatile ("dsb sy" : : : "memory");
	hakios_smmu_unlock();
	say("vayu-venus: 1: smmu: streams %#x/%#x go through context %u with our page tables\n",
	    g_smmu_sid, g_smmu_sid_mask, g_smmu_context_n);
	return true;
}

/*
 * What the firmware was refused, if anything: the context's FSR/FAR and the global FSR give the
 * address a failed fetch went to, which is what tells "the ARM9 read through our context" from
 * "it never got that far" (camera's smmu_faults()).  Read once and cleared.
 */
static bool
smmu_faults(void)
{
	uint32_t status, global, far_low, far_high, fsynr;

	if (!g_smmu_on) {
		return false;
	}
	status = rd(g_smmu_context + SMMU_CB_FSR);
	global = rd(g_smmu_va + SMMU_SGFSR);
	far_low = rd(g_smmu_context + SMMU_CB_FAR);
	far_high = rd(g_smmu_context + SMMU_CB_FAR + 4);
	fsynr = rd(g_smmu_context + SMMU_CB_FSYNR0);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("vayu-venus: 1: smmu: the firmware was refused nothing (context %u, fsr 0, sgfsr 0)\n",
		    g_smmu_context_n);
		return false;
	}
	say("vayu-venus: 1: SMMU REFUSED A REQUEST: context %u status %#x address %#llx syndrome %#x; "
	    "global %#x stream %#x\n", g_smmu_context_n, status,
	    (unsigned long long)((uint64_t)far_high << 32 | far_low), fsynr, global,
	    rd(g_smmu_va + SMMU_SGFSYNR1));
	wr(g_smmu_context + SMMU_CB_FSR, SMMU_FSR_ALL);
	/* N03_VENUS_VT_SMMU_FAULT */
	g_vt_smmu_fault_cnt++;
	return true;
}

/* The match register and the context back as they were found; the tables are freed last. */
static void
smmu_down(void)
{
	uint32_t value;

	if (g_smmu_match == ~0u || g_smmu_context == 0) {
		g_smmu_match = ~0u;
		return;
	}
	(void)smmu_faults();
	hakios_smmu_lock();
	wr(g_smmu_va + SMMU_SMR(g_smmu_match), g_smmu_old_smr);
	wr(g_smmu_va + SMMU_S2CR(g_smmu_match), g_smmu_old_s2cr);
	if (g_smmu_on) {
		wr(g_smmu_context + SMMU_CB_SCTLR, g_smmu_old_sctlr);
	}
	wr(g_smmu_context + SMMU_CB_TTBR0, 0);
	wr(g_smmu_context + SMMU_CB_TTBR0 + 4, 0);
	wr(g_smmu_context + SMMU_CB_TLBIASID, g_smmu_context_n);
	wr(g_smmu_context + SMMU_CB_TLBSYNC, 1);
	(void)wait_bits(g_smmu_context, SMMU_CB_TLBSTATUS, 1, false, 10000, &value);
	hakios_smmu_unlock();
	g_smmu_on = false;
	g_smmu_match = ~0u;
	if (g_smmu_tables != 0) {
		kmem_free(kernel_map, g_smmu_tables, (vm_size_t)g_smmu_tables_bytes);
		g_smmu_tables = 0;
		g_smmu_tables_bytes = 0;
	}
	say("vayu-venus: 1: smmu: match register and context put back as they were found\n");
}

/* The panic path: writes only, no lock, no sleep, no free. */
static void
smmu_down_quiesce(void)
{
	if (g_smmu_match == ~0u || g_smmu_context == 0) {
		g_smmu_match = ~0u;
		return;
	}
	(void)smmu_faults();
	wr(g_smmu_va + SMMU_SMR(g_smmu_match), g_smmu_old_smr);
	wr(g_smmu_va + SMMU_S2CR(g_smmu_match), g_smmu_old_s2cr);
	wr(g_smmu_context + SMMU_CB_SCTLR, g_smmu_old_sctlr);
	wr(g_smmu_context + SMMU_CB_TTBR0, 0);
	wr(g_smmu_context + SMMU_CB_TTBR0 + 4, 0);
	wr(g_smmu_context + SMMU_CB_TLBIASID, g_smmu_context_n);
	wr(g_smmu_context + SMMU_CB_TLBSYNC, 1);
	g_smmu_on = false;
	g_smmu_match = ~0u;
}

/* ---- the HFI shared memory ------------------------------------------------------------------------ */

/* F44_01_VENUS_LINUX_HFI_LAYOUT */
/* Exact Linux hfi_venus.c SM8150 layout (table @ 0x0, queues @ 0xc0, SFR @ 0x259000, SHARED_QSIZE = 3 MiB) */
#define VENUS_TABLE_OFF         0x0
/* The table and the queue headers are sys/vayu_venus_hfi.h's, so the host test checks these bytes. */
#define VENUS_TABLE_BYTES       VAYU_HFI_TABLE_BYTES  /* 0xc0 */
#define VENUS_QHDR_OFF          VAYU_HFI_QHDR_OFFSET  /* sizeof(struct hfi_queue_table_header) = 0x18 */
#define VENUS_QHDR_BYTES        VAYU_HFI_QHDR_BYTES   /* sizeof(struct hfi_queue_header) = 0x38 */
#define VENUS_QUEUE_COUNT       VAYU_HFI_IFACEQ_NUM   /* 3 */
#define VENUS_QUEUE_BYTES       VAYU_HFI_QUEUE_BYTES  /* 1024 * 50 * 16 = 0xc8000, hfi_venus.c:36-44 */
#define VENUS_QUEUES_OFF        (VENUS_TABLE_OFF + VENUS_TABLE_BYTES)   /* 0xc0 */
#define VENUS_QUEUE_AREA_BYTES  ((VENUS_QUEUES_OFF + VENUS_QUEUE_COUNT * VENUS_QUEUE_BYTES + 0xfffu) & ~0xfffu) /* 0x259000 */
#define VENUS_SFR_OFF           VENUS_QUEUE_AREA_BYTES                  /* 0x259000 (IOVA 0x25a59000) */
#define VENUS_SFR_BYTES         0x1000
#define VENUS_QDSS_OFF          (VENUS_SFR_OFF + VENUS_SFR_BYTES)       /* 0x25a000 */
#define VENUS_QDSS_BYTES        0x1000
#define VENUS_SHARED_BYTES      0x300000        /* ALIGN(0x259000 + 4K + 4K, 1M) = 3 MiB (Linux SHARED_QSIZE) */
#define VENUS_POOL_IOVA         (VENUS_IOVA + VENUS_SHARED_BYTES)       /* 0x25b00000 */

/* The one block must hold what the firmware is told it holds, with zero SFR/table collision. */
#if VENUS_TABLE_OFF != 0 || VENUS_SFR_OFF != 0x259000
#error "HFI layout must place table at 0x0 and SFR after the queues at 0x259000"
#endif
#if VENUS_SHARED_BYTES < (VENUS_QDSS_OFF + VENUS_QDSS_BYTES)
#error "the HFI shared block is smaller than table, queues, SFR and QDSS"
#endif
#if VENUS_POOL_IOVA != 0x25b00000ull
#error "M2's buffers are expected at 0x25b00000, right after the 3 MiB HFI block"
#endif

static volatile uint32_t *
shared32(uint32_t offset)
{
	return (volatile uint32_t *)(g_shared_kva + offset);
}

/*
 * The coherence of the HFI block, sys/vayu_dma_compat.h's way: the block is write-back RAM, and this side cleans
 * what the firmware is about to read and invalidates what it wrote, whole cache lines at a time -- never a
 * sub-line range, never a pmap attribute change. The layout is cut in lines so that a sync of one part never
 * reaches another part's bytes: the table (0xc0 bytes at 0x1000) is three 64-byte lines and the rings start at
 * 0x10c0, which is why queues_alloc() refuses a core whose data cache line is not 64 bytes.
 */
#define VENUS_DMA_LINE          64

static uint32_t
line_start(uint32_t offset)
{
	return offset & ~(uint32_t)(VENUS_DMA_LINE - 1);
}

/* F44_01_VENUS_NC_BARRIER_SYNC */
/* Overflow-safe 64B line end + pure dsb sy when Normal-NC handoff (zero dc cvac/civac clobber of adjacent indices) */
static bool
line_end(uint32_t offset, uint64_t bytes, uint64_t *end_out)
{
	uint64_t span = bytes == 0 ? 1ULL : bytes, raw_end, aligned_end;

	if (__builtin_add_overflow((uint64_t)offset, span, &raw_end) ||
	    __builtin_add_overflow(raw_end, (uint64_t)(VENUS_DMA_LINE - 1), &aligned_end)) {
		return false;
	}
	*end_out = aligned_end & ~(uint64_t)(VENUS_DMA_LINE - 1);
	return true;
}

/* [offset, offset + bytes) of this side's writes out to memory, before the firmware may read them */
static bool
shared_for_device(uint32_t offset, uint64_t bytes)
{
	uint64_t aligned_end = 0;
	uint32_t start;

	if (g_shared_kva == 0 || !line_end(offset, bytes, &aligned_end) || aligned_end > g_shared_bytes) {
		return false;
	}
	if (g_shared_is_nc) {
		__asm__ volatile ("dsb sy" : : : "memory");
		return true;
	}
	start = line_start(offset);
	return vayu_dma_sync_for_device(g_shared_kva + start, (vm_size_t)(aligned_end - start));
}

/* the firmware's bytes in [offset, offset + bytes) seen: this side wrote nothing of those lines since the last clean */
static bool
shared_for_cpu(uint32_t offset, uint64_t bytes)
{
	uint64_t aligned_end = 0;
	uint32_t start;

	if (g_shared_kva == 0 || !line_end(offset, bytes, &aligned_end) || aligned_end > g_shared_bytes) {
		return false;
	}
	if (g_shared_is_nc) {
		__asm__ volatile ("dsb sy" : : : "memory");
		return true;
	}
	start = line_start(offset);
	return vayu_dma_sync_for_cpu(g_shared_kva + start, (vm_size_t)(aligned_end - start));
}

/* the whole table: what either side publishes to the other on the queue headers */
static bool
table_for_device(void)
{
	return shared_for_device(VENUS_TABLE_OFF, VENUS_TABLE_BYTES);
}

static bool
table_for_cpu(void)
{
	return shared_for_cpu(VENUS_TABLE_OFF, VENUS_TABLE_BYTES);
}

static uint32_t
queue_header_off(unsigned index)
{
	return VENUS_TABLE_OFF + VENUS_QHDR_OFF + VENUS_QHDR_BYTES * index;
}

static uint32_t
queue_data_off(unsigned index)
{
	return VENUS_QUEUES_OFF + VENUS_QUEUE_BYTES * index;
}

/*
 * The one contiguous block: SFR (4 KB), the table (0xc0), the three rings.  It is A-K3's write-back DMA RAM
 * (vayu_dma_alloc() zeroes it and checks every page: the SMMU needs physical pages, and the firmware must never be
 * handed a page that is not below the end of RAM), and the firmware reads it only after shared_for_device().
 */
/*
 * The layout below is cut in this core's data cache line (vayu_usbnet.c's check): with a larger line, a clean of the
 * table's last line would carry a ring's first bytes with it, and with a larger writeback granule a neighbour's line
 * would go out over what the firmware put there. SM8150 is 64; anything else is not started.
 */
static bool
cache_line_ok(void)
{
	uint64_t ctr = __builtin_arm_rsr64("CTR_EL0");
	uint32_t dline = 4u << ((ctr >> 16) & 0xf), cwg = (uint32_t)((ctr >> 24) & 0xf);

	if (dline != VENUS_DMA_LINE || (cwg != 0 && (4u << cwg) > VENUS_DMA_LINE)) {
		say("vayu-venus: 1: FAILED: CTR_EL0 %#llx: a %u-byte cache line, writeback granule %u: the HFI block is cut "
		    "in %u-byte lines\n", ctr, dline, cwg ? 4u << cwg : 0u, VENUS_DMA_LINE);
		return false;
	}
	if ((VENUS_TABLE_BYTES % VENUS_DMA_LINE) != 0 || (VENUS_QUEUES_OFF % VENUS_DMA_LINE) != 0) {
		say("vayu-venus: 1: FAILED: the queue table does not end on a cache-line boundary\n");
		return false;
	}
	return true;
}

/* F44_01_VENUS_QUEUES_NC_AND_LAYOUT */
static bool
queues_alloc(void)
{
	volatile uint32_t *table;
	uint64_t pa = 0, nc_pa = 0, nc_sz = 0;

	if (!cache_line_ok()) {
		return false;
	}
	if (vayu_venus_nc_handoff_get(&nc_pa, &nc_sz)) {
		if (nc_pa == 0 || (nc_pa & 0x3fffULL) != 0 || nc_sz < VENUS_SHARED_BYTES) {
			say("vayu-venus: 1: FAILED: invalid Normal-NC handoff %#llx/%#llx\n",
			    (unsigned long long)nc_pa, (unsigned long long)nc_sz);
			return false;
		}
		if (g_shared_nc_kva == 0) {
			g_shared_nc_kva = ml_io_map_wcomb((vm_offset_t)nc_pa, VENUS_SHARED_BYTES);
			if (g_shared_nc_kva == 0) {
				say("vayu-venus: 1: FAILED: ml_io_map_wcomb(%#llx, %#x) returned 0\n",
				    (unsigned long long)nc_pa, VENUS_SHARED_BYTES);
				return false;
			}
		}
		g_shared_kva = g_shared_nc_kva;
		g_shared_pa = nc_pa;
		g_shared_bytes = VENUS_SHARED_BYTES;
		g_shared_is_nc = true;
		/* Zero via volatile 64-bit stores (never uses DC ZVA; safe on all NC mappings). */
		{
			volatile uint64_t *z = (volatile uint64_t *)g_shared_kva;
			size_t qwords = VENUS_SHARED_BYTES / sizeof(uint64_t);
			for (size_t i = 0; i < qwords; i++) {
				z[i] = 0;
			}
		}
		__asm__ volatile ("dsb sy" : : : "memory");
	} else {
		if (vayu_dma_alloc(VENUS_SHARED_BYTES, 0, 0, &g_shared_kva, &pa) != KERN_SUCCESS) {
			say("vayu-venus: 1: FAILED: no %u KB of contiguous memory for the HFI queues\n",
			    VENUS_SHARED_BYTES >> 10);
			g_shared_kva = 0;
			return false;
		}
		g_shared_pa = pa;
		g_shared_bytes = VENUS_SHARED_BYTES;
		g_shared_is_nc = false;
	}
	g_table_iova = (uint32_t)VENUS_IOVA + VENUS_TABLE_OFF;
	g_sfr_iova = (uint32_t)VENUS_IOVA + VENUS_SFR_OFF;

	/* the SFR: buf_size, then the firmware's text, hfi_cmds.h:243-246 */
	shared32(VENUS_SFR_OFF)[0] = VENUS_SFR_BYTES;

	table = shared32(VENUS_TABLE_OFF);
	vayu_hfi_table_init(table);

	for (unsigned i = 0; i < VENUS_QUEUE_COUNT; i++) {
		vayu_hfi_queue_header_init(shared32(queue_header_off(i)), i,
		    (uint32_t)VENUS_IOVA + queue_data_off(i));
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	/* Clean table (0x0), zeroed rings (0xc0..0x2580c0), and SFR (0x259000..0x25a000); pure dsb sy in NC mode. */
	if (!shared_for_device(0, VENUS_SFR_OFF + VENUS_SFR_BYTES)) {
		say("vayu-venus: 1: FAILED: the SFR and the queue table cannot be made visible to the firmware\n");
		if (!g_shared_is_nc) {
			vayu_dma_free(g_shared_kva, g_shared_bytes);
		}
		g_shared_kva = 0;
		g_shared_pa = 0;
		g_shared_bytes = 0;
		g_shared_is_nc = false;
		return false;
	}
	g_queues_ready = true;
	say("vayu-venus: 1: HFI queues: %u KB of contiguous memory, phys %#llx, IOVA %#llx, table %#x, SFR %#x, "
	    "%u rings of %u KB; %s\n", VENUS_SHARED_BYTES >> 10,
	    (unsigned long long)g_shared_pa, (unsigned long long)VENUS_IOVA, g_table_iova, g_sfr_iova,
	    VENUS_QUEUE_COUNT, VENUS_QUEUE_BYTES >> 10,
	    g_shared_is_nc ? "Normal-NC handoff (alias-free, dsb sy)" : "write-back, synced by hand");
	return true;
}

static void
queues_free(void)
{
	if (g_shared_kva != 0) {
		if (!g_shared_is_nc) {
			vayu_dma_free(g_shared_kva, g_shared_bytes);
		}
		g_shared_kva = 0;
	}
	g_shared_pa = 0;
	g_shared_bytes = 0;
	g_shared_is_nc = false;
	g_queues_ready = false;
}

/* ---- M2/M3's buffer pool, right after the HFI block in the same SMMU context ---------------------- */

/*
 * A pool buffer handed to the firmware or read back from it: the same two operations as the HFI block's, through
 * A-K3's helpers (whole lines only, with the barriers, sys/vayu_dma_compat.h).
 */
static void
cache_clean(vm_offset_t address, uint64_t bytes)
{
	if (!vayu_dma_sync_for_device(address, (vm_size_t)bytes)) {
		say("vayu-venus: 2: a buffer of %llu bytes is not whole cache lines: not handed to the firmware\n",
		    (unsigned long long)bytes);
	}
}

static void
cache_invalidate(vm_offset_t address, uint64_t bytes)
{
	if (!vayu_dma_sync_for_cpu(address, (vm_size_t)bytes)) {
		say("vayu-venus: 2: a buffer of %llu bytes is not whole cache lines: not read back\n",
		    (unsigned long long)bytes);
	}
}

/*
 * 64 MB first, then 48 and 32: a 1080p NV12 frame is 3 MB, and the firmware's own scratch and
 * persistent buffers (its answer to BUFFER_REQUIREMENTS) come out of the same block. If even
 * 32 MB is not contiguous the session stops with a line saying so; nothing else is touched.
 */
static bool
pool_alloc(void)
{
	static const uint64_t sizes[] = { 0x4000000, 0x3000000, 0x2000000 };

	if (g_pool_kva != 0) {
		return true;
	}
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		uint64_t pa = 0;

		if (vayu_dma_alloc((vm_size_t)sizes[i], 0, 0, &g_pool_kva, &pa) != KERN_SUCCESS) {
			g_pool_kva = 0;
			continue;
		}
		g_pool_pa = pa;
		g_pool_bytes = sizes[i];
		g_pool_used = 0;
		g_pool_iova = (uint32_t)VENUS_POOL_IOVA;
		/* N03_VENUS_VT_POOL */
		vayu_venus_pool_init(&g_vt_pool, (uint64_t)g_pool_kva, g_pool_iova, g_pool_bytes);
		/* vayu_dma_alloc() zeroed it through the cache: out to memory before the firmware may read it. */
		cache_clean(g_pool_kva, g_pool_bytes);
		say("vayu-venus: 2: buffer pool: %llu MB, phys %#llx, IOVA %#x (after the HFI block)\n",
		    (unsigned long long)(g_pool_bytes >> 20), (unsigned long long)g_pool_pa, g_pool_iova);
		return true;
	}
	say("vayu-venus: 2: FAILED: no 32..64 MB of contiguous memory for the encoder's buffers\n");
	return false;
}

static void
pool_reset(void)
{
	vayu_venus_pool_reset(&g_vt_pool);
	g_pool_used = 0;
}

static void
pool_free(void)
{
	if (g_pool_kva != 0) {
		vayu_dma_free(g_pool_kva, (vm_size_t)g_pool_bytes);
		g_pool_kva = 0;
	}
	g_pool_pa = 0;
	g_pool_bytes = 0;
	g_pool_used = 0;
	vayu_venus_pool_init(&g_vt_pool, 0, 0, 0);
}

/* A slice of the pool: IOVA for the firmware, the cached address for us. */
static bool
pool_take(uint32_t bytes, uint32_t alignment, uint32_t *iova, vm_offset_t *kva)
{
	uint32_t out_iova = 0;
	uint64_t out_kva = 0;

	if (g_pool_kva == 0 || bytes == 0) {
		return false;
	}
	if (!vayu_venus_pool_alloc(&g_vt_pool, bytes, alignment, &out_iova, &out_kva)) {
		say("vayu-venus: 2: the pool is full: %u bytes asked, %llu of %llu used\n", bytes,
		    (unsigned long long)g_vt_pool.used, (unsigned long long)g_vt_pool.capacity);
		return false;
	}
	g_pool_used = g_vt_pool.used;
	if (iova != NULL) {
		*iova = out_iova;
	}
	if (kva != NULL) {
		*kva = (vm_offset_t)out_kva;
	}
	return true;
}

/* ---- HFI packets ---------------------------------------------------------------------------------- */

/*
 * The wire format itself is sys/vayu_venus_hfi.h (builders, parsers, the queue headers), so the
 * bytes written here are the bytes tools/venus-hfi checks on the build machine.  The short names
 * below are only so this file reads like mainline's hfi code.
 */
#define HFI_CMD_SYS_INIT        VAYU_HFI_CMD_SYS_INIT
#define HFI_CMD_SYS_SET_PROPERTY VAYU_HFI_CMD_SYS_SET_PROPERTY
#define HFI_CMD_SYS_GET_PROPERTY VAYU_HFI_CMD_SYS_GET_PROPERTY
#define HFI_CMD_SYS_PING        VAYU_HFI_CMD_SYS_PING
#define HFI_MSG_SYS_INIT        VAYU_HFI_MSG_SYS_INIT
#define HFI_MSG_SYS_PROPERTY_INFO VAYU_HFI_MSG_SYS_PROPERTY_INFO
#define HFI_MSG_EVENT_NOTIFY    VAYU_HFI_MSG_EVENT_NOTIFY
#define HFI_MSG_SYS_PING_ACK    VAYU_HFI_MSG_SYS_PING_ACK
#define HFI_MSG_SYS_SESSION_INIT VAYU_HFI_MSG_SYS_SESSION_INIT
#define HFI_MSG_SESSION_LOAD_RESOURCES VAYU_HFI_MSG_SESSION_LOAD_RESOURCES
#define HFI_MSG_SESSION_START   VAYU_HFI_MSG_SESSION_START
#define HFI_MSG_SESSION_STOP    VAYU_HFI_MSG_SESSION_STOP
#define HFI_MSG_SESSION_FILL_BUFFER VAYU_HFI_MSG_SESSION_FILL_BUFFER
#define HFI_MSG_SESSION_PROPERTY_INFO VAYU_HFI_MSG_SESSION_PROPERTY_INFO
#define HFI_MSG_SESSION_RELEASE_RESOURCES VAYU_HFI_MSG_SESSION_RELEASE_RESOURCES
#define HFI_MSG_SESSION_END     VAYU_HFI_MSG_SESSION_END
#define HFI_VIDEO_ARCH_OX       VAYU_HFI_VIDEO_ARCH_OX
#define HFI_PROPERTY_SYS_DEBUG_CONFIG VAYU_HFI_PROPERTY_SYS_DEBUG_CONFIG
#define HFI_PROPERTY_SYS_CODEC_POWER_PLANE_CTRL VAYU_HFI_PROPERTY_SYS_CODEC_POWER_PLANE_CTRL
#define HFI_PROPERTY_SYS_IMAGE_VERSION VAYU_HFI_PROPERTY_SYS_IMAGE_VERSION
#define HFI_DEBUG_MODE_QUEUE    VAYU_HFI_DEBUG_MODE_QUEUE
#define HFI_EVENT_SYS_ERROR     VAYU_HFI_EVENT_SYS_ERROR
#define HFI_PING_COOKIE         0xbeef

static uint8_t g_packet[16384] __attribute__((aligned(8)));

static void
hfi_doorbell(void)
{
	wr(venus_va + CPU_IC_BASE + CPU_IC_SOFTINT, CPU_IC_SOFTINT_H2A);
}

static void
hfi_irq_ack(void)
{
	uint32_t status;

	wr(venus_va + CPU_CS_BASE + CPU_CS_A2HSOFTINTCLR, 1);
	status = rd(venus_va + WRAPPER_BASE + WRAPPER_INTR_STATUS);
	wr(venus_va + WRAPPER_BASE + WRAPPER_INTR_CLEAR, status);
}

static bool
hfi_write(const void *packet, uint32_t size, bool sync)
{
	const uint32_t *src = packet;
	volatile uint32_t *qhdr = shared32(queue_header_off(0));
	uint32_t base = queue_data_off(0), dwords = size >> 2;
	uint32_t rd_idx, wr_idx, qsize, empty, first;

	if (!g_queues_ready || size < 8 || (size & 3) != 0 || dwords > VAYU_HFI_PACKET_MAX / 4) {
		say("vayu-venus: 1: HFI: a packet of %u bytes is not sent\n", size);
		return false;
	}
	/*
	 * The firmware's read index first (it is the only field of this header that this side did not write), and this
	 * side's own fields are written back below: nothing is pending in that line, because every write to it is
	 * cleaned before this function returns.
	 */
	if (!table_for_cpu()) {
		say("vayu-venus: 1: HFI: the queue table cannot be read back from memory\n");
		return false;
	}
	/* N03_VENUS_VT_QHDR_CMD */
	if (g_vt_mode != 0) {
		uint32_t qhdr_snap[14];

		for (unsigned i = 0; i < 14; i++) {
			qhdr_snap[i] = qhdr[i];
		}
		if (!vayu_hfi_qhdr_sane(qhdr_snap, VAYU_HFI_QUEUE_CMD,
		    (uint32_t)VENUS_IOVA + queue_data_off(VAYU_HFI_QUEUE_CMD),
		    VAYU_HFI_QUEUE_BYTES / 4u)) {
			say("vayu-venus: vt: CMD qhdr failed coherency sanity check\n");
			return false;
		}
	}
	rd_idx = qhdr[12];
	wr_idx = qhdr[13];
	qsize = qhdr[3];
	if (!vayu_hfi_ring_index_ok(qsize, rd_idx) || !vayu_hfi_ring_index_ok(qsize, wr_idx)) {
		say("vayu-venus: 1: HFI: the command queue's indices are bad (read %u, write %u, size %u)\n",
		    rd_idx, wr_idx, qsize);
		return false;
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	empty = vayu_hfi_ring_free(qsize, rd_idx, wr_idx);
	if (empty <= dwords) {
		qhdr[9] = 1;                    /* tx_req: it is full */
		if (!table_for_device()) {
			say("vayu-venus: 1: HFI: the queue table cannot be made visible to the firmware\n");
		}
		say("vayu-venus: 1: HFI: the command queue is full (%u free, %u wanted)\n", empty, dwords);
		return false;
	}
	qhdr[9] = 0;
	first = qsize - wr_idx;
	if (first > dwords) {
		first = dwords;
	}
	for (uint32_t i = 0; i < first; i++) {
		*(volatile uint32_t *)(g_shared_kva + base + ((wr_idx + i) << 2)) = src[i];
	}
	for (uint32_t i = first; i < dwords; i++) {
		*(volatile uint32_t *)(g_shared_kva + base + ((i - first) << 2)) = src[i];
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	/* the packet's dwords out to memory before the index that publishes them */
	if (!shared_for_device(base + (wr_idx << 2), (uint64_t)first << 2) ||
	    (dwords > first && !shared_for_device(base, (uint64_t)(dwords - first) << 2))) {
		say("vayu-venus: 1: HFI: the packet cannot be made visible to the firmware\n");
		return false;
	}
	qhdr[13] = vayu_hfi_ring_advance(qsize, wr_idx, dwords);
	if (sync) {
		shared32(queue_header_off(1))[8] = 1;   /* the message queue's rx_req */
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	if (!table_for_device()) {
		say("vayu-venus: 1: HFI: the queue table cannot be made visible to the firmware\n");
		return false;
	}
	hfi_doorbell();
	return true;
}

/* One packet out of the message queue; 0: none. */
static uint32_t
hfi_read(void *packet, uint32_t max)
{
	volatile uint32_t *qhdr = shared32(queue_header_off(1));
	uint32_t base = queue_data_off(1);
	uint32_t *to = packet;
	uint32_t rd_idx, wr_idx, qsize, dwords, first;
	bool bell;

	if (!g_queues_ready) {
		return 0;
	}
	/* what the firmware published in the table since the last clean of ours (see hfi_write()) */
	if (!table_for_cpu()) {
		say("vayu-venus: 1: HFI: the queue table cannot be read back from memory\n");
		return 0;
	}
	/* N03_VENUS_VT_QHDR_MSG */
	if (g_vt_mode != 0) {
		uint32_t qhdr_snap[14];

		for (unsigned i = 0; i < 14; i++) {
			qhdr_snap[i] = qhdr[i];
		}
		if (!vayu_hfi_qhdr_sane(qhdr_snap, VAYU_HFI_QUEUE_MSG,
		    (uint32_t)VENUS_IOVA + queue_data_off(VAYU_HFI_QUEUE_MSG),
		    VAYU_HFI_QUEUE_BYTES / 4u)) {
			say("vayu-venus: vt: MSG qhdr failed coherency sanity check\n");
			return 0;
		}
	}
	rd_idx = qhdr[12];
	wr_idx = qhdr[13];
	qsize = qhdr[3];
	if (rd_idx == wr_idx || qsize == 0) {
		return 0;
	}
	if (!vayu_hfi_ring_index_ok(qsize, rd_idx) || !vayu_hfi_ring_index_ok(qsize, wr_idx)) {
		say("vayu-venus: 1: HFI: the message queue's indices are bad (read %u, write %u, size %u)\n",
		    rd_idx, wr_idx, qsize);
		return 0;
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	/* the size word, then the packet it announces: the firmware's bytes, whole lines (nothing of them is ours) */
	if (!shared_for_cpu(base + (rd_idx << 2), 4)) {
		say("vayu-venus: 1: HFI: the message queue cannot be read back from memory\n");
		return 0;
	}
	dwords = *(volatile uint32_t *)(g_shared_kva + base + (rd_idx << 2)) >> 2;
	if (dwords < 2 || dwords > VAYU_HFI_MESSAGE_MAX / 4 || dwords > max / 4) {
		say("vayu-venus: 1: HFI: a bad message (dwords %u, read %u, size %u): the queue is dropped\n",
		    dwords, rd_idx, qsize);
		qhdr[12] = wr_idx;
		(void)table_for_device();
		return 0;
	}
	first = qsize - rd_idx;
	if (first > dwords) {
		first = dwords;
	}
	if (!shared_for_cpu(base + (rd_idx << 2), (uint64_t)first << 2) ||
	    (dwords > first && !shared_for_cpu(base, (uint64_t)(dwords - first) << 2))) {
		say("vayu-venus: 1: HFI: the message cannot be read back from memory\n");
		return 0;
	}
	for (uint32_t i = 0; i < first; i++) {
		to[i] = *(volatile uint32_t *)(g_shared_kva + base + ((rd_idx + i) << 2));
	}
	for (uint32_t i = first; i < dwords; i++) {
		to[i] = *(volatile uint32_t *)(g_shared_kva + base + ((i - first) << 2));
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	qhdr[12] = vayu_hfi_ring_advance(qsize, rd_idx, dwords);
	/* The firmware is asked for another interrupt only when the queue is empty (hfi_venus.c:288-303). */
	qhdr[8] = qhdr[12] == qhdr[13] ? 1u : 0u;
	bell = qhdr[9] != 0;            /* the firmware asked for the queue to be read */
	if (bell) {
		qhdr[9] = 0;
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	/* the indices and the request out to memory first, then the bell that tells it to look */
	if (!table_for_device()) {
		say("vayu-venus: 1: HFI: the queue table cannot be made visible to the firmware\n");
		return 0;
	}
	if (bell) {
		hfi_doorbell();
	}
	return dwords << 2;
}

static void
printable(char *to, size_t size, const uint8_t *from, uint32_t length)
{
	uint32_t i;

	if (length >= size) {
		length = (uint32_t)size - 1;
	}
	for (i = 0; i < length; i++) {
		uint8_t c = from[i];

		to[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
	}
	to[i] = 0;
}

/* The SFR, if the firmware left text there (hfi_venus.c:1034-1052). */
/* F43_02_VENUS_SFR_CACHE_ORDER */
static void
show_sfr(void)
{
	volatile uint32_t *sfr;
	uint32_t size;
	char text[200];

	if (!shared_for_cpu(VENUS_SFR_OFF, VENUS_SFR_BYTES)) {
		return;
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	sfr = shared32(VENUS_SFR_OFF);
	size = sfr[0];
	if (size < 8 || size > VENUS_SFR_BYTES) {
		return;
	}
	printable(text, sizeof(text), (const uint8_t *)(g_shared_kva + VENUS_SFR_OFF + 4), size - 4);
	say("vayu-venus: 1: SFR: \"%s\"\n", text);
}

/* F47_01_DBGQ_AND_TIMEOUT_DIAG: drain HFI debug queue (queue 2) + full HW/queue/NoC timeout dump */
static uint32_t
hfi_read_dbg(void *packet, uint32_t max)
{
	volatile uint32_t *qhdr;
	uint32_t base = queue_data_off(VAYU_HFI_QUEUE_DBG);
	uint32_t *to = packet;
	uint32_t rd_idx, wr_idx, qsize, dwords, first;

	if (!g_queues_ready || !table_for_cpu()) {
		return 0u;
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	qhdr = shared32(queue_header_off(VAYU_HFI_QUEUE_DBG));
	rd_idx = qhdr[12];
	wr_idx = qhdr[13];
	qsize = qhdr[3];
	if (rd_idx == wr_idx || qsize == 0u ||
	    !vayu_hfi_ring_index_ok(qsize, rd_idx) || !vayu_hfi_ring_index_ok(qsize, wr_idx)) {
		return 0u;
	}
	if (!shared_for_cpu(base + (rd_idx << 2), sizeof(uint32_t))) {
		return 0u;
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	dwords = shared32(base + (rd_idx << 2))[0] >> 2;
	if (dwords < 2u || dwords > VAYU_HFI_MESSAGE_MAX / 4u || dwords > max / 4u) {
		qhdr[12] = wr_idx;
		(void)table_for_device();
		return 0u;
	}
	first = qsize - rd_idx;
	if (first > dwords) {
		first = dwords;
	}
	if (!shared_for_cpu(base + (rd_idx << 2), (uint64_t)first << 2) ||
	    (dwords > first && !shared_for_cpu(base, (uint64_t)(dwords - first) << 2))) {
		return 0u;
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	for (uint32_t i = 0u; i < first; i++) {
		to[i] = shared32(base + ((rd_idx + i) << 2))[0];
	}
	for (uint32_t i = first; i < dwords; i++) {
		to[i] = shared32(base + ((i - first) << 2))[0];
	}
	__asm__ volatile ("dmb sy" : : : "memory");
	qhdr[12] = vayu_hfi_ring_advance(qsize, rd_idx, dwords);
	__asm__ volatile ("dmb sy" : : : "memory");
	(void)table_for_device();
	return dwords << 2;
}

static uint32_t
hfi_drain_dbgq(void)
{
	static uint32_t dbg_pkt[256];
	uint32_t count = 0u, size;

	while (count < 16u && (size = hfi_read_dbg(dbg_pkt, sizeof(dbg_pkt))) != 0u) {
		struct vayu_hfi_f47_debug_msg dm;

		count++;
		if (vayu_hfi_f47_parse_debug_msg(dbg_pkt, size, &dm)) {
			char text[200];

			printable(text, sizeof(text),
			    ((const uint8_t *)dbg_pkt) + dm.text_offset, dm.text_len);
			say("vayu-venus: 2: FW_DBG[%u] type=%#x: \"%s\"\n", count, dm.msg_type, text);
		} else if (size >= 8u) {
			say("vayu-venus: 2: FW_DBG[%u] hdr=%#x size=%u\n", count, dbg_pkt[1], size);
		}
	}
	return count;
}

static struct vayu_hfi_f47_frame_tracker g_f47_tr;

static void
venus_f47_dump_timeout_diag(const char *stage, uint32_t sid)
{
	struct vayu_hfi_f47_timeout_snap s;
	uint32_t dbg_n, cause;

	memset(&s, 0, sizeof(s));
	dbg_n = hfi_drain_dbgq();
	show_sfr();
	if (g_queues_ready && table_for_cpu()) {
		volatile uint32_t *q0 = shared32(queue_header_off(VAYU_HFI_QUEUE_CMD));
		volatile uint32_t *q1 = shared32(queue_header_off(VAYU_HFI_QUEUE_MSG));
		volatile uint32_t *q2 = shared32(queue_header_off(VAYU_HFI_QUEUE_DBG));

		s.cmdq_rd = q0[12];
		s.cmdq_wr = q0[13];
		s.msgq_rd = q1[12];
		s.msgq_wr = q1[13];
		s.dbgq_rd = q2[12];
		s.dbgq_wr = q2[13];
	}
	if (videoc_va != 0) {
		s.gdscr_mvsc = rd(videoc_va + 0x814);
		s.gdscr_mvs0 = rd(videoc_va + 0x874);
	}
	if (venus_va != 0) {
		uint32_t gdscr_mvs1 = videoc_va != 0 ? rd(videoc_va + 0x8b4) : 0u;

		s.ctrl_status = rd(venus_va + CPU_CS_BASE + CPU_CS_SCIACMDARG0);
		s.cpu_status = rd(venus_va + WRAPPER_BASE + WRAPPER_CPU_STATUS);
		s.intr_status = rd(venus_va + WRAPPER_BASE + WRAPPER_INTR_STATUS);
		s.mmcc0_status = rd(venus_va + WRAPPER_BASE + WRAPPER_VCODEC0_STATUS);
		s.mmcc0_ctrl = rd(venus_va + WRAPPER_BASE + WRAPPER_VCODEC0_CTRL);
		/* Only probe Video NoC registers when their owning GDSC reports PWR_ON (bit 31) to avoid SError! */
		if ((s.gdscr_mvs0 & 0x80000000u) != 0u) {
			s.vcodec0_noc_vld = rd(venus_va + VAYU_HFI_F47_VCODEC0_NOC_BASE +
			    VAYU_HFI_F47_NOC_ERRVLD_LOW);
		}
		if ((gdscr_mvs1 & 0x80000000u) != 0u) {
			s.cvp_noc_vld = rd(venus_va + VAYU_HFI_F47_CVP_NOC_BASE +
			    VAYU_HFI_F47_NOC_ERRVLD_LOW);
		}
	}
	s.ebd_seen = g_f47_tr.ebd_seen;
	s.ebd_error = g_f47_tr.ebd_error;
	cause = vayu_hfi_f47_classify_timeout(&s);
	say("vayu-venus: 2: F47 TIMEOUT_DIAG[%s] sid=%#x cause=%s cmdq=%u/%u msgq=%u/%u dbgq=%u/%u "
	    "dbg_drained=%u ctrl=%#x cpu=%#x intr=%#x mvsc=%#x mvs0=%#x mmcc0=%#x/%#x "
	    "noc0=%#x noc_cvp=%#x rx=%u drop=%u last_hdr=%#x ebd=%u/%#x\n",
	    stage, sid, vayu_hfi_f47_timeout_cause_name(cause),
	    s.cmdq_rd, s.cmdq_wr, s.msgq_rd, s.msgq_wr, s.dbgq_rd, s.dbgq_wr, dbg_n,
	    s.ctrl_status, s.cpu_status, s.intr_status, s.gdscr_mvsc, s.gdscr_mvs0,
	    s.mmcc0_status, s.mmcc0_ctrl, s.vcodec0_noc_vld, s.cvp_noc_vld,
	    g_f47_tr.rx_packets, g_f47_tr.dropped_packets, g_f47_tr.last_msg_hdr,
	    s.ebd_seen ? 1u : 0u, s.ebd_error);
	if (venus_va != 0 && s.vcodec0_noc_vld != 0u && s.vcodec0_noc_vld != 0xffffffffu) {
		say("vayu-venus: 2: F47 VCODEC0_NOC errlog0=%#x/%#x errlog1=%#x/%#x errlog2=%#x/%#x\n",
		    rd(venus_va + VAYU_HFI_F47_VCODEC0_NOC_BASE + VAYU_HFI_F47_NOC_ERRLOG0_LOW),
		    rd(venus_va + VAYU_HFI_F47_VCODEC0_NOC_BASE + VAYU_HFI_F47_NOC_ERRLOG0_HIGH),
		    rd(venus_va + VAYU_HFI_F47_VCODEC0_NOC_BASE + VAYU_HFI_F47_NOC_ERRLOG1_LOW),
		    rd(venus_va + VAYU_HFI_F47_VCODEC0_NOC_BASE + VAYU_HFI_F47_NOC_ERRLOG1_HIGH),
		    rd(venus_va + VAYU_HFI_F47_VCODEC0_NOC_BASE + VAYU_HFI_F47_NOC_ERRLOG2_LOW),
		    rd(venus_va + VAYU_HFI_F47_VCODEC0_NOC_BASE + VAYU_HFI_F47_NOC_ERRLOG2_HIGH));
	}
}

static bool
hfi_exchange(void)
{
	uint32_t *packet = (uint32_t *)g_packet;
	uint32_t words = sizeof(g_packet) / sizeof(uint32_t);
	uint32_t size;
	bool init_done = false, init_ok = false, version_seen = false, ping_seen = false, fatal = false;
	unsigned packets = 0;

	/* F46_08_VENUS_M2_NO_SYS_PING: IR.1.2 firmware rejects 0x00210002 with EVENT_NOTIFY 0x2/0x1004 */
	say("vayu-venus: 1: HFI: SYS_INIT, debug %#x, power plane on, image version%s; %u ms\n",
	    g_debug, g_vpu5_m2 ? " (vpu5: no SYS_PING)" : ", ping 0xbeef", g_wait_ms);
	if ((size = vayu_hfi_sys_init(packet, words)) == 0 || !hfi_write(packet, size, true) ||
	    (size = vayu_hfi_sys_debug_config(packet, words, g_debug)) == 0 || !hfi_write(packet, size, false) ||
	    (size = vayu_hfi_sys_codec_power_plane(packet, words, 1)) == 0 || !hfi_write(packet, size, false) ||
	    (size = vayu_hfi_sys_get_image_version(packet, words)) == 0 || !hfi_write(packet, size, true) ||
	    (g_vpu5_m2 == 0u &&
	    ((size = vayu_hfi_sys_ping(packet, words, HFI_PING_COOKIE)) == 0 || !hfi_write(packet, size, true)))) {
		say("vayu-venus: 1: FAILED: a command did not fit the queue\n");
		return false;
	}
	for (uint32_t ms = 0; ms < g_wait_ms; ms++) {
		while ((size = hfi_read(g_packet, sizeof(g_packet))) != 0 && packets < 64) {
			uint32_t *p = (uint32_t *)g_packet;
			uint32_t type = 0;

			packets++;
			hfi_irq_ack();
			if (!vayu_hfi_message(p, size, &type)) {
				say("vayu-venus: 1: HFI: a message whose size word does not match (%u bytes, first word %#x)\n",
				    size, p[0]);
				continue;
			}
			switch (type) {
			case HFI_MSG_SYS_INIT: {
				uint32_t error = ~0u, properties = 0;

				init_done = true;
				if (vayu_hfi_sys_init_done(p, size, &error, &properties)) {
					say("vayu-venus: 1: HFI: SYS_INIT done: error %u, %u properties, %u bytes\n",
					    error, properties, size);
					init_ok = error == 0 && properties != 0;
					for (uint32_t i = 0; i < properties && 4 + i < size / 4 && i < 8; i++) {
						say("vayu-venus: 1: HFI: SYS_INIT property word %u: %#x\n", i, p[4 + i]);
					}
				} else {
					say("vayu-venus: 1: HFI: SYS_INIT done, %u bytes (short)\n", size);
				}
				break;
			}
			case HFI_MSG_SYS_PROPERTY_INFO: {
				const uint8_t *text = NULL;
				uint32_t length = 0;

				say("vayu-venus: 1: HFI: property info: %u propert%s, property %#x\n",
				    p[2], p[2] == 1 ? "y" : "ies", size >= 16 ? p[3] : 0);
				if (vayu_hfi_image_version(p, size, &text, &length)) {
					char text_out[160];
					uint32_t show = length;

					/* The firmware's string is NUL-padded to 128 bytes: stop at the first NUL. */
					for (uint32_t i = 0; i < length; i++) {
						if (text[i] == 0) {
							show = i;
							break;
						}
					}
					printable(text_out, sizeof(text_out), text, show);
					/* N03_VENUS_VT_FWVER */
					strlcpy(g_vt_fw_version, text_out, sizeof(g_vt_fw_version));
					say("vayu-venus: 1: HFI: FIRMWARE VERSION: \"%s\"\n", text_out);
					version_seen = true;
				}
				break;
			}
			case HFI_MSG_SYS_PING_ACK:
				if (size >= 12) {
					say("vayu-venus: 1: HFI: ping ack: cookie %#x%s\n", p[2],
					    vayu_hfi_ping_ack(p, size, HFI_PING_COOKIE) ? "" : " (NOT OURS)");
					ping_seen = vayu_hfi_ping_ack(p, size, HFI_PING_COOKIE);
				}
				break;
			case HFI_MSG_EVENT_NOTIFY: {
				uint32_t session = 0, event = 0, data0 = 0, data1 = 0;

				if (vayu_hfi_event(p, size, &session, &event, &data0, &data1)) {
					if (size >= 24) {
						say("vayu-venus: 1: HFI: EVENT_NOTIFY: session %#x, event %#x, data %#x/%#x\n",
						    session, event, data0, data1);
					} else {
						say("vayu-venus: 1: HFI: EVENT_NOTIFY: session %#x, event %#x, %u bytes\n",
						    session, event, size);
					}
					if (event == HFI_EVENT_SYS_ERROR) {
						fatal = true;
						show_sfr();
					}
				}
				break;
			}
			default:
				say("vayu-venus: 1: HFI: a message of type %#x, %u bytes (not handled)\n", type, size);
				break;
			}
		}
		if (init_done && (version_seen || ping_seen) && packets >= 2) {
			break;
		}
		if (fatal) {
			break;
		}
		IOSleep(1);
	}
	say("vayu-venus: 1: HFI: %u packets; SYS_INIT %s, version %s, ping %s\n", packets,
	    init_done ? (init_ok ? "OK" : "REFUSED") : "NOT SEEN", version_seen ? "SEEN" : "not seen",
	    ping_seen ? "OK" : "not seen");
	if (fatal) {
		say("vayu-venus: 1: FAILED: the firmware says SYS_ERROR\n");
		return false;
	}
	if (!init_done || !init_ok) {
		say("vayu-venus: 1: FAILED: no good SYS_INIT from the firmware\n");
		return false;
	}
	if (!version_seen) {
		say("vayu-venus: 1: the firmware did not give its version string\n");
	}
	return true;
}

/* ---- M2/M3: one session, one NV12 frame, the bitstream -------------------------------------------- */

/*
 * The session id is ours: mainline hashes the instance pointer (hash32_ptr), the firmware only
 * echoes it back. A fixed non-zero value is enough here and makes the log readable.
 */
/* F46_08_VENUS_M2_STATE */
#define HFI_SESSION_ID          0x5e551001u
#define VENUS_INPUT_MAX         8u
#define VENUS_OUTPUT_MAX        8u
/* F47_01_INTERNAL_MAX_6: 5 scratch/persist + optional type 9 RECON slot */
#define VENUS_INTERNAL_MAX      6u
#define VENUS_INTERNAL_COUNT_MAX 8u

struct venus_buffer {
	uint32_t iova;
	vm_offset_t kva;
	uint32_t bytes;
	uint32_t type;
};

struct venus_internal_set {
	uint32_t type;
	uint32_t count;
	struct venus_buffer buffer[VENUS_INTERNAL_COUNT_MAX];
};

static uint32_t g_vpu5_m2 = 1u;         /* vayu_venus_vpu5_m2=1: official vayu-r-oss VPU5 M2 HFI (=0 legacy A/B) */
static struct vayu_hfi_vpu5_diag g_hfi_diag;
static struct vayu_venus_vpu5_nv12_geom g_nv12_geom;
static uint32_t g_session = HFI_SESSION_ID;
static uint32_t g_session_frames;
static bool g_session_open, g_session_started, g_hfi_fatal;
static struct venus_buffer g_input[VENUS_INPUT_MAX], g_output[VENUS_OUTPUT_MAX];
static struct venus_buffer g_vt_stage;
static uint32_t g_input_n, g_output_n;
static struct venus_internal_set g_internal[VENUS_INTERNAL_MAX];
static uint32_t g_internal_n;

/*
 * Read the message queue until a packet of `want' arrives or timeout_ms passes. Everything else
 * is logged and dropped; an EVENT_NOTIFY that says SYS_ERROR or SESSION_ERROR stops the wait.
 * The firmware's interrupt stays masked in the wrapper: this is the polling path of M2.
 */
static bool
hfi_wait(uint32_t want, uint32_t timeout_ms, uint32_t *got_size)
{
	for (uint32_t ms = 0; ms < timeout_ms; ms++) {
		uint32_t size;

		while ((size = hfi_read(g_packet, sizeof(g_packet))) != 0) {
			uint32_t *p = (uint32_t *)g_packet;
			uint32_t type = 0;

			hfi_irq_ack();
			if (!vayu_hfi_message(p, size, &type)) {
				say("vayu-venus: 2: HFI: a message whose size word does not match (%u bytes, first word %#x)\n",
				    size, p[0]);
				continue;
			}
			if (type == HFI_MSG_EVENT_NOTIFY) {
				uint32_t session = 0, event = 0, data0 = 0, data1 = 0;

				/* N03_VENUS_VT_EVENT_EXT */
				{
					struct vayu_hfi_event_info ev;

					if (vayu_hfi_parse_event_notify(p, size, &ev) && ev.is_port_settings_changed) {
						g_vt_port_recfg = true;
						if (ev.has_frame_size) {
							g_vt_recfg_w = ev.frame_width;
							g_vt_recfg_h = ev.frame_height;
						}
					}
				}
				/* F46_08_VENUS_M2_WAIT_DIAG */
				if (vayu_hfi_event(p, size, &session, &event, &data0, &data1)) {
					say("vayu-venus: 2: HFI: EVENT_NOTIFY(%s=%#x) msg_hdr=%#x size=%u session=%#x "
					    "err=%#x(%s) data2=%#x stage=%s\n",
					    vayu_hfi_vpu5_event_name(event), event, type, size, session,
					    data0, vayu_hfi_vpu5_err_name(data0), data1,
					    vayu_hfi_vpu5_stage_name(g_hfi_diag.stage));
					if (vayu_hfi_vpu5_record_event(&g_hfi_diag, size, session, event, data0, data1)) {
						g_hfi_fatal = true;
						show_sfr();
					}
				}
				continue;
			}
			/* F47_01_HFI_WAIT_EBD_AND_RX_TRACK */
			if (type == VAYU_HFI_MSG_SESSION_EMPTY_BUFFER) {
				struct vayu_hfi_f47_ebd_info ebd;

				if (vayu_hfi_f47_parse_ebd(p, size, &ebd)) {
					bool ebd_err = vayu_hfi_f47_tracker_on_ebd(&g_f47_tr, &ebd);

					say("vayu-venus: 2: HFI: EMPTY_BUFFER done: session %#x, err %#x(%s), "
					    "filled %u, tag %u, buffer %#x\n",
					    ebd.session_id, ebd.error_type,
					    vayu_hfi_vpu5_err_name(ebd.error_type),
					    ebd.filled_len, ebd.input_tag, ebd.packet_buffer);
					if (ebd_err) {
						vayu_hfi_vpu5_record_msg_error(&g_hfi_diag, g_hfi_diag.stage,
						    type, size, ebd.session_id, ebd.error_type);
						return false;
					}
				}
				continue;
			}
			g_f47_tr.rx_packets++;
			g_f47_tr.last_msg_hdr = type;
			if (type == want) {
				if (got_size != NULL) {
					*got_size = size;
				}
				return true;
			}
			g_f47_tr.dropped_packets++;
			say("vayu-venus: 2: HFI: while waiting for %#x: message %#x, %u bytes w2=%#x w3=%#x (dropped)\n",
			    want, type, size, size >= 12u ? p[2] : 0u, size >= 16u ? p[3] : 0u);
		}
		if (g_hfi_fatal) {
			return false;
		}
		IOSleep(1);
	}
	return false;
}

/* One command into the queue; `sync' asks the firmware for a prompt message (hfi_write()). */
static bool
hfi_command(const char *name, uint32_t size, bool sync)
{
	if (size == 0) {
		say("vayu-venus: 2: FAILED: %s: the packet does not fit\n", name);
		return false;
	}
	if (!hfi_write(g_packet, size, sync)) {
		say("vayu-venus: 2: FAILED: %s: the command queue refused the packet\n", name);
		return false;
	}
	return true;
}

/* A property is fire-and-forget in HFI: nothing answers it, the next message is the proof. */
static bool
hfi_property(const char *name, uint32_t property, uint32_t size)
{
	if (size == 0) {
		say("vayu-venus: 2: FAILED: SET_PROPERTY %s (%#x): the packet does not fit\n", name, property);
		return false;
	}
	if (!hfi_write(g_packet, size, false)) {
		say("vayu-venus: 2: FAILED: SET_PROPERTY %s (%#x): the command queue refused it\n", name, property);
		return false;
	}
	say("vayu-venus: 2: HFI: SET_PROPERTY %s (%#x): %u bytes\n", name, property, size);
	return true;
}

/* F46_08_VENUS_M2_SESSION_OPEN_AND_PROPS */
static bool
venus_session_open(void)
{
	uint32_t size, session = 0, error = ~0u, properties = 0;

	vayu_hfi_vpu5_diag_reset(&g_hfi_diag, VAYU_HFI_STAGE_SESSION_INIT);
	g_hfi_fatal = false;
	say("vayu-venus: 2: M2: SESSION_INIT: domain ENC, codec %s (%#x), session %#x (vpu5_m2=%u)\n",
	    g_codec == VAYU_HFI_CODEC_HEVC ? "HEVC" : "H.264", g_codec, g_session, g_vpu5_m2);
	size = vayu_hfi_vpu5_session_init((uint32_t *)g_packet, sizeof(g_packet) / 4u, g_session,
	    VAYU_HFI_VPU5_DOMAIN_ENC, g_codec);
	if (!hfi_command("SESSION_INIT", size, true) ||
	    !hfi_wait(HFI_MSG_SYS_SESSION_INIT, g_wait_ms, &size)) {
		say("vayu-venus: 2: FAILED: SESSION_INIT in %u ms (stage=%s msg_hdr=%#x err=%#x(%s))\n",
		    g_wait_ms, vayu_hfi_vpu5_stage_name(g_hfi_diag.stage), g_hfi_diag.msg_hdr,
		    g_hfi_diag.error_type, vayu_hfi_vpu5_err_name(g_hfi_diag.error_type));
		return false;
	}
	if (!vayu_hfi_session_init_done((uint32_t *)g_packet, size, &session, &error, &properties)) {
		say("vayu-venus: 2: FAILED: SESSION_INIT done, %u bytes, malformed (msg_hdr=%#x)\n",
		    size, ((const uint32_t *)g_packet)[1]);
		return false;
	}
	say("vayu-venus: 2: HFI: SESSION_INIT done: session %#x, error %#x(%s), %u properties, %u bytes\n",
	    session, error, vayu_hfi_vpu5_err_name(error), properties, size);
	if (error != 0u) {
		vayu_hfi_vpu5_record_msg_error(&g_hfi_diag, VAYU_HFI_STAGE_SESSION_INIT,
		    HFI_MSG_SYS_SESSION_INIT, size, session, error);
		say("vayu-venus: 2: FAILED: the firmware refused SESSION_INIT (err=%#x %s)\n",
		    error, vayu_hfi_vpu5_err_name(error));
		return false;
	}
	if (session != g_session) {
		say("vayu-venus: 2: FAILED: the firmware answered session %#x, not ours %#x\n", session, g_session);
		return false;
	}
	g_session_open = true;
	return true;
}

static bool
venus_session_properties(void)
{
	uint32_t packet_words = sizeof(g_packet) / 4u;
	uint32_t pframes = g_fps > 1u ? g_fps - 1u : 29u;

	g_hfi_diag.stage = VAYU_HFI_STAGE_SET_PROPERTIES;
	if (g_vpu5_m2 == 0u) {
		const uint32_t stride[6] = { VAYU_HFI_BUFFER_INPUT, 2, g_width, g_height, g_width, g_height / 2 };
		uint32_t max_bitrate = g_bitrate > 0x7fffffffu / 2 ? g_bitrate : g_bitrate * 2;
		if (!hfi_property("plane actual info (stride)", VAYU_HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_INFO,
		    vayu_hfi_session_property((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_INFO, stride, 6)) ||
		    !hfi_property("FRAME_SIZE input", VAYU_HFI_PROPERTY_PARAM_FRAME_SIZE,
		    vayu_hfi_session_frame_size((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_BUFFER_INPUT, g_width, g_height)) ||
		    !hfi_property("FRAME_SIZE output", VAYU_HFI_PROPERTY_PARAM_FRAME_SIZE,
		    vayu_hfi_session_frame_size((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_BUFFER_OUTPUT, g_width, g_height)) ||
		    !hfi_property("color format NV12", VAYU_HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT,
		    vayu_hfi_session_color_format((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_BUFFER_INPUT, VAYU_HFI_COLOR_FORMAT_NV12)) ||
		    !hfi_property("work mode 2", VAYU_HFI_PROPERTY_PARAM_WORK_MODE,
		    vayu_hfi_session_scalar((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_PROPERTY_PARAM_WORK_MODE, VAYU_HFI_WORK_MODE_2)) ||
		    !hfi_property("frame rate", VAYU_HFI_PROPERTY_CONFIG_FRAME_RATE,
		    vayu_hfi_session_frame_rate((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_BUFFER_OUTPUT, g_fps))) {
			return false;
		}
		if (g_codec == VAYU_HFI_CODEC_HEVC &&
		    !hfi_property("profile/level", VAYU_HFI_PROPERTY_PARAM_PROFILE_LEVEL_CURRENT,
		    vayu_hfi_session_profile_level((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_HEVC_PROFILE_MAIN, VAYU_HFI_HEVC_LEVEL_51))) {
			return false;
		}
		return hfi_property("rate control VBR_CFR", VAYU_HFI_PROPERTY_PARAM_VENC_RATE_CONTROL,
		           vayu_hfi_session_scalar((uint32_t *)g_packet, packet_words, g_session,
		           VAYU_HFI_PROPERTY_PARAM_VENC_RATE_CONTROL, VAYU_HFI_RATE_CONTROL_VBR_CFR)) &&
		       hfi_property("target bitrate", VAYU_HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE,
		           vayu_hfi_session_bitrate((uint32_t *)g_packet, packet_words, g_session,
		           VAYU_HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE, g_bitrate, 0)) &&
		       hfi_property("maximum bitrate", VAYU_HFI_PROPERTY_CONFIG_VENC_MAX_BITRATE,
		           vayu_hfi_session_bitrate((uint32_t *)g_packet, packet_words, g_session,
		           VAYU_HFI_PROPERTY_CONFIG_VENC_MAX_BITRATE, max_bitrate, 0)) &&
		       hfi_property("sequence header with frame", VAYU_HFI_PROPERTY_CONFIG_VENC_SYNC_FRAME_SEQUENCE_HEADER,
		           vayu_hfi_session_scalar((uint32_t *)g_packet, packet_words, g_session,
		           VAYU_HFI_PROPERTY_CONFIG_VENC_SYNC_FRAME_SEQUENCE_HEADER, 1));
	}

	/*
	 * Official SM8150 VPU5 (vayu-r-oss) encoder property sequence:
	 *   - NO 0x00001002 (UNCOMPRESSED_PLANE_ACTUAL_INFO is a no-op in vayu-r-oss)
	 *   - NO 0x02006007 (CONFIG_VENC_MAX_BITRATE does not exist in SM8150 VPU5 firmware!)
	 *   - TARGET_BITRATE uses MSM_VIDC_ALL_LAYER_ID = 0xFF
	 *   - WORK_ROUTE = 2 + WORK_MODE = 2 per msm_vidc_clocks.c core_ops_vpu5
	 */
	return hfi_property("FRAME_SIZE output", VAYU_HFI_VPU5_PROP_PARAM_FRAME_SIZE,
	           vayu_hfi_vpu5_session_frame_size((uint32_t *)g_packet, packet_words, g_session,
	           VAYU_HFI_VPU5_BUF_OUTPUT, g_width, g_height)) &&
	       hfi_property("FRAME_SIZE input", VAYU_HFI_VPU5_PROP_PARAM_FRAME_SIZE,
	           vayu_hfi_vpu5_session_frame_size((uint32_t *)g_packet, packet_words, g_session,
	           VAYU_HFI_VPU5_BUF_INPUT, g_width, g_height)) &&
	       hfi_property("color format NV12", VAYU_HFI_VPU5_PROP_PARAM_UNCOMP_FMT_SELECT,
	           vayu_hfi_vpu5_session_color_format((uint32_t *)g_packet, packet_words, g_session,
	           VAYU_HFI_VPU5_BUF_INPUT, VAYU_HFI_VPU5_COLOR_NV12)) &&
	       hfi_property("frame rate", VAYU_HFI_VPU5_PROP_CONFIG_FRAME_RATE,
	           vayu_hfi_vpu5_session_frame_rate((uint32_t *)g_packet, packet_words, g_session,
	           VAYU_HFI_VPU5_BUF_OUTPUT, g_fps)) &&
	       hfi_property("profile/level", VAYU_HFI_VPU5_PROP_PARAM_PROFILE_LEVEL_CURRENT,
	           vayu_hfi_vpu5_session_profile_level((uint32_t *)g_packet, packet_words, g_session,
	           g_codec)) &&
	       hfi_property("rate control VBR_CFR", VAYU_HFI_VPU5_PROP_PARAM_VENC_RATE_CONTROL,
	           vayu_hfi_vpu5_session_rate_control((uint32_t *)g_packet, packet_words, g_session,
	           VAYU_HFI_VPU5_RC_VBR_CFR)) &&
	       hfi_property("target bitrate (all layers)", VAYU_HFI_VPU5_PROP_CONFIG_VENC_TARGET_BITRATE,
	           vayu_hfi_vpu5_session_target_bitrate((uint32_t *)g_packet, packet_words, g_session,
	           g_bitrate)) &&
	       hfi_property("idr period", VAYU_HFI_VPU5_PROP_CONFIG_VENC_IDR_PERIOD,
	           vayu_hfi_vpu5_session_idr_period((uint32_t *)g_packet, packet_words, g_session, 1u)) &&
	       hfi_property("intra period", VAYU_HFI_VPU5_PROP_CONFIG_VENC_INTRA_PERIOD,
	           vayu_hfi_vpu5_session_intra_period((uint32_t *)g_packet, packet_words, g_session,
	           pframes, 0u)) &&
	       hfi_property("sequence header with frame", VAYU_HFI_VPU5_PROP_CONFIG_VENC_SYNC_SEQ_HDR,
	           vayu_hfi_vpu5_session_sync_hdr((uint32_t *)g_packet, packet_words, g_session, 1u)) &&
	       /* F47_01_SESSION_PROPS_VPU5 */
	       hfi_property("work route", VAYU_HFI_VPU5_PROP_PARAM_WORK_ROUTE,
	           vayu_hfi_vpu5_session_work_route((uint32_t *)g_packet, packet_words, g_session,
	           g_f47_cfg.work_route != 0u ? g_f47_cfg.work_route : VAYU_HFI_VPU5_WORK_ROUTE_2)) &&
	       hfi_property("work mode", VAYU_HFI_VPU5_PROP_PARAM_WORK_MODE,
	           vayu_hfi_vpu5_session_work_mode((uint32_t *)g_packet, packet_words, g_session,
	           g_f47_cfg.work_mode != 0u ? g_f47_cfg.work_mode : VAYU_HFI_VPU5_WORK_MODE_2)) &&
	       (!g_f47_cfg.low_latency ||
	           hfi_property("venc low_latency", VAYU_HFI_F47_PROP_PARAM_VENC_LOW_LATENCY,
	               vayu_hfi_f47_build_venc_low_latency((uint32_t *)g_packet, packet_words, g_session, true))) &&
	       (!g_f47_cfg.core_usage || (
	           hfi_property("vpe rotation", VAYU_HFI_F47_PROP_PARAM_VPE_ROTATION,
	               vayu_hfi_f47_build_vpe_rotation((uint32_t *)g_packet, packet_words, g_session,
	               VAYU_HFI_F47_ROTATE_NONE, VAYU_HFI_F47_FLIP_NONE)) &&
	           hfi_property("operating rate", VAYU_HFI_F47_PROP_CONFIG_OPERATING_RATE,
	               vayu_hfi_f47_build_operating_rate((uint32_t *)g_packet, packet_words, g_session, g_fps)) &&
	           hfi_property("venc perf_mode", VAYU_HFI_F47_PROP_CONFIG_VENC_PERF_MODE,
	               vayu_hfi_f47_build_venc_perf_mode((uint32_t *)g_packet, packet_words, g_session,
	               VAYU_HFI_F47_PERFMODE_MAX_QUALITY)) &&
	           hfi_property("videocores usage", VAYU_HFI_F47_PROP_CONFIG_VIDEOCORES_USAGE,
	               vayu_hfi_f47_build_videocores_usage((uint32_t *)g_packet, packet_words, g_session,
	               VAYU_HFI_F47_CORE_ID_1))));
}

/*
 * BUFFER_REQUIREMENTS: GET_PROPERTY 0x202001, answered by SESSION_PROPERTY_INFO 0x221009 with
 * one eight-word record per buffer type (hfi_helper.h:1173-1181; hfi_msgs.c:430-460).
 */
/* F46_08_VENUS_M2_DYNAMIC_BUFFERS_AND_START */
static bool
venus_buffer_requirements(struct vayu_hfi_buffer_requirement *req)
{
	uint32_t size, session = 0, property = 0, words = 0, records;
	const uint32_t *data = NULL;

	g_hfi_diag.stage = VAYU_HFI_STAGE_GET_BUF_REQS;
	if (!hfi_command("GET BUFFER_REQUIREMENTS",
	    vayu_hfi_session_get_property((uint32_t *)g_packet, sizeof(g_packet) / 4u, g_session,
	    VAYU_HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS), true) ||
	    !hfi_wait(HFI_MSG_SESSION_PROPERTY_INFO, g_wait_ms, &size)) {
		say("vayu-venus: 2: FAILED: no BUFFER_REQUIREMENTS answer in %u ms (msg_hdr=%#x err=%#x %s)\n",
		    g_wait_ms, g_hfi_diag.msg_hdr, g_hfi_diag.error_type,
		    vayu_hfi_vpu5_err_name(g_hfi_diag.error_type));
		return false;
	}
	if (!vayu_hfi_session_property_info((uint32_t *)g_packet, size, &session, &property,
	    &data, &words)) {
		say("vayu-venus: 2: FAILED: BUFFER_REQUIREMENTS answer, %u bytes, malformed (msg_hdr=%#x)\n",
		    size, ((const uint32_t *)g_packet)[1]);
		return false;
	}
	if (session != g_session || property != VAYU_HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS) {
		say("vayu-venus: 2: FAILED: property info for session %#x property %#x, not buffer requirements\n",
		    session, property);
		return false;
	}
	records = words / VAYU_HFI_BUFFER_REQUIREMENT_WORDS;
	say("vayu-venus: 2: HFI: BUFFER_REQUIREMENTS: %u records, %u bytes\n", records, size);
	for (uint32_t i = 0; i < records; i++) {
		struct vayu_hfi_vpu5_buf_req v5;

		if (!vayu_hfi_vpu5_parse_buf_req(data, words, i, &v5)) {
			break;
		}
		if (v5.type >= VAYU_HFI_BUFFER_TYPE_MAX) {
			continue;
		}
		/* Preserve struct vayu_hfi_buffer_requirement ABI while storing exact vidc_hfi.h words:
		 * hold_count <- count_min (w[3]), count_min <- count_min_host (w[4]), count_actual <- w[5]. */
		req[v5.type].type = v5.type;
		req[v5.type].size = v5.size;
		req[v5.type].region_size = v5.region_size;
		req[v5.type].hold_count = v5.count_min;
		req[v5.type].count_min = v5.count_min_host;
		req[v5.type].count_actual = v5.count_actual;
		req[v5.type].contiguous = v5.contiguous;
		req[v5.type].alignment = v5.alignment;
		say("vayu-venus: 2: HFI: buf type %u: size %u, region %u, min %u, min_host %u, actual %u, "
		    "contig %u, align %u\n", v5.type, v5.size, v5.region_size,
		    v5.count_min, v5.count_min_host, v5.count_actual, v5.contiguous, v5.alignment);
	}
	return records != 0;
}

static uint32_t
venus_align_up(uint32_t value, uint32_t alignment)
{
	if (alignment < 4096 || (alignment & (alignment - 1)) != 0 || alignment > 0x100000) {
		alignment = 4096;
	}
	return (value + alignment - 1) & ~(alignment - 1);
}

static bool
venus_input_and_output(const struct vayu_hfi_buffer_requirement *req)
{
	uint32_t addresses[VENUS_OUTPUT_MAX];
	uint32_t packet_words = sizeof(g_packet) / 4u;
	uint32_t frame, in_size, out_size, in_count, out_count, in_min_host = 2u, out_min_host = 2u;
	struct vayu_hfi_vpu5_buf_req in_req, out_req;

	if (!vayu_venus_vpu5_nv12_geometry(g_width, g_height, &g_nv12_geom)) {
		say("vayu-venus: 2: FAILED: invalid NV12 geometry %ux%u\n", g_width, g_height);
		return false;
	}
	frame = g_vpu5_m2 ? g_nv12_geom.total_bytes : (g_width * g_height * 3u / 2u);
	in_req.type = req[VAYU_HFI_BUFFER_INPUT].type;
	in_req.size = req[VAYU_HFI_BUFFER_INPUT].size;
	in_req.region_size = req[VAYU_HFI_BUFFER_INPUT].region_size;
	in_req.count_min = req[VAYU_HFI_BUFFER_INPUT].hold_count;
	in_req.count_min_host = req[VAYU_HFI_BUFFER_INPUT].count_min;
	in_req.count_actual = req[VAYU_HFI_BUFFER_INPUT].count_actual;
	in_req.contiguous = req[VAYU_HFI_BUFFER_INPUT].contiguous;
	in_req.alignment = req[VAYU_HFI_BUFFER_INPUT].alignment;

	out_req.type = req[VAYU_HFI_BUFFER_OUTPUT].type;
	out_req.size = req[VAYU_HFI_BUFFER_OUTPUT].size;
	out_req.region_size = req[VAYU_HFI_BUFFER_OUTPUT].region_size;
	out_req.count_min = req[VAYU_HFI_BUFFER_OUTPUT].hold_count;
	out_req.count_min_host = req[VAYU_HFI_BUFFER_OUTPUT].count_min;
	out_req.count_actual = req[VAYU_HFI_BUFFER_OUTPUT].count_actual;
	out_req.contiguous = req[VAYU_HFI_BUFFER_OUTPUT].contiguous;
	out_req.alignment = req[VAYU_HFI_BUFFER_OUTPUT].alignment;

	in_size = in_req.size < frame ? frame : in_req.size;
	in_size = venus_align_up(in_size, in_req.alignment);
	out_size = out_req.size < 0x100000u ? 0x100000u : out_req.size;
	out_size = venus_align_up(out_size, out_req.alignment);
	/* F47_01_OUT_FTB_MIN */
	in_count = vayu_hfi_vpu5_port_buf_count(&in_req, 2u, VENUS_INPUT_MAX, &in_min_host);
	out_count = vayu_hfi_vpu5_port_buf_count(&out_req,
	    g_f47_cfg.out_ftb_min >= 2u ? g_f47_cfg.out_ftb_min : 2u, VENUS_OUTPUT_MAX, &out_min_host);

	for (g_input_n = 0; g_input_n < in_count; g_input_n++) {
		if (!pool_take(in_size, in_req.alignment,
		    &g_input[g_input_n].iova, &g_input[g_input_n].kva)) {
			return false;
		}
		g_input[g_input_n].bytes = in_size;
		g_input[g_input_n].type = VAYU_HFI_BUFFER_INPUT;
		addresses[g_input_n] = g_input[g_input_n].iova;
	}
	if (g_vpu5_m2 == 0u) {
		if (!hfi_command("SET_BUFFERS input",
		    vayu_hfi_session_set_buffers((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_BUFFER_INPUT, in_size, addresses, g_input_n), true)) {
			return false;
		}
	} else {
		/* SM8150 VPU5 HFI_BUFFER_MODE_DYNAMIC: declare BUFFER_COUNT_ACTUAL, NEVER SET_BUFFERS(INPUT)! */
		g_hfi_diag.stage = VAYU_HFI_STAGE_SET_BUF_COUNTS;
		if (!hfi_property("BUFFER_COUNT_ACTUAL input", VAYU_HFI_VPU5_PROP_PARAM_BUFFER_COUNT_ACTUAL,
		    vayu_hfi_vpu5_session_buffer_count_actual((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_INPUT, g_input_n, in_min_host))) {
			return false;
		}
	}
	say("vayu-venus: 2: HFI: %u input buffers of %u bytes at %#x (%ux%u NV12 %ux%u aligned, dynamic=%u)\n",
	    g_input_n, in_size, g_input[0].iova, g_width, g_height,
	    g_nv12_geom.y_stride, g_nv12_geom.y_scanlines, g_vpu5_m2);

	for (g_output_n = 0; g_output_n < out_count; g_output_n++) {
		if (!pool_take(out_size, out_req.alignment,
		    &g_output[g_output_n].iova, &g_output[g_output_n].kva)) {
			return false;
		}
		g_output[g_output_n].bytes = out_size;
		g_output[g_output_n].type = VAYU_HFI_BUFFER_OUTPUT;
		addresses[g_output_n] = g_output[g_output_n].iova;
	}
	if (g_vpu5_m2 == 0u) {
		if (!hfi_command("SET_BUFFERS output",
		    vayu_hfi_session_set_buffers((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_BUFFER_OUTPUT, out_size, addresses, g_output_n), true)) {
			return false;
		}
	} else {
		/* SM8150 VPU5 dynamic output: BUFFER_COUNT_ACTUAL + BUFFER_SIZE_MINIMUM (msm_vidc.c:1181) */
		g_hfi_diag.stage = VAYU_HFI_STAGE_SET_BUF_COUNTS;
		if (!hfi_property("BUFFER_COUNT_ACTUAL output", VAYU_HFI_VPU5_PROP_PARAM_BUFFER_COUNT_ACTUAL,
		    vayu_hfi_vpu5_session_buffer_count_actual((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_OUTPUT, g_output_n, out_min_host))) {
			return false;
		}
		g_hfi_diag.stage = VAYU_HFI_STAGE_SET_BUF_SIZE_MIN;
		if (!hfi_property("BUFFER_SIZE_MINIMUM output", VAYU_HFI_VPU5_PROP_PARAM_BUFFER_SIZE_MINIMUM,
		    vayu_hfi_vpu5_session_buffer_size_minimum((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_OUTPUT, out_size))) {
			return false;
		}
	}
	say("vayu-venus: 2: HFI: %u output buffers of %u bytes at %#x (dynamic=%u)\n", g_output_n, out_size,
	    g_output[0].iova, g_vpu5_m2);
	/* F47_01_TRACKER_AND_RECON_BUFFERS */
	{
		uint32_t in_iovas[VENUS_INPUT_MAX], out_iovas[VENUS_OUTPUT_MAX];

		for (uint32_t i = 0u; i < g_input_n && i < VENUS_INPUT_MAX; i++) {
			in_iovas[i] = g_input[i].iova;
		}
		for (uint32_t i = 0u; i < g_output_n && i < VENUS_OUTPUT_MAX; i++) {
			out_iovas[i] = g_output[i].iova;
		}
		vayu_hfi_f47_tracker_init(&g_f47_tr, in_iovas, g_input_n, out_iovas, g_output_n);
	}
	return true;
}

/*
 * Firmware internal buffers: types {6,7,8,4,5} always via SET_BUFFERS (one per buffer).
 * Type 9 (HFI_BUFFER_COMMON_INTERNAL_RECON) is host-only stats metadata in vayu-r-oss
 * (msm_comm_set_recon_buffers() never sends SET_BUFFERS), so it is logged & skipped by
 * default unless opt-in vayu_venus_recon_setbuf=1 is explicitly set for A/B testing.
 */
static bool
venus_internal_buffers(const struct vayu_hfi_buffer_requirement *req)
{
	static const uint32_t types[VENUS_INTERNAL_MAX] = {
		VAYU_HFI_BUFFER_INTERNAL_SCRATCH, VAYU_HFI_BUFFER_INTERNAL_SCRATCH_1,
		VAYU_HFI_BUFFER_INTERNAL_SCRATCH_2, VAYU_HFI_BUFFER_INTERNAL_PERSIST,
		VAYU_HFI_BUFFER_INTERNAL_PERSIST_1, VAYU_HFI_F47_BUF_INTERNAL_RECON,
	};

	g_hfi_diag.stage = VAYU_HFI_STAGE_SET_INTERNAL_BUFS;
	g_internal_n = 0;
	if (req[VAYU_HFI_F47_BUF_INTERNAL_RECON].size != 0u) {
		say("vayu-venus: 2: HFI: recon type 9: size %u, min %u, actual %u (%s)\n",
		    req[VAYU_HFI_F47_BUF_INTERNAL_RECON].size,
		    req[VAYU_HFI_F47_BUF_INTERNAL_RECON].hold_count,
		    req[VAYU_HFI_F47_BUF_INTERNAL_RECON].count_actual,
		    g_f47_cfg.recon_setbuf ? "vayu_venus_recon_setbuf=1: sending SET_BUFFERS" :
		    "host stats metadata per vayu-r-oss: SET_BUFFERS skipped");
	}
	for (uint32_t t = 0; t < VENUS_INTERNAL_MAX; t++) {
		struct venus_internal_set *set = &g_internal[g_internal_n];
		uint32_t type = types[t];
		uint32_t req_size = req[type].size;
		uint32_t req_min = req[type].hold_count;
		uint32_t req_actual = req[type].count_actual;
		uint32_t req_align = req[type].alignment;
		uint32_t count, alloc_sz;

		count = vayu_hfi_f47_plan_internal_count(type, req_size, req_min, req_actual,
		    VENUS_INTERNAL_COUNT_MAX, g_f47_cfg.recon_setbuf);
		if (req_size == 0u || count == 0u) {
			continue;
		}
		alloc_sz = venus_align_up(req_size, req_align);
		set->type = type;
		set->count = 0;
		for (uint32_t i = 0; i < count; i++) {
			uint32_t address;

			if (!pool_take(alloc_sz, req_align, &address,
			    &set->buffer[i].kva)) {
				return false;
			}
			set->buffer[i].iova = address;
			set->buffer[i].bytes = alloc_sz;
			set->buffer[i].type = type;
			if (!hfi_command("SET_BUFFERS internal",
			    vayu_hfi_f47_build_set_internal_buffer((uint32_t *)g_packet,
			    sizeof(g_packet) / 4u, g_session, type, req_size, address,
			    g_f47_cfg.recon_setbuf), true)) {
				return false;
			}
			set->count++;
		}
		say("vayu-venus: 2: HFI: %u internal buffers of type %u, %u bytes each (alloc %u)\n",
		    set->count, type, req_size, alloc_sz);
		g_internal_n++;
	}
	return true;
}

static bool
venus_session_start(void)
{
	uint32_t size, session = 0, error = ~0u;

	g_hfi_diag.stage = VAYU_HFI_STAGE_LOAD_RESOURCES;
	if (!hfi_command("LOAD_RESOURCES",
	    vayu_hfi_session_command((uint32_t *)g_packet, sizeof(g_packet) / 4u, g_session,
	    VAYU_HFI_CMD_SESSION_LOAD_RESOURCES), true) ||
	    !hfi_wait(HFI_MSG_SESSION_LOAD_RESOURCES, g_wait_ms, &size)) {
		say("vayu-venus: 2: FAILED: no LOAD_RESOURCES done in %u ms (msg_hdr=%#x err=%#x %s)\n",
		    g_wait_ms, g_hfi_diag.msg_hdr, g_hfi_diag.error_type,
		    vayu_hfi_vpu5_err_name(g_hfi_diag.error_type));
		return false;
	}
	if (!vayu_hfi_session_done((uint32_t *)g_packet, size, HFI_MSG_SESSION_LOAD_RESOURCES,
	    &session, &error)) {
		say("vayu-venus: 2: FAILED: LOAD_RESOURCES done, %u bytes, malformed (msg_hdr=%#x)\n",
		    size, ((const uint32_t *)g_packet)[1]);
		return false;
	}
	say("vayu-venus: 2: HFI: LOAD_RESOURCES done: error %#x(%s)\n",
	    error, vayu_hfi_vpu5_err_name(error));
	if (error != 0u) {
		vayu_hfi_vpu5_record_msg_error(&g_hfi_diag, VAYU_HFI_STAGE_LOAD_RESOURCES,
		    HFI_MSG_SESSION_LOAD_RESOURCES, size, session, error);
		return false;
	}
	g_hfi_diag.stage = VAYU_HFI_STAGE_START;
	if (!hfi_command("START",
	    vayu_hfi_session_command((uint32_t *)g_packet, sizeof(g_packet) / 4u, g_session,
	    VAYU_HFI_CMD_SESSION_START), true) ||
	    !hfi_wait(HFI_MSG_SESSION_START, g_wait_ms, &size)) {
		say("vayu-venus: 2: FAILED: no START done in %u ms (msg_hdr=%#x err=%#x %s)\n",
		    g_wait_ms, g_hfi_diag.msg_hdr, g_hfi_diag.error_type,
		    vayu_hfi_vpu5_err_name(g_hfi_diag.error_type));
		return false;
	}
	if (!vayu_hfi_session_done((uint32_t *)g_packet, size, HFI_MSG_SESSION_START, &session,
	    &error) || error != 0u) {
		vayu_hfi_vpu5_record_msg_error(&g_hfi_diag, VAYU_HFI_STAGE_START,
		    HFI_MSG_SESSION_START, size, session, error);
		say("vayu-venus: 2: FAILED: START done, %u bytes, error %#x(%s)\n",
		    size, error, vayu_hfi_vpu5_err_name(error));
		return false;
	}
	say("vayu-venus: 2: HFI: START done: error %#x(%s)\n", error, vayu_hfi_vpu5_err_name(error));
	g_session_started = true;
	return true;
}

/* A horizontal luma ramp with a slight vertical tilt; chroma neutral at 128 (the NV12 layout). */
/* F46_08_VENUS_M2_ALIGNED_GRADIENT */
static void
venus_fill_gradient(const struct venus_buffer *buffer, uint32_t frame)
{
	if (g_vpu5_m2 != 0u && g_nv12_geom.total_bytes != 0u &&
	    vayu_venus_vpu5_fill_gradient_nv12((uint8_t *)buffer->kva, buffer->bytes, 0u, &g_nv12_geom)) {
		cache_clean(buffer->kva, g_nv12_geom.total_bytes);
		return;
	}
	uint8_t *y = (uint8_t *)buffer->kva;
	uint8_t *uv = y + g_width * g_height;
	uint32_t chroma_height = g_height / 2;

	for (uint32_t row = 0; row < g_height; row++) {
		uint32_t tilt = row * 16 / g_height;
		uint8_t *line = y + (uint64_t)row * g_width;

		for (uint32_t column = 0; column < g_width; column++) {
			uint32_t value = 16 + (column * 219) / (g_width - 1) + tilt;

			line[column] = (uint8_t)(value > 235 ? 235 : value);
		}
	}
	memset(uv, 128, g_width * chroma_height);
	cache_clean(buffer->kva, frame);
}

static const char *
venus_nal_name(uint32_t type, bool hevc)
{
	if (hevc) {
		switch (type) {
		case 32: return "VPS";
		case 33: return "SPS";
		case 34: return "PPS";
		case 19:
		case 20: return "IDR";
		case 21: return "CRA";
		case 39: return "SEI";
		case 1: return "TRAIL_R";
		default: return NULL;
		}
	}
	switch (type) {
	case 7: return "SPS";
	case 8: return "PPS";
	case 5: return "IDR";
	case 6: return "SEI";
	case 1: return "non-IDR";
	default: return NULL;
	}
}

/* The Annex-B start codes, and the NAL unit type behind each: the first six, space separated. */
static void
venus_nal_scan(char *out, size_t out_size, const uint8_t *data, uint32_t length)
{
	bool hevc = g_codec == VAYU_HFI_CODEC_HEVC;
	uint32_t found = 0;

	out[0] = 0;
	for (uint32_t i = 0; i + 4 < length && found < 6; i++) {
		uint32_t at, type;
		const char *name;
		size_t used;

		if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1) {
			continue;
		}
		at = i + 3;
		if (at + (hevc ? 1u : 0u) >= length) {
			break;
		}
		type = hevc ? (uint32_t)((data[at] >> 1) & 0x3f) : (uint32_t)(data[at] & 0x1f);
		name = venus_nal_name(type, hevc);
		i = at;
		if (name == NULL) {
			continue;
		}
		used = strlen(out);
		if (used + 2 < out_size) {
			snprintf(out + used, out_size - used, "%s%s", found == 0 ? "" : " ", name);
			found++;
		}
	}
	if (found == 0) {
		snprintf(out, out_size, "none");
	}
}

static void
venus_hex_line(char *out, size_t out_size, const uint8_t *data, uint32_t length)
{
	uint32_t bytes = length > 64 ? 64 : length, at = 0;

	for (uint32_t i = 0; i < bytes && at + 3 < out_size; i++) {
		at += (uint32_t)snprintf(out + at, out_size - at, "%02x", data[i]);
	}
	out[at] = 0;
}

/* Write the bitstream where the lead can pull it; the first path that opens wins. */
static void
venus_dump_bitstream(const uint8_t *data, uint32_t length)
{
	static const char *const paths[] = {
		"/private/var/tmp/venus_out.h265", "/var/tmp/venus_out.h265", "/venus_out.h265",
	};
	vfs_context_t context = vfs_context_kernel();

	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		vnode_t vnode = NULLVP;
		int written = 0, error;

		error = vnode_open(paths[i], O_CREAT | FWRITE | O_TRUNC, 0644, 0, &vnode, context);
		if (error != 0) {
			continue;
		}
		error = vn_rdwr(UIO_WRITE, vnode, (caddr_t)data, (int)length, 0, UIO_SYSSPACE,
		    IO_UNIT | IO_SYNC, vfs_context_ucred(context), &written, vfs_context_proc(context));
		vnode_close(vnode, FWRITE, context);
		if (error == 0 && written == (int)length) {
			say("vayu-venus: 2: wrote %u bytes to %s\n", length, paths[i]);
			return;
		}
		say("vayu-venus: 2: %s: write error %d, %d of %u bytes\n", paths[i], error, written,
		    length);
	}
	say("vayu-venus: 2: the bitstream could not be written to /private/var/tmp, /var/tmp or /\n");
}

/* The one frame: FTB on every output buffer, then ETB with the gradient. */
static bool
venus_encode_frame(void)
{
	uint32_t size;
	/* F46_08_VENUS_M2_ENCODE_LEN */
	uint32_t frame = (g_vpu5_m2 != 0u && g_nv12_geom.total_bytes != 0u) ?
	    g_nv12_geom.total_bytes : (g_width * g_height * 3u / 2u);
	struct vayu_hfi_fill_done fbd;
	struct venus_buffer *output = NULL;
	uint8_t *bits;
	char line[3 * 64 + 1], nals[64];

	/* F47_01_M2_ENCODE_DIAG */
	vayu_hfi_f47_tracker_begin_frame(&g_f47_tr);
	for (uint32_t i = 0; i < g_output_n; i++) {
		struct vayu_hfi_f47_ftb_params fp;

		memset(&fp, 0, sizeof(fp));
		fp.session_id = g_session;
		fp.output_buffer_type = VAYU_HFI_F47_BUF_OUTPUT;
		fp.alloc_len = g_output[i].bytes;
		fp.output_tag = i;
		fp.packet_buffer = g_output[i].iova;
		if (!hfi_command("FILL_BUFFER",
		    vayu_hfi_f47_build_ftb((uint32_t *)g_packet, sizeof(g_packet) / 4u, &fp), true)) {
			return false;
		}
		vayu_hfi_f47_tracker_mark_ftb_sent(&g_f47_tr, i);
	}
	say("vayu-venus: 2: HFI: %u FILL_BUFFER commands; the output buffers are the firmware's\n", g_output_n);
	venus_fill_gradient(&g_input[0], frame);
	{
		struct vayu_hfi_f47_etb_params ep;

		memset(&ep, 0, sizeof(ep));
		ep.session_id = g_session;
		ep.alloc_len = g_input[0].bytes;
		ep.filled_len = frame;
		ep.input_tag = 0u;
		ep.packet_buffer = g_input[0].iova;
		if (!hfi_command("EMPTY_BUFFER",
		    vayu_hfi_f47_build_etb_uncompressed((uint32_t *)g_packet, sizeof(g_packet) / 4u, &ep),
		    true)) {
			return false;
		}
	}
	say("vayu-venus: 2: HFI: EMPTY_BUFFER: %u bytes of NV12 at %#x, %ux%u, %u fps, %u bit/s\n",
	    frame, g_input[0].iova, g_width, g_height, g_fps, g_bitrate);
	if (!hfi_wait(HFI_MSG_SESSION_FILL_BUFFER, g_frame_ms, &size)) {
		venus_f47_dump_timeout_diag("M2_FBD", g_session);
		say("vayu-venus: 2: FAILED: no FILL_BUFFER done in %u ms\n", g_frame_ms);
		return false;
	}
	if (!vayu_hfi_session_fill_done((uint32_t *)g_packet, size, &fbd)) {
		say("vayu-venus: 2: FAILED: FILL_BUFFER done, %u bytes, malformed\n", size);
		return false;
	}
	for (uint32_t i = 0; i < g_output_n; i++) {
		if (g_output[i].iova == fbd.packet_buffer) {
			output = &g_output[i];
			break;
		}
	}
	if (output == NULL) {
		say("vayu-venus: 2: FAILED: FILL_BUFFER done names buffer %#x, not one of ours\n",
		    fbd.packet_buffer);
		return false;
	}
	if (fbd.error != 0) {
		say("vayu-venus: 2: FAILED: FILL_BUFFER done: error %u, filled_len %u\n", fbd.error,
		    fbd.filled_len);
		return false;
	}
	if (fbd.offset >= output->bytes || fbd.filled_len > output->bytes - fbd.offset) {
		say("vayu-venus: 2: FAILED: FILL_BUFFER done: offset %u + length %u past the %u-byte buffer\n",
		    fbd.offset, fbd.filled_len, output->bytes);
		return false;
	}
	bits = (uint8_t *)(output->kva + fbd.offset);
	cache_invalidate(output->kva, output->bytes);
	venus_nal_scan(nals, sizeof(nals), bits, fbd.filled_len);
	venus_hex_line(line, sizeof(line), bits, fbd.filled_len);
	say("vayu-venus: 2: HFI: FILL_BUFFER_DONE flags=%#x filled_len=%u (nal: %s), smmu_faults=%u\n",
	    fbd.flags, fbd.filled_len, nals, smmu_faults() ? 1u : 0u);
	say("vayu-venus: 2: bitstream[0..%u] %s\n", fbd.filled_len > 64 ? 64 : fbd.filled_len, line);
	if (fbd.filled_len >= 4) {
		say("vayu-venus: 2: bitstream starts %02x %02x %02x %02x; picture type %#x, tag %u\n",
		    bits[0], bits[1], bits[2], bits[3], fbd.picture_type, fbd.output_tag);
	}
	if (g_dump) {
		venus_dump_bitstream(bits, fbd.filled_len);
	}
	return fbd.filled_len != 0;
}

static void
venus_session_close(void)
{
	uint32_t size, session = 0, error = 0;

	if (g_session_started) {
		if (hfi_command("STOP", vayu_hfi_session_command((uint32_t *)g_packet,
		    sizeof(g_packet) / 4, g_session, VAYU_HFI_CMD_SESSION_STOP), true) &&
		    hfi_wait(HFI_MSG_SESSION_STOP, 1000, &size) &&
		    vayu_hfi_session_done((uint32_t *)g_packet, size, HFI_MSG_SESSION_STOP, &session,
		    &error)) {
			say("vayu-venus: 2: HFI: STOP done: error %u\n", error);
		}
		g_session_started = false;
	}
	if (g_session_open) {
		(void)hfi_command("RELEASE_RESOURCES", vayu_hfi_session_command((uint32_t *)g_packet,
		    sizeof(g_packet) / 4, g_session, VAYU_HFI_CMD_SESSION_RELEASE_RESOURCES), true);
		(void)hfi_wait(HFI_MSG_SESSION_RELEASE_RESOURCES, 1000, &size);
		(void)hfi_command("SESSION_END", vayu_hfi_session_command((uint32_t *)g_packet,
		    sizeof(g_packet) / 4, g_session, VAYU_HFI_CMD_SYS_SESSION_END), true);
		(void)hfi_wait(HFI_MSG_SESSION_END, 1000, &size);
		g_session_open = false;
	}
	/* N03_VENUS_VT_POOL_RESET + F46_08_VENUS_M2_CLOSE_STAGE */
	g_input_n = 0;
	g_output_n = 0;
	g_internal_n = 0;
	memset(&g_vt_stage, 0, sizeof(g_vt_stage));
	pool_reset();
}

static bool
step_m2(void)
{
	struct vayu_hfi_buffer_requirement requirements[VAYU_HFI_BUFFER_TYPE_MAX] = { 0 };

	say("vayu-venus: 2: M2/M3: one %ux%u NV12 frame (%u bytes) to %s, bitrate %u bit/s\n",
	    g_width, g_height, g_width * g_height * 3 / 2,
	    g_codec == VAYU_HFI_CODEC_HEVC ? "HEVC" : "H.264", g_bitrate);
	if (!venus_session_open()) {
		return false;
	}
	if (!venus_session_properties()) {
		say("vayu-venus: 2: FAILED: a session property did not fit the queue\n");
		return false;
	}
	if (!venus_buffer_requirements(requirements)) {
		say("vayu-venus: 2: FAILED: no buffer requirements: the firmware will not be given guessed sizes\n");
		return false;
	}
	if (!venus_input_and_output(requirements) || !venus_internal_buffers(requirements)) {
		say("vayu-venus: 2: FAILED: the buffers do not fit the pool (or a SET_BUFFERS was refused)\n");
		return false;
	}
	if (!venus_session_start()) {
		return false;
	}
	if (!venus_encode_frame()) {
		return false;
	}
	g_session_frames++;
	venus_session_close();
	return true;
}

/* F44_01_VENUS_RUN_LINUX_INIT */
static bool
venus_run(void)
{
	uint32_t arg0 = 0, version;

	/* Clear SCIACMDARG0 before programming UC_REGION/table/SFR (matches Linux hfi_venus.c). */
	wr(venus_va + CPU_CS_BASE + CPU_CS_SCIACMDARG0, 0);
	__asm__ volatile ("dsb sy" : : : "memory");

	/* UC_REGION_ADDR == CPU_CS_SCIACMDARG2 == g_table_iova (0x25800000, 1 MiB-aligned); SFR sits at 0x25a59000. */
	if (!put(venus_va + CPU_CS_BASE, "UC_REGION_ADDR", UC_REGION_ADDR, g_table_iova, ~0u) ||
	    !put(venus_va + CPU_CS_BASE, "UC_REGION_SIZE", UC_REGION_SIZE, VENUS_SHARED_BYTES, ~0u) ||
	    !put(venus_va + CPU_CS_BASE, "CPU_CS_SCIACMDARG2", CPU_CS_SCIACMDARG2, g_table_iova, ~0u) ||
	    !put(venus_va + CPU_CS_BASE, "CPU_CS_SCIACMDARG1", CPU_CS_SCIACMDARG1, 1, ~0u) ||
	    !put(venus_va + CPU_CS_BASE, "SFR_ADDR", SFR_ADDR, g_sfr_iova, ~0u)) {
		say("vayu-venus: 1: FAILED: the firmware's registers did not take what was written\n");
		return false;
	}
	/* F44C_VPU5: Xiaomi vayu setup_dsp_uc_memmap_vpu5() + clock_config_on_enable_vpu5() + interrupt_init_vpu5() */
	wr(venus_va + CPU_CS_BASE + 0x34, g_table_iova);       /* HFI_DSP_QTBL_ADDR */
	wr(venus_va + CPU_CS_BASE + 0x38, g_table_iova);       /* HFI_DSP_UC_REGION_ADDR */
	wr(venus_va + CPU_CS_BASE + 0x3c, VENUS_SHARED_BYTES); /* HFI_DSP_UC_REGION_SIZE */
	wr(venus_va + WRAPPER_BASE + WRAPPER_CPU_CGC_DIS, 0);
	wr(venus_va + WRAPPER_BASE + 0x2000, 0); /* VIDC_WRAPPER_CPU_CLOCK_CONFIG = 0 */
	uint32_t vpu5_imask = rd(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK) & ~(0x10u | 0x04u);
	wr(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK, vpu5_imask);
	say("vayu-venus: 1: registers: UC region %#x/%#x, table %#x, SFR %#x, DSP %#x/%#x/%#x (vpu5); intr_mask %#x; VIDC_CTRL_INIT\n",
	    g_table_iova, VENUS_SHARED_BYTES, g_table_iova, g_sfr_iova,
	    rd(venus_va + CPU_CS_BASE + 0x34), rd(venus_va + CPU_CS_BASE + 0x38), rd(venus_va + CPU_CS_BASE + 0x3c),
	    rd(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK));
	wr(venus_va + CPU_CS_BASE + VIDC_CTRL_INIT, 1);
	__asm__ volatile ("dsb sy" : : : "memory");
	for (unsigned i = 0; i < 500; i++) {
		arg0 = rd(venus_va + CPU_CS_BASE + CPU_CS_SCIACMDARG0);
		if (arg0 != 0) {
			break;
		}
		IOSleep(1);
	}
	if (arg0 == 0 || arg0 == 0xffffffffu) {
		say("vayu-venus: 1: FAILED: the firmware did not answer VIDC_CTRL_INIT (arg0 %#x after 500 ms: "
		    "no clock, no power, or nothing behind the bus)\n", arg0);
		venus_regs_dump("VIDC_CTRL_INIT");
		show_sfr();
		return false;
	}
	if ((arg0 & 0xfe) == 4) {
		say("vayu-venus: 1: FAILED: the firmware says the UC region is invalid (arg0 %#x)\n", arg0);
		venus_regs_dump("VIDC_CTRL_INIT");
		show_sfr();
		return false;
	}
	if ((arg0 & 0xfe) != 0) {
		say("vayu-venus: 1: FAILED: the firmware reported VIDC_CTRL_INIT error %#x (arg0 %#x)\n",
		    arg0 & 0xfe, arg0);
		venus_regs_dump("VIDC_CTRL_INIT");
		show_sfr();
		return false;
	}
	version = rd(venus_va + WRAPPER_BASE + WRAPPER_HW_VERSION);
	/* N03_VENUS_VT_HWVER */
	g_vt_hw_version = version;
	say("vayu-venus: 1: the firmware took VIDC_CTRL_INIT (arg0 %#x); wrapper version %u.%u.%u%s; "
	    "cpu status %#x%s\n", arg0,
	    (version >> 28) & 0xf, (version >> 16) & 0xfff, version & 0xffff,
	    version == 0xffffffffu ? " (ALL ONES: the block may not be powered)" : "",
	    rd(venus_va + WRAPPER_BASE + WRAPPER_CPU_STATUS),
	    (rd(venus_va + WRAPPER_BASE + WRAPPER_CPU_STATUS) & WRAPPER_CPU_STATUS_WFI) != 0 ? " (WFI)" : "");
	return true;
}

/* ---- TrustZone: the one PAS step vayu_pas.c does not export --------------------------------------- */

#define SCM_64                  (1ull << 30)
#define SCM_SIP                 (2ull << 24)
#define SCM_CALL(service, command) ((uint64_t)(service) << 8 | (command))
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)          /* vayu_pas.c:1132 */
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)          /* vayu_pas.c:1133 */
#define SCM_BOOT_SET_REMOTE_STATE SCM_CALL(1, 0x0a)     /* qcom_scm.h:80, :85 */

static uint64_t g_scm_convention = SCM_64;

/* The retry rule and the one shared lock are vayu_scm.c's; on the panic path the lock is not taken. */
static int32_t
venus_scm(uint64_t convention, uint64_t command, uint64_t arguments, uint64_t first, uint64_t second,
    uint64_t third, uint64_t *answer)
{
	uint64_t function = convention | SCM_SIP | command;

	/*
	 * vayu_pas.c's retry rule lives in vayu_scm.c now, with the one lock every TrustZone call
	 * takes.  On the panic path (vayu_venus_quiesce() -> vayu_scm_quiescing()) the call is made
	 * without that lock: this is the one place that must not sleep or wait.
	 */
	return vayu_scm_call(function, arguments, first, second, third, 0, answer);
}

/*
 * TrustZone's MEM_PROTECT_VIDEO_VAR: the ranges the video firmware may keep for content
 * protection, given once before it is authenticated (mainline venus firmware.c calls
 * qcom_scm_mem_protect_video_var() from venus_boot(), with the SoC's cp_* table).  The port
 * does not need it for a non-secure session, which is all M2/M3 opens, so it is behind
 * vayu_venus_memprot and its failure never stops the boot -- but the answer is logged, because
 * a secure session later would need it.
 *
 * Two namings of the same call are tried: the vendor BSP's SMC service (0x0c, the one this
 * kernel's MEM_PROT_ASSIGN uses, vayu_pas.c:1647-1660) and mainline's QCOM_SCM_SVC_MP 0x04 /
 * 0x0d.  The four values are plain VAL arguments: Qualcomm SCM encodes 4-bit nargs + 2-bit
 * type per arg (VAL=0, RO=1, RW=2), matching vayu_pas.c's SCM_ONE_VALUE=1 / SCM_THREE_VALUES=3.
 */
/* F43_02_VENUS_SCM_FOUR_VALUES */
#define SCM_FOUR_VALUES          4ull
#define SCM_MP_VIDEO_VAR_SM8150  SCM_CALL(0x0c, 0x08)
#define SCM_MP_VIDEO_VAR_VENDOR  SCM_CALL(0x0c, 0x02)
#define SCM_MP_VIDEO_VAR_LINUX   SCM_CALL(0x04, 0x0d)

struct venus_memprot_range {
	const char *name;
	uint32_t cp_start, cp_size, nonpixel_start, nonpixel_size;
};

/*
 * The SoC's table.  Mainline has no sm8150 entry; the two HFI 4xx parts that carry one -- sdm845
 * v2 (core.c:998-1001) and sc7180 (:1049-1052) -- both say 0x70800000, and the HFI 6xx sc7280
 * (:1173-1176) says 0x25800000.  Every one of them puts the *non-pixel* range at
 * 0x01000000+0x24800000, which ends exactly at the 0x25800000 this port maps the HFI block and
 * the buffer pool behind (VENUS_IOVA): the non-secure side of the map is the same everywhere,
 * only the protected size differs.  So 0x70800000 is asked first, sc7280's second.
 */
static const struct venus_memprot_range g_memprot_ranges[] = {
	{ "0x70800000, the HFI 4xx tables (sdm845 v2, sc7180)", 0, 0x70800000, 0x01000000, 0x24800000 },
	{ "0x25800000, the HFI 6xx sc7280's table", 0, 0x25800000, 0x01000000, 0x24800000 },
};

/* The one call with four values (vayu_scm_call() itself takes four; venus_scm()'s callers use three). */
static int32_t
venus_scm4(uint64_t convention, uint64_t command, uint64_t first, uint64_t second, uint64_t third,
    uint64_t fourth, uint64_t *answer)
{
	uint64_t function = convention | SCM_SIP | command;

	return vayu_scm_call(function, SCM_FOUR_VALUES, first, second, third, fourth, answer);
}

static bool
venus_mem_protect(void)
{
	static const struct {
		uint64_t command;
		const char *name;
	} commands[] = {
		{ SCM_MP_VIDEO_VAR_SM8150, "svc 0x0c cmd 0x08 (QCOM_SCM_SVC_MP / TZBSP_MEM_PROTECT_VIDEO_VAR)" },
		{ SCM_MP_VIDEO_VAR_VENDOR, "svc 0x0c cmd 0x02 (the vendor BSP's service, as MEM_PROT_ASSIGN)" },
		{ SCM_MP_VIDEO_VAR_LINUX, "svc 0x04 cmd 0x0d (mainline qcom_scm's)" },
	};
	const struct venus_memprot_range *range;

	if (g_memprot == 0 || g_memprot > sizeof(g_memprot_ranges) / sizeof(g_memprot_ranges[0])) {
		return true;
	}
	range = &g_memprot_ranges[g_memprot - 1];
	say("vayu-venus: 1: TrustZone memprot: CP %#x+%#x, nonpixel %#x+%#x (%s)\n", range->cp_start,
	    range->cp_size, range->nonpixel_start, range->nonpixel_size, range->name);
	for (unsigned c = 0; c < sizeof(commands) / sizeof(commands[0]); c++) {
		for (unsigned attempt = 0; attempt < 2; attempt++) {
			uint64_t convention = attempt == 0 ? g_scm_convention : 0;
			uint64_t answer = ~0ull;
			int32_t result = venus_scm4(convention, commands[c].command, range->cp_start,
			    range->cp_size, range->nonpixel_start, range->nonpixel_size, &answer);

			say("vayu-venus: 1: TrustZone memprot, %s, %s: %d, answer %#llx\n", commands[c].name,
			    convention == SCM_64 ? "SMC64" : "SMC32", result, answer);
			if (result == 0 && answer == 0) {
				return true;
			}
			if (result != -1) {     /* a real refusal: the other convention will not help */
				break;
			}
		}
	}
	say("vayu-venus: 1: TrustZone did not take the memprot ranges; going on without them: a "
	    "non-secure session (M2/M3) does not need them, a secure one would\n");
	return false;
}

/*
 * The image is in place (vayu_pas_load()).  Ask TrustZone to authenticate and release it; if the
 * 64-bit convention answers "not available", try the 32-bit one, as vayu_pas.c does once.
 */
static bool
auth_and_reset(void)
{
	uint64_t answer = ~0ull;
	int32_t result;

	for (unsigned attempt = 0; attempt < 2; attempt++) {
		uint64_t convention = attempt == 0 ? SCM_64 : 0;

		result = venus_scm(convention, SCM_PAS_AUTH_AND_RESET, 1, venus.pas_id, 0, 0, &answer);
		say("vayu-venus: 1: TrustZone AUTH_AND_RESET (image %u, %s): %d, answer %#llx\n",
		    venus.pas_id, convention == SCM_64 ? "SMC64" : "SMC32", result, answer);
		if (result == 0 && answer == 0) {
			g_scm_convention = convention;
			return true;
		}
		if (result != -1) {             /* a real refusal; the other convention will not help */
			break;
		}
	}
	say("vayu-venus: 1: FAILED: TrustZone does not authenticate image %u\n", venus.pas_id);
	return false;
}

/* Probe standard firmware directories so boot logs immediately show where venus.mdt lives. */
static bool
venus_fw_probe(const char *name, char *found, size_t found_size)
{
	static const char *const dirs[] = { "/fw", "/private/bootstrap/fw", "/redwood/fw" };

	if (rootvnode == NULLVP) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		char path[128];
		vnode_t vp = NULLVP;

		snprintf(path, sizeof(path), "%s/%s", dirs[i], name);
		if (vnode_lookup(path, 0, &vp, vfs_context_kernel()) == 0) {
			vnode_put(vp);
			if (found != NULL && found_size > 0) {
				strlcpy(found, path, found_size);
			}
			return true;
		}
	}
	return false;
}

static bool
firmware_up(void)
{
	uint64_t answer = ~0ull;
	int32_t result;
	char fw_path[128];

	if (!vayu_pas_supported(&venus)) {
		say("vayu-venus: 1: FAILED: TrustZone does not answer IS_CALL_AVAILABLE either way\n");
		return false;
	}
	if (venus_fw_probe("venus.mdt", fw_path, sizeof(fw_path))) {
		if (strncmp(fw_path, "/fw/", 4) == 0) {
			say("vayu-venus: 1: firmware found at %s\n", fw_path);
		} else {
			say("vayu-venus: 1: firmware found at %s (fallback dir; vayu_pas_load checks /fw unless "
			    "multi-dir lookup is enabled)\n", fw_path);
		}
	} else {
		say("vayu-venus: 1: venus.mdt not found in /fw, /private/bootstrap/fw, or /redwood/fw (trying "
		    "vayu_pas_load)\n");
	}
	if (!vayu_pas_load(&venus)) {
		say("vayu-venus: 1: FAILED: Venus's image is not loaded\n");
		return false;
	}
	if (!auth_and_reset()) {
		return false;
	}
	/* F44B: mainline drivers/media/platform/qcom/venus/firmware.c:242-265 calls
	 * qcom_scm_mem_protect_video_var() AFTER qcom_pas_auth_and_reset() so TZ programs
	 * WRAPPER_CPA/NONPIX bounds after resetting the Venus wrapper. */
	(void)venus_mem_protect();
	g_firmware_up = true;
	/* mainline venus_resume(): qcom_scm_set_remote_state(1, 0), its EINVAL ignored (firmware.c:61-67) */
	result = venus_scm(g_scm_convention, SCM_BOOT_SET_REMOTE_STATE, 2, 1, 0, 0, &answer);
	say("vayu-venus: 1: TrustZone SET_REMOTE_STATE(1): %d, answer %#llx%s\n", result, answer,
	    result == 0 ? "" : " (ignored, as mainline ignores -EINVAL)");
	return true;
}

static void
firmware_down(void)
{
	uint64_t answer = ~0ull;
	int32_t result;

	if (!g_firmware_up) {
		return;
	}
	g_firmware_up = false;
	result = venus_scm(g_scm_convention, SCM_PAS_SHUTDOWN, 1, venus.pas_id, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		say("vayu-venus: 1: TRUSTZONE DOES NOT SHUT VENUS DOWN: %d, answer %#llx\n", result, answer);
	} else {
		say("vayu-venus: 1: TrustZone shut Venus down\n");
	}
}

/* ---- M1 ----------------------------------------------------------------------------------------- */

static struct vayu_rproc venus = {
	.name = "venus", .firmware = "venus",           /* dt: qcom,firmware-name = "venus" (sm8150.dtsi:1936) */
	.pas_id = 9,                                    /* dt: qcom,pas-id = <9> (sm8150.dtsi:1927); firmware.c:24 */
	.memory = 0x97600000, .memory_size = 0x500000,  /* dt: pil_video_region@97600000, 0x500000 (sm8150.dtsi:639-643) */
	/* Venus has no SMP2P item and no GLINK edge: the markers below can never match one. */
	.smem_host = 0xff, .smp2p_theirs = 0xffff, .smp2p_ours = 0xffff,
	.crash_item = 0, .apcs_smp2p = 0,
	.rails = { NULL, NULL }, .rail_level = 0, .rails_shared = false,
};

static bool
step_m1(void)
{
	say("vayu-venus: 1: M1: power, venus.mdt through PAS, HFI queues behind our SMMU, SYS_INIT; "
	    "every step is logged\n");
	if (!venus_power_up()) {
		say("vayu-venus: 1: FAILED: power\n");
		return false;
	}
	if (!queues_alloc()) {
		say("vayu-venus: 1: FAILED: queues\n");
		return false;
	}
	if (g_level >= 2 && !pool_alloc()) {
		say("vayu-venus: 1: FAILED: buffer pool\n");
		return false;
	}
	if (!smmu_up(g_shared_pa, g_shared_bytes, g_pool_pa, g_pool_bytes)) {
		say("vayu-venus: 1: FAILED: SMMU\n");
		return false;
	}
	if (!firmware_up()) {
		say("vayu-venus: 1: FAILED: firmware\n");
		return false;
	}
	if (!venus_run()) {
		say("vayu-venus: 1: FAILED: registers/VIDC_CTRL_INIT\n");
		return false;
	}
	if (g_hfi == 0) {
		/*
		 * The firmware is up and has our table and SFR. Everything the two sides say to each other after that
		 * goes through indices that share a cache line between them, which this base cannot keep coherent for a
		 * driver (sys/vayu_dma_compat.h rule 3): that part waits for its own argument.
		 */
		say("vayu-venus: 1: the firmware took its registers; the HFI handshake is off (vayu_venus_hfi=1 asks for "
		    "it: the queue indices share a cache line, sys/vayu_dma_compat.h rule 3). Taken down now\n");
		return true;
	}
	if (!hfi_exchange()) {
		say("vayu-venus: 1: FAILED: HFI\n");
		return false;
	}
	say("vayu-venus: 1: PASS\n");
	if (g_level >= 2) {
		if (step_m2()) {
			say("vayu-venus: 2: PASS: one NV12 frame became a bitstream, %u frames\n",
			    g_session_frames);
		} else {
			say("vayu-venus: 2: FAILED: M2/M3 did not finish; M1's lines above are the proof it ran\n");
			venus_session_close();
		}
	}
	if (g_secs != 0) {
		say("vayu-venus: 1: M1 OK; kept up for %u s more, for late messages\n", g_secs);
		for (uint32_t ms = 0; ms < g_secs * 1000; ms++) {
			uint32_t size;

			while ((size = hfi_read(g_packet, sizeof(g_packet))) != 0) {
				uint32_t *p = (uint32_t *)g_packet;

				hfi_irq_ack();
				if (size >= 8) {
					say("vayu-venus: 1: +%u ms: message %#x, %u bytes\n", ms, p[1], size);
				}
			}
			IOSleep(1);
		}
	}
	say("vayu-venus: 1: M1 done: the firmware booted, answered SYS_INIT, and is taken down now\n");
	return true;
}

/* N03_VENUS_VT_CDEV: /dev/vayu-venus VideoToolbox hardware service (opt-in vayu_venus_vt=1) */
bool
vayu_venus_vt_active(void)
{
	return g_vt_mode != 0 &&
	    __atomic_load_n(&g_vt_state, __ATOMIC_ACQUIRE) == VAYU_VENUS_STATE_READY;
}

static bool
vt_is_quiescing(void)
{
	uint32_t st = __atomic_load_n(&g_vt_state, __ATOMIC_ACQUIRE);
	return st == VAYU_VENUS_STATE_QUIESCING || g_leaving;
}

static uint32_t
vt_hfi_codec(uint32_t ioctl_codec)
{
	return ioctl_codec == VAYU_VENUS_CODEC_H264 ? VAYU_HFI_CODEC_H264 : VAYU_HFI_CODEC_HEVC;
}

static uint32_t
vt_hfi_domain(uint32_t ioctl_dir)
{
	return ioctl_dir == VAYU_VENUS_DIR_DEC ? VAYU_HFI_SESSION_TYPE_DEC : VAYU_HFI_SESSION_TYPE_ENC;
}

/* F46_08_VENUS_M2_VT_OPEN_AND_PROCESS */
/* Open an ENC or DEC session from validated struct vayu_venus_session_cfg; caller holds g_vt_lock. */
static int
vt_session_open_locked(struct vayu_venus_session_cfg *cfg)
{
	struct vayu_hfi_buffer_requirement req[VAYU_HFI_BUFFER_TYPE_MAX];
	uint32_t packet_words = sizeof(g_packet) / 4u;
	uint32_t size = 0, session = 0, error = ~0u, properties = 0;
	uint32_t domain, codec, sid, pframes;

	if (vt_is_quiescing() ||
	    __atomic_load_n(&g_vt_state, __ATOMIC_ACQUIRE) != VAYU_VENUS_STATE_READY) {
		return ENODEV;
	}
	if (g_vt_session_active || g_session_open) {
		return EBUSY;
	}
	if (vayu_venus_validate_cfg(cfg, 1920u, 2400u) != VAYU_VENUS_VAL_OK ||
	    (uint64_t)cfg->width * (uint64_t)cfg->height > (1080ull * 2400ull)) {
		return EINVAL;
	}

	/* Reclaim pool cleanly before every new session & reset FTB priming state. */
	g_vt_out_primed = false;
	g_vt_need_requeue = false;
	g_vt_requeue_idx = 0u;
	memset(&g_vt_stage, 0, sizeof(g_vt_stage));
	pool_reset();
	g_hfi_fatal = false;
	vayu_hfi_vpu5_diag_reset(&g_hfi_diag, VAYU_HFI_STAGE_SESSION_INIT);
	memset(req, 0, sizeof(req));

	sid = g_vt_next_sid++;
	if (sid == 0u) {
		sid = g_vt_next_sid++;
	}
	g_session = sid;
	domain = vt_hfi_domain(cfg->dir);
	codec = vt_hfi_codec(cfg->codec);
	g_codec = codec;
	g_width = cfg->width;
	g_height = cfg->height;
	g_fps = cfg->fps;
	g_bitrate = cfg->bitrate != 0u ? cfg->bitrate : 8000000u;

	size = vayu_hfi_vpu5_session_init((uint32_t *)g_packet, packet_words, g_session, domain, codec);
	if (!hfi_command("VT SESSION_INIT", size, true) ||
	    !hfi_wait(HFI_MSG_SYS_SESSION_INIT, 2000u, &size)) {
		bool fault_core = vayu_hfi_vpu5_should_fault_core(&g_hfi_diag, smmu_faults());
		/* F47_01_VT_SESSION_INIT_DIAG */
		venus_f47_dump_timeout_diag("VT_SESSION_INIT", g_session);
		say("vayu-venus: vt: FAILED SESSION_INIT sid=%#x dom=%u codec=%#x stage=%s "
		    "msg_hdr=%#x err=%#x(%s) data2=%#x core_fault=%u\n",
		    g_session, domain, codec, vayu_hfi_vpu5_stage_name(g_hfi_diag.stage),
		    g_hfi_diag.msg_hdr, g_hfi_diag.error_type,
		    vayu_hfi_vpu5_err_name(g_hfi_diag.error_type), g_hfi_diag.event_data2,
		    fault_core ? 1u : 0u);
		if (fault_core) {
			__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_FAULT, __ATOMIC_RELEASE);
			return EIO;
		}
		return g_hfi_fatal ? EIO : ETIMEDOUT;
	}
	if (!vayu_hfi_session_init_done((uint32_t *)g_packet, size, &session, &error, &properties) ||
	    error != 0u || session != g_session) {
		vayu_hfi_vpu5_record_msg_error(&g_hfi_diag, VAYU_HFI_STAGE_SESSION_INIT,
		    ((const uint32_t *)g_packet)[1], size, session, error);
		say("vayu-venus: vt: FAILED SESSION_INIT_DONE sid=%#x got=%#x msg_hdr=%#x size=%u "
		    "err=%#x(%s)\n", g_session, session, ((const uint32_t *)g_packet)[1], size,
		    error, vayu_hfi_vpu5_err_name(error));
		if (vayu_hfi_vpu5_should_fault_core(&g_hfi_diag, smmu_faults())) {
			__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_FAULT, __ATOMIC_RELEASE);
		}
		return EIO;
	}
	g_session_open = true;

	g_hfi_diag.stage = VAYU_HFI_STAGE_SET_PROPERTIES;
	pframes = cfg->keyframe_interval > 1u ? cfg->keyframe_interval - 1u :
	    (cfg->fps > 1u ? cfg->fps - 1u : 29u);

	if (cfg->dir == VAYU_VENUS_DIR_ENC) {
		/*
		 * Official SM8150 VPU5 (vayu-r-oss) encoder properties:
		 *   - NO 0x00001002 (UNCOMPRESSED_PLANE_ACTUAL_INFO)
		 *   - NO 0x02006007 (CONFIG_VENC_MAX_BITRATE)
		 *   - TARGET_BITRATE layer_id = 0xFF (MSM_VIDC_ALL_LAYER_ID)
		 *   - WORK_ROUTE = 2 + WORK_MODE = 2 + H.264/HEVC profile/level
		 */
		if (!hfi_property("vt frame_size_out", VAYU_HFI_VPU5_PROP_PARAM_FRAME_SIZE,
		    vayu_hfi_vpu5_session_frame_size((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_OUTPUT, cfg->width, cfg->height)) ||
		    !hfi_property("vt frame_size_in", VAYU_HFI_VPU5_PROP_PARAM_FRAME_SIZE,
		    vayu_hfi_vpu5_session_frame_size((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_INPUT, cfg->width, cfg->height)) ||
		    !hfi_property("vt nv12", VAYU_HFI_VPU5_PROP_PARAM_UNCOMP_FMT_SELECT,
		    vayu_hfi_vpu5_session_color_format((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_INPUT, VAYU_HFI_VPU5_COLOR_NV12)) ||
		    !hfi_property("vt fps", VAYU_HFI_VPU5_PROP_CONFIG_FRAME_RATE,
		    vayu_hfi_vpu5_session_frame_rate((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_OUTPUT, cfg->fps)) ||
		    !hfi_property("vt profile_level", VAYU_HFI_VPU5_PROP_PARAM_PROFILE_LEVEL_CURRENT,
		    vayu_hfi_vpu5_session_profile_level((uint32_t *)g_packet, packet_words, g_session,
		    codec)) ||
		    !hfi_property("vt rc", VAYU_HFI_VPU5_PROP_PARAM_VENC_RATE_CONTROL,
		    vayu_hfi_vpu5_session_rate_control((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_RC_VBR_CFR)) ||
		    !hfi_property("vt bitrate", VAYU_HFI_VPU5_PROP_CONFIG_VENC_TARGET_BITRATE,
		    vayu_hfi_vpu5_session_target_bitrate((uint32_t *)g_packet, packet_words, g_session,
		    g_bitrate)) ||
		    !hfi_property("vt idr_period", VAYU_HFI_VPU5_PROP_CONFIG_VENC_IDR_PERIOD,
		    vayu_hfi_vpu5_session_idr_period((uint32_t *)g_packet, packet_words, g_session, 1u)) ||
		    !hfi_property("vt intra_period", VAYU_HFI_VPU5_PROP_CONFIG_VENC_INTRA_PERIOD,
		    vayu_hfi_vpu5_session_intra_period((uint32_t *)g_packet, packet_words, g_session,
		    pframes, 0u)) ||
		    !hfi_property("vt sync_hdr", VAYU_HFI_VPU5_PROP_CONFIG_VENC_SYNC_SEQ_HDR,
		    vayu_hfi_vpu5_session_sync_hdr((uint32_t *)g_packet, packet_words, g_session, 1u)) ||
		    /* F47_01_VT_ENC_PROPS */
		    !hfi_property("vt work_route", VAYU_HFI_VPU5_PROP_PARAM_WORK_ROUTE,
		    vayu_hfi_vpu5_session_work_route((uint32_t *)g_packet, packet_words, g_session,
		    g_f47_cfg.work_route != 0u ? g_f47_cfg.work_route : VAYU_HFI_VPU5_WORK_ROUTE_2)) ||
		    !hfi_property("vt work_mode", VAYU_HFI_VPU5_PROP_PARAM_WORK_MODE,
		    vayu_hfi_vpu5_session_work_mode((uint32_t *)g_packet, packet_words, g_session,
		    g_f47_cfg.work_mode != 0u ? g_f47_cfg.work_mode : VAYU_HFI_VPU5_WORK_MODE_2)) ||
		    (g_f47_cfg.low_latency &&
		    !hfi_property("vt low_latency", VAYU_HFI_F47_PROP_PARAM_VENC_LOW_LATENCY,
		    vayu_hfi_f47_build_venc_low_latency((uint32_t *)g_packet, packet_words, g_session, true))) ||
		    (g_f47_cfg.core_usage && (
		    !hfi_property("vt vpe_rotation", VAYU_HFI_F47_PROP_PARAM_VPE_ROTATION,
		    vayu_hfi_f47_build_vpe_rotation((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_F47_ROTATE_NONE, VAYU_HFI_F47_FLIP_NONE)) ||
		    !hfi_property("vt operating_rate", VAYU_HFI_F47_PROP_CONFIG_OPERATING_RATE,
		    vayu_hfi_f47_build_operating_rate((uint32_t *)g_packet, packet_words, g_session, cfg->fps)) ||
		    !hfi_property("vt perf_mode", VAYU_HFI_F47_PROP_CONFIG_VENC_PERF_MODE,
		    vayu_hfi_f47_build_venc_perf_mode((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_F47_PERFMODE_MAX_QUALITY)) ||
		    !hfi_property("vt videocores_usage", VAYU_HFI_F47_PROP_CONFIG_VIDEOCORES_USAGE,
		    vayu_hfi_f47_build_videocores_usage((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_F47_CORE_ID_1))))) {
			venus_session_close();
			return EIO;
		}
	} else {
		/* Decoder Phase 1: force linear NV12 output (no UBWC). */
		uint32_t dec_wm = ((uint64_t)cfg->width * (uint64_t)cfg->height <= (1280ull * 720ull)) ?
		    VAYU_HFI_VPU5_WORK_MODE_1 : VAYU_HFI_VPU5_WORK_MODE_2;
		if (!hfi_property("vt dec_size_in", VAYU_HFI_VPU5_PROP_PARAM_FRAME_SIZE,
		    vayu_hfi_vpu5_session_frame_size((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_INPUT, cfg->width, cfg->height)) ||
		    !hfi_property("vt dec_size_out", VAYU_HFI_VPU5_PROP_PARAM_FRAME_SIZE,
		    vayu_hfi_vpu5_session_frame_size((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_OUTPUT, cfg->width, cfg->height)) ||
		    !hfi_property("vt dec_nv12", VAYU_HFI_VPU5_PROP_PARAM_UNCOMP_FMT_SELECT,
		    vayu_hfi_vpu5_session_color_format((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_BUF_OUTPUT, VAYU_HFI_VPU5_COLOR_NV12)) ||
		    !hfi_property("vt dec_work_route", VAYU_HFI_VPU5_PROP_PARAM_WORK_ROUTE,
		    vayu_hfi_vpu5_session_work_route((uint32_t *)g_packet, packet_words, g_session,
		    VAYU_HFI_VPU5_WORK_ROUTE_2)) ||
		    !hfi_property("vt dec_work_mode", VAYU_HFI_VPU5_PROP_PARAM_WORK_MODE,
		    vayu_hfi_vpu5_session_work_mode((uint32_t *)g_packet, packet_words, g_session,
		    dec_wm))) {
			venus_session_close();
			return EIO;
		}
	}

	if (!venus_buffer_requirements(req) ||
	    !venus_input_and_output(req) ||
	    !venus_internal_buffers(req) ||
	    !venus_session_start()) {
		bool fault_core = vayu_hfi_vpu5_should_fault_core(&g_hfi_diag, smmu_faults());
		bool sess_err = g_hfi_diag.sess_error || g_hfi_fatal;
		say("vayu-venus: vt: FAILED SESSION_OPEN sid=%#x %ux%u codec=%#x stage=%s "
		    "msg_hdr=%#x err=%#x(%s) data2=%#x core_fault=%u\n",
		    g_session, cfg->width, cfg->height, codec,
		    vayu_hfi_vpu5_stage_name(g_hfi_diag.stage), g_hfi_diag.msg_hdr,
		    g_hfi_diag.error_type, vayu_hfi_vpu5_err_name(g_hfi_diag.error_type),
		    g_hfi_diag.event_data2, fault_core ? 1u : 0u);
		venus_session_close();
		if (fault_core) {
			__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_FAULT, __ATOMIC_RELEASE);
			return EIO;
		}
		/* Session-scoped error: Venus core remains READY for subsequent sessions! */
		return sess_err ? EIO : ETIMEDOUT;
	}

	/* Reserve one reusable NV12 staging slice from pool for packed -> 128x32 repack. */
	if (cfg->dir == VAYU_VENUS_DIR_ENC && g_vpu5_m2 != 0u && g_input_n > 0u) {
		if (!pool_take(g_input[0].bytes, 4096u, &g_vt_stage.iova, &g_vt_stage.kva)) {
			venus_session_close();
			return ENOMEM;
		}
		g_vt_stage.bytes = g_input[0].bytes;
	}

	cfg->session_id = g_session;
	cfg->out_min_buf_bytes = g_output_n > 0u ? g_output[0].bytes : 0u;
	g_vt_cfg = *cfg;
	g_vt_session_active = true;
	return 0;
}

static int
vt_process_frame_locked(struct vayu_venus_frame *f)
{
	uint32_t packet_words = sizeof(g_packet) / 4u;
	uint32_t timeout_ms, size = 0;
	struct venus_buffer *in_buf, *out_buf = NULL;
	uint32_t hfi_flags = 0u, etb_filled_len;
	int err;

	if (vt_is_quiescing() ||
	    __atomic_load_n(&g_vt_state, __ATOMIC_ACQUIRE) != VAYU_VENUS_STATE_READY) {
		return ENODEV;
	}
	if (!g_vt_session_active || !g_session_started || g_input_n == 0u || g_output_n == 0u) {
		return ENODEV;
	}
	/* F41_07_VENUS_VT_KEYFRAME */
	if (vayu_venus_validate_frame(f, &g_vt_cfg, g_input[0].bytes, VAYU_VENUS_MAX_FRAME_BYTES) !=
	    VAYU_VENUS_VAL_OK) {
		return EINVAL;
	}

	/* F47_01_VT_INPUT_SLOT_CYCLE */
	timeout_ms = vayu_venus_clamp_timeout_ms(f->timeout_ms);
	vayu_hfi_f47_tracker_begin_frame(&g_f47_tr);
	{
		uint32_t in_slot = 0u;
		if (!vayu_hfi_f47_tracker_acquire_in_slot(&g_f47_tr, &in_slot) || in_slot >= g_input_n) {
			in_slot = 0u;
		}
		in_buf = &g_input[in_slot];
	}
	f->out_bytes = 0u;
	f->status = 0u;
	f->picture_type = 0u;
	f->out_width = g_vt_cfg.width;
	f->out_height = g_vt_cfg.height;
	g_vt_port_recfg = false;
	g_vt_recfg_w = 0u;
	g_vt_recfg_h = 0u;
	g_hfi_fatal = false;
	vayu_hfi_vpu5_diag_reset(&g_hfi_diag, VAYU_HFI_STAGE_ETB);
	etb_filled_len = f->in_bytes;

	if (f->in_bytes > 0u) {
		if (g_vt_cfg.dir == VAYU_VENUS_DIR_ENC && g_vpu5_m2 != 0u && g_nv12_geom.total_bytes != 0u) {
			uint32_t src_sy = f->in_stride_y != 0u ? f->in_stride_y :
			    (g_vt_cfg.stride_y != 0u ? g_vt_cfg.stride_y : g_vt_cfg.width);
			uint32_t src_suv = g_vt_cfg.stride_uv != 0u ? g_vt_cfg.stride_uv : src_sy;
			uint32_t src_sc = g_vt_cfg.scanlines != 0u ? g_vt_cfg.scanlines : g_vt_cfg.height;

			if (vayu_venus_vpu5_nv12_is_direct(src_sy, src_suv, src_sc, &g_nv12_geom) &&
			    f->in_bytes >= g_nv12_geom.total_bytes) {
				err = copyin((user_addr_t)f->in_ptr, (void *)in_buf->kva, (size_t)f->in_bytes);
				if (err != 0) {
					return err;
				}
				etb_filled_len = g_nv12_geom.total_bytes;
			} else {
				if (g_vt_stage.kva == 0 || f->in_bytes > g_vt_stage.bytes) {
					return EINVAL;
				}
				err = copyin((user_addr_t)f->in_ptr, (void *)g_vt_stage.kva, (size_t)f->in_bytes);
				if (err != 0) {
					return err;
				}
				if (!vayu_venus_vpu5_repack_nv12((uint8_t *)in_buf->kva, in_buf->bytes,
				    (const uint8_t *)g_vt_stage.kva, f->in_bytes,
				    src_sy, src_suv, src_sc, &g_nv12_geom)) {
					return EINVAL;
				}
				etb_filled_len = g_nv12_geom.total_bytes;
			}
			cache_clean(in_buf->kva, in_buf->bytes);
		} else {
			err = copyin((user_addr_t)f->in_ptr, (void *)in_buf->kva, (size_t)f->in_bytes);
			if (err != 0) {
				return err;
			}
			cache_clean(in_buf->kva, in_buf->bytes);
		}
	}
	uint32_t in_flags = f->flags;
	f->flags = 0u; /* F45-07: clear input request flags before writing output flags */
	if ((in_flags & VAYU_VENUS_FRAME_EOS) != 0u) {
		hfi_flags |= VAYU_HFI_BUFFERFLAG_EOS;
	}

	/* F47_01_VT_FTB_ETB_FBD: prime all g_output[] slots, exact 44B FTB + 64B ETB, full timeout diag */
	g_hfi_diag.stage = VAYU_HFI_STAGE_FTB;
	{
		uint32_t ftb_slots[VENUS_OUTPUT_MAX];
		uint32_t ftb_n = vayu_hfi_f47_tracker_collect_ftb_slots(&g_f47_tr, ftb_slots, VENUS_OUTPUT_MAX);

		for (uint32_t fi = 0u; fi < ftb_n; fi++) {
			uint32_t oi = ftb_slots[fi];
			struct vayu_hfi_f47_ftb_params fp;

			memset(&fp, 0, sizeof(fp));
			fp.session_id = g_session;
			fp.output_buffer_type = VAYU_HFI_F47_BUF_OUTPUT;
			fp.alloc_len = g_output[oi].bytes;
			fp.output_tag = oi;
			fp.packet_buffer = g_output[oi].iova;
			if (!hfi_command("VT FILL_BUFFER",
			    vayu_hfi_f47_build_ftb((uint32_t *)g_packet, packet_words, &fp), true)) {
				return EIO;
			}
			vayu_hfi_f47_tracker_mark_ftb_sent(&g_f47_tr, oi);
		}
		g_vt_out_primed = g_f47_tr.out_primed;
		g_vt_need_requeue = false;
	}

	g_hfi_diag.stage = VAYU_HFI_STAGE_ETB;
	if (g_vt_cfg.dir == VAYU_VENUS_DIR_ENC) {
		struct vayu_hfi_f47_etb_params ep;

		if ((in_flags & VAYU_VENUS_FRAME_KEYFRAME) != 0u) {
			(void)hfi_property("vt req_sync", VAYU_HFI_VPU5_PROP_CONFIG_VENC_REQ_SYNC_FRAME,
			    vayu_hfi_vpu5_session_request_sync_frame((uint32_t *)g_packet, packet_words, g_session));
		}
		memset(&ep, 0, sizeof(ep));
		ep.session_id = g_session;
		ep.timestamp_us = f->pts_us;
		ep.flags = hfi_flags;
		ep.alloc_len = in_buf->bytes;
		ep.filled_len = etb_filled_len;
		ep.input_tag = g_session_frames;
		ep.packet_buffer = in_buf->iova;
		if (!hfi_command("VT EMPTY_BUFFER",
		    vayu_hfi_f47_build_etb_uncompressed((uint32_t *)g_packet, packet_words, &ep), true)) {
			return EIO;
		}
	} else {
		if (!hfi_command("VT EMPTY_BUFFER_COMP",
		    vayu_hfi_vpu5_session_etb_compressed((uint32_t *)g_packet, packet_words,
		    g_session, f->pts_us, hfi_flags, 0u, in_buf->bytes, f->in_bytes, g_session_frames,
		    in_buf->iova), true)) {
			return EIO;
		}
	}

	g_hfi_diag.stage = VAYU_HFI_STAGE_FBD;
	if (!hfi_wait(HFI_MSG_SESSION_FILL_BUFFER, timeout_ms, &size)) {
		bool fault_core = vayu_hfi_vpu5_should_fault_core(&g_hfi_diag, smmu_faults());
		venus_f47_dump_timeout_diag("VT_FBD", g_session);
		f->status = g_hfi_diag.error_type;
		say("vayu-venus: vt: FAILED FBD wait sid=%#x msg_hdr=%#x err=%#x(%s) core_fault=%u\n",
		    g_session, g_hfi_diag.msg_hdr, g_hfi_diag.error_type,
		    vayu_hfi_vpu5_err_name(g_hfi_diag.error_type), fault_core ? 1u : 0u);
		if (fault_core) {
			__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_FAULT, __ATOMIC_RELEASE);
			return EIO;
		}
		return g_hfi_fatal ? EIO : ETIMEDOUT;
	}
	if (smmu_faults()) {
		__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_FAULT, __ATOMIC_RELEASE);
		return EIO;
	}

	if (g_vt_cfg.dir == VAYU_VENUS_DIR_ENC) {
		struct vayu_hfi_fill_done fbd;

		if (!vayu_hfi_session_fill_done((uint32_t *)g_packet, size, &fbd)) {
			return EIO;
		}
		f->status = fbd.error;
		f->picture_type = fbd.picture_type;
		if (fbd.error != 0u) {
			return EIO;
		}
		/* F47_01_VT_ENC_FBD_TRACK */
		{
			uint32_t fbd_slot = VENUS_OUTPUT_MAX;
			if (vayu_hfi_f47_tracker_on_fbd(&g_f47_tr, fbd.packet_buffer, fbd.error,
			    fbd.filled_len, &fbd_slot) && fbd_slot < g_output_n) {
				out_buf = &g_output[fbd_slot];
				g_vt_requeue_idx = fbd_slot;
				g_vt_need_requeue = true;
			}
		}
		if (out_buf == NULL || fbd.offset > out_buf->bytes ||
		    fbd.filled_len > out_buf->bytes - fbd.offset) {
			return EIO;
		}
		if (fbd.filled_len > f->out_capacity) {
			f->out_bytes = fbd.filled_len;
			return ENOSPC;
		}
		cache_invalidate(out_buf->kva, out_buf->bytes);
		if (fbd.filled_len > 0u) {
			err = copyout((const void *)(out_buf->kva + fbd.offset),
			    (user_addr_t)f->out_ptr, (size_t)fbd.filled_len);
			if (err != 0) {
				return err;
			}
		}
		f->out_bytes = fbd.filled_len;
		if ((fbd.picture_type & VAYU_HFI_PICTURE_IDR) != 0u) {
			f->flags |= VAYU_VENUS_FRAME_KEYFRAME;
		}
		if ((fbd.flags & VAYU_HFI_BUFFERFLAG_CODECCONFIG) != 0u) {
			f->flags |= VAYU_VENUS_FRAME_CSD;
		}
	} else {
		struct vayu_hfi_fill_done_uncomp fbd;

		if (!vayu_hfi_session_fill_done_uncompressed((uint32_t *)g_packet, size, &fbd)) {
			return EIO;
		}
		f->status = fbd.error;
		f->picture_type = fbd.picture_type;
		if (fbd.frame_width != 0u && fbd.frame_height != 0u) {
			f->out_width = fbd.frame_width;
			f->out_height = fbd.frame_height;
		}
		if (fbd.error != 0u) {
			return EIO;
		}
		/* F47_01_VT_DEC_FBD_TRACK */
		{
			uint32_t fbd_slot = VENUS_OUTPUT_MAX;
			if (vayu_hfi_f47_tracker_on_fbd(&g_f47_tr, fbd.packet_buffer, fbd.error,
			    fbd.filled_len, &fbd_slot) && fbd_slot < g_output_n) {
				out_buf = &g_output[fbd_slot];
				g_vt_requeue_idx = fbd_slot;
				g_vt_need_requeue = true;
			}
		}
		if (out_buf == NULL || fbd.offset > out_buf->bytes ||
		    fbd.filled_len > out_buf->bytes - fbd.offset) {
			return EIO;
		}
		if (fbd.filled_len > f->out_capacity) {
			f->out_bytes = fbd.filled_len;
			return ENOSPC;
		}
		cache_invalidate(out_buf->kva, out_buf->bytes);
		if (fbd.filled_len > 0u) {
			err = copyout((const void *)(out_buf->kva + fbd.offset),
			    (user_addr_t)f->out_ptr, (size_t)fbd.filled_len);
			if (err != 0) {
				return err;
			}
		}
		f->out_bytes = fbd.filled_len;
	}
	if (g_vt_port_recfg) {
		f->flags |= VAYU_VENUS_FRAME_PORT_RECFG;
		if (g_vt_recfg_w != 0u && g_vt_recfg_h != 0u) {
			f->out_width = g_vt_recfg_w;
			f->out_height = g_vt_recfg_h;
		}
	}

	g_session_frames++;
	return 0;
}

static int
venus_cdev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (g_vt_mode == 0 || g_vt_lock == NULL || vt_is_quiescing()) {
		return ENODEV;
	}
	return 0;
}

static int
venus_cdev_close(__unused dev_t dev, __unused int flags, __unused int type, struct proc *p)
{
	if (g_vt_lock == NULL || vt_is_quiescing()) {
		return 0;
	}
	lck_mtx_lock(g_vt_lock);
	if (g_vt_session_active && (g_vt_owner_proc == NULL || g_vt_owner_proc == p)) {
		venus_session_close();
		g_vt_out_primed = false;
		g_vt_need_requeue = false;
		__atomic_store_n(&g_vt_session_active, false, __ATOMIC_RELEASE);
		g_vt_owner_proc = NULL;
	}
	lck_mtx_unlock(g_vt_lock);
	return 0;
}

static int
venus_cdev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, struct proc *p)
{
	int err = 0;

	if (g_vt_mode == 0 || g_vt_lock == NULL) {
		return ENODEV;
	}

	if (cmd == VAYU_VENUS_IOC_GET_CAPS) {
		struct vayu_venus_caps *caps = (struct vayu_venus_caps *)data;

		memset(caps, 0, sizeof(*caps));
		caps->magic = VAYU_VENUS_MAGIC;
		caps->abi_version = VAYU_VENUS_ABI_VER;
		caps->state = __atomic_load_n(&g_vt_state, __ATOMIC_ACQUIRE);
		caps->codecs = VAYU_VENUS_CODEC_H264 | VAYU_VENUS_CODEC_HEVC;
		caps->dirs = VAYU_VENUS_DIR_ENC | VAYU_VENUS_DIR_DEC;
		caps->pixfmts = VAYU_VENUS_PIXFMT_NV12;
		caps->flags = VAYU_VENUS_CAP_POLL_ONLY | VAYU_VENUS_CAP_ANNEXB;
		caps->max_width = 1920u;
		caps->max_height = 2400u;
		caps->max_sessions = 1u;
		caps->pool_bytes = (uint32_t)(g_pool_bytes > UINT32_MAX ? UINT32_MAX : g_pool_bytes);
		caps->hw_version = g_vt_hw_version;
		caps->smmu_faults = __atomic_load_n(&g_vt_smmu_fault_cnt, __ATOMIC_RELAXED);
		caps->active_sessions = __atomic_load_n(&g_vt_session_active, __ATOMIC_ACQUIRE) ? 1u : 0u;
		strlcpy(caps->fw_version, g_vt_fw_version, sizeof(caps->fw_version));
		return 0;
	}

	if (vt_is_quiescing()) {
		return ENODEV;
	}

	lck_mtx_lock(g_vt_lock);
	switch (cmd) {
	case VAYU_VENUS_IOC_SESSION_OPEN:
		err = vt_session_open_locked((struct vayu_venus_session_cfg *)data);
		if (err == 0) {
			g_vt_owner_proc = p;
		}
		break;
	case VAYU_VENUS_IOC_SESSION_CLOSE: {
		struct vayu_venus_session_ctl *ctl = (struct vayu_venus_session_ctl *)data;

		if (!g_vt_session_active) {
			err = ENODEV;
			break;
		}
		if (vayu_venus_validate_ctl(ctl, g_vt_cfg.session_id) != VAYU_VENUS_VAL_OK) {
			err = EINVAL;
			break;
		}
		venus_session_close();
		g_vt_out_primed = false;
		g_vt_need_requeue = false;
		__atomic_store_n(&g_vt_session_active, false, __ATOMIC_RELEASE);
		g_vt_owner_proc = NULL;
		err = 0;
		break;
	}
	case VAYU_VENUS_IOC_PROCESS_FRAME:
		err = vt_process_frame_locked((struct vayu_venus_frame *)data);
		break;
	case VAYU_VENUS_IOC_FLUSH: {
		struct vayu_venus_session_ctl *ctl = (struct vayu_venus_session_ctl *)data;
		uint32_t sz = 0;

		if (!g_vt_session_active || !g_session_started) {
			err = ENODEV;
			break;
		}
		if (vayu_venus_validate_ctl(ctl, g_vt_cfg.session_id) != VAYU_VENUS_VAL_OK) {
			err = EINVAL;
			break;
		}
		if (!hfi_command("VT FLUSH",
		    vayu_hfi_session_flush((uint32_t *)g_packet, sizeof(g_packet) / 4u,
		    g_session, VAYU_HFI_FLUSH_ALL), true)) {
			err = EIO;
			break;
		}
		/* F47_01_VT_FLUSH_TRACK */
		vayu_hfi_f47_tracker_on_flush(&g_f47_tr);
		g_vt_out_primed = false;
		g_vt_need_requeue = false;
		if (!hfi_wait(VAYU_HFI_MSG_SESSION_FLUSH, 1000u, &sz)) {
			err = g_hfi_fatal ? EIO : ETIMEDOUT;
			break;
		}
		err = 0;
		break;
	}
	case VAYU_VENUS_IOC_RESET: {
		uint32_t sz = 0;

		if (g_vt_session_active || g_session_open) {
			venus_session_close();
			g_vt_session_active = false;
			g_vt_owner_proc = NULL;
		} else {
			pool_reset();
		}
		g_hfi_fatal = false;
		if (!g_firmware_up || !g_queues_ready) {
			__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_FAULT, __ATOMIC_RELEASE);
			err = ENODEV;
			break;
		}
		/* F46_08_VENUS_M2_RESET_IMGVER: IR.1.2 firmware rejects SYS_PING; probe IMAGE_VERSION instead */
		vayu_hfi_vpu5_diag_reset(&g_hfi_diag, VAYU_HFI_STAGE_RESET);
		if (!hfi_command("VT RESET IMAGE_VERSION",
		    vayu_hfi_sys_get_image_version((uint32_t *)g_packet, sizeof(g_packet) / 4u),
		    true) || !hfi_wait(HFI_MSG_SYS_PROPERTY_INFO, 500u, &sz)) {
			__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_FAULT, __ATOMIC_RELEASE);
			err = EIO;
			break;
		}
		__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_READY, __ATOMIC_RELEASE);
		err = 0;
		break;
	}
	default:
		err = ENOTTY;
		break;
	}
	lck_mtx_unlock(g_vt_lock);
	return err;
}

static const struct cdevsw venus_cdevsw = {
	.d_open = venus_cdev_open, .d_close = venus_cdev_close,
	.d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = venus_cdev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset,
	.d_select = eno_select, .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool
vt_register_dev(void)
{
	int major;

	if (g_vt_node_made) {
		return true;
	}
	g_vt_lock_grp = lck_grp_alloc_init("vayu-venus-vt", LCK_GRP_ATTR_NULL);
	if (g_vt_lock_grp == NULL) {
		say("vayu-venus: vt: FAILED: no lock group\n");
		return false;
	}
	g_vt_lock = lck_mtx_alloc_init(g_vt_lock_grp, LCK_ATTR_NULL);
	if (g_vt_lock == NULL) {
		say("vayu-venus: vt: FAILED: no mutex\n");
		return false;
	}
	major = cdevsw_add(-1, &venus_cdevsw);
	if (major < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666,
	    VAYU_VENUS_DEV_NAME) == NULL) {
		say("vayu-venus: vt: FAILED: cannot create %s\n", VAYU_VENUS_DEV_PATH);
		return false;
	}
	g_vt_node_made = true;
	say("vayu-venus: vt: %s (0666) ready (ABI v%u, poll-only, WRAPPER_INTR_MASK=0)\n",
	    VAYU_VENUS_DEV_PATH, VAYU_VENUS_ABI_VER);
	return true;
}

static void
venus_down(void)
{
	__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_OFF, __ATOMIC_RELEASE);
	if (g_power_up && venus_va != 0) {
		wr(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK, 0);
		hfi_irq_ack();
	}
	firmware_down();
	smmu_down();
	queues_free();
	pool_free();
	if (videoc_va != 0) {
		venus_power_down();
	}
	say("vayu-venus: 1: everything taken down\n");
}

/* ---- the panic path ------------------------------------------------------------------------------- */

void
vayu_venus_quiesce(void)
{
	char line[160];

	/* N03_VENUS_VT_QUIESCE: locklessly fence /dev/vayu-venus ioctls before HW teardown */
	__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_QUIESCING, __ATOMIC_RELEASE);
	if (!g_firmware_up && !g_smmu_on && !g_power_started) {
		return;
	}
	g_leaving = true;
	vayu_scm_quiescing();           /* the shutdown below is asked without the shared lock (vayu_scm.c) */
	loader_log_line("vayu-venus: quiesce: the kernel is on its way back to the loader");
	if (g_power_up && venus_va != 0) {
		wr(venus_va + WRAPPER_BASE + WRAPPER_INTR_MASK, 0);
		wr(venus_va + CPU_CS_BASE + CPU_CS_A2HSOFTINTCLR, 1);
		wr(venus_va + WRAPPER_BASE + WRAPPER_INTR_CLEAR, VENUS_INTR_ALL);
	}
	if (g_firmware_up) {
		uint64_t answer = ~0ull;
		int32_t result = venus_scm(g_scm_convention, SCM_PAS_SHUTDOWN, 1, venus.pas_id, 0, 0, &answer);

		g_firmware_up = false;
		snprintf(line, sizeof(line), "vayu-venus: quiesce: PAS shutdown: %d, answer %#llx", result, answer);
		loader_log_line(line);
	}
	if (g_smmu_match != ~0u) {
		smmu_down_quiesce();
		loader_log_line("vayu-venus: quiesce: the SMMU's match register and context put back");
	}
	/* F42_06_VENUS_MODE4_QUIESCE */
	if (venus_va != 0) {
		for (int i = (int)(sizeof(g_gdsc) / sizeof(g_gdsc[0])) - 1; i >= 0; i--) {
			if (g_wrapper_ours[i] && g_gdsc[i].ctrl != 0) {
				wr(venus_va + WRAPPER_BASE + g_gdsc[i].ctrl, g_wrapper_old[i]);
				g_wrapper_ours[i] = false;
			}
		}
	}
	if (vayu_venus_mmcc_deferred(g_pwr)) {
		/* Mode 4 panic/quiesce cut in reverse domain order (no poll, no sleep): AXI -> core -> GDSC */
		for (int dom = 2; dom >= 0; dom--) {
			int gcc_idx = dom == 2 ? 4 : (dom == 1 ? 3 : 2);
			int cc_idx = dom == 2 ? 4 : (dom == 1 ? 3 : 2);

			if (gcc_va != 0 && *g_gcc[gcc_idx].ours) {
				wr(gcc_va + g_gcc[gcc_idx].cbcr, rd(gcc_va + g_gcc[gcc_idx].cbcr) & ~1u);
				*g_gcc[gcc_idx].ours = false;
			}
			if (videoc_va != 0 && *g_cc[cc_idx].ours) {
				wr(videoc_va + g_cc[cc_idx].cbcr, rd(videoc_va + g_cc[cc_idx].cbcr) & ~1u);
				*g_cc[cc_idx].ours = false;
			}
			if (videoc_va != 0 && g_gdsc_ours[dom]) {
				if (g_gdsc[dom].hw_trigger) {
					wr(videoc_va + g_gdsc[dom].offset,
					    rd(videoc_va + g_gdsc[dom].offset) & ~(1u << 1));
				}
				wr(videoc_va + g_gdsc[dom].offset, rd(videoc_va + g_gdsc[dom].offset) | 1u);
				g_gdsc_ours[dom] = false;
			}
		}
		if (videoc_va != 0) {
			if (*g_cc[1].ours) {
				wr(videoc_va + g_cc[1].cbcr, rd(videoc_va + g_cc[1].cbcr) & ~1u);
				*g_cc[1].ours = false;
			}
			if (g_rcg_set) {
				wr(videoc_va + VIDEOC_IRIS_CFG, g_rcg_old);
				wr(videoc_va + VIDEOC_IRIS_CMD, rd(videoc_va + VIDEOC_IRIS_CMD) | VIDEOC_CMD_UPDATE);
				g_rcg_set = false;
			}
			if (g_pll0_ours) {
				wr(videoc_va + VIDEOC_PLL0 + PLL_MODE,
				    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) & ~PLL_OUTCTRL);
				wr(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL,
				    rd(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL) & ~PLL_OUT_MASK);
				wr(videoc_va + VIDEOC_PLL0 + PLL_OPMODE, PLL_STANDBY);
				g_pll0_ours = false;
			}
		}
		if (gcc_va != 0 && *g_gcc[1].ours) {
			wr(gcc_va + g_gcc[1].cbcr, rd(gcc_va + g_gcc[1].cbcr) & ~1u);
			*g_gcc[1].ours = false;
		}
		if (videoc_va != 0 && *g_cc[0].ours) {
			wr(videoc_va + g_cc[0].cbcr, rd(videoc_va + g_cc[0].cbcr) & ~1u);
			*g_cc[0].ours = false;
		}
		if (gcc_va != 0 && *g_gcc[0].ours) {
			wr(gcc_va + g_gcc[0].cbcr, rd(gcc_va + g_gcc[0].cbcr) & ~1u);
			*g_gcc[0].ours = false;
		}
		loader_log_line("vayu-venus: quiesce: mode 4 AXI, cores, GDSCs, PLL0, RCG, AHB cut (no poll); shared rails stay");
	} else {
		if (videoc_va != 0) {
			if (g_rcg_set) {
				wr(videoc_va + VIDEOC_IRIS_CFG, g_rcg_old);
				wr(videoc_va + VIDEOC_IRIS_CMD, rd(videoc_va + VIDEOC_IRIS_CMD) | VIDEOC_CMD_UPDATE);
				g_rcg_set = false;
			}
			if (g_pll0_ours) {
				wr(videoc_va + VIDEOC_PLL0 + PLL_MODE,
				    rd(videoc_va + VIDEOC_PLL0 + PLL_MODE) & ~PLL_OUTCTRL);
				wr(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL,
				    rd(videoc_va + VIDEOC_PLL0 + PLL_USER_CTL) & ~PLL_OUT_MASK);
				wr(videoc_va + VIDEOC_PLL0 + PLL_OPMODE, PLL_STANDBY);
				g_pll0_ours = false;
			}
			for (int i = (int)(sizeof(g_cc) / sizeof(g_cc[0])) - 1; i >= 0; i--) {
				if (*g_cc[i].ours) {
					wr(videoc_va + g_cc[i].cbcr, rd(videoc_va + g_cc[i].cbcr) & ~1u);
					*g_cc[i].ours = false;
				}
			}
			for (int i = (int)(sizeof(g_gdsc) / sizeof(g_gdsc[0])) - 1; i >= 0; i--) {
				if (g_gdsc_ours[i]) {
					if (g_gdsc[i].hw_trigger) {
						/* HW_CONTROL first, or the switch ignores SW_COLLAPSE (gdsc.c:222-241) */
						wr(videoc_va + g_gdsc[i].offset,
						    rd(videoc_va + g_gdsc[i].offset) & ~(1u << 1));
					}
					wr(videoc_va + g_gdsc[i].offset, rd(videoc_va + g_gdsc[i].offset) | 1u);
					g_gdsc_ours[i] = false;
				}
			}
			loader_log_line("vayu-venus: quiesce: PLL0, RCG, branches and GDSCs cut (no poll); the shared rails stay");
		}
		if (gcc_va != 0) {
			for (int i = (int)(sizeof(g_gcc) / sizeof(g_gcc[0])) - 1; i >= 0; i--) {
				if (*g_gcc[i].ours) {
					wr(gcc_va + g_gcc[i].cbcr, rd(gcc_va + g_gcc[i].cbcr) & ~1u);
					*g_gcc[i].ours = false;
				}
			}
		}
	}
	bcm_down();                     /* the video NoC/DDR votes, if M1 took any */
	loader_log_line("vayu-venus: quiesce: done");
}

/* ---- the thread ----------------------------------------------------------------------------------- */

static void
venus_thread(void *arg __unused, wait_result_t wr __unused)
{
	/* The firmware may be in /fw of the root, which is not mounted yet when this begins. */
	for (unsigned waited = 0; waited < 100 && rootvnode == NULLVP; waited++) {
		IOSleep(200);
	}
	if (!vayu_soc_check("vayu-venus: 1")) {
		say("vayu-venus: 1: FAILED: not vayu's shared memory/command database; nothing is touched\n");
		return;
	}
	/* N03_VENUS_VT_THREAD */
	if (g_vt_mode != 0) {
		if (venus_power_up() && queues_alloc() && pool_alloc() &&
		    smmu_up(g_shared_pa, g_shared_bytes, g_pool_pa, g_pool_bytes) &&
		    firmware_up() && venus_run() && hfi_exchange() && vt_register_dev()) {
			__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_READY, __ATOMIC_RELEASE);
			say("vayu-venus: vt: service active on %s; keeping Venus up until quiesce\n",
			    VAYU_VENUS_DEV_PATH);
			return;
		}
		say("vayu-venus: vt: FAILED to start service; tearing down cleanly\n");
		__atomic_store_n(&g_vt_state, VAYU_VENUS_STATE_FAULT, __ATOMIC_RELEASE);
		venus_down();
		return;
	}
	if (!step_m1()) {
		say("vayu-venus: 1: M1 failed; the power-down runs in reverse\n");
	}
	venus_down();
	say("vayu-venus: thread done\n");
	/* (returning ends the thread) */
}

void
vayu_venus_init(void)
{
	thread_t thread;
	bool have_venus27;

	if (g_inited) {
		return;
	}
	g_inited = true;
	/* N03_VENUS_VT_INIT + F43_06_VENUS_VT_UMBRELLA: vayu_i27_f43=1 implies vayu_venus_vt=1 (explicit =0 overrides) */
	if (!PE_parse_boot_argn("vayu_venus_vt", &g_vt_mode, sizeof(g_vt_mode)) && vayu_i27_f43_on()) {
		g_vt_mode = 1;
	}
	have_venus27 = PE_parse_boot_argn("vayu_venus27", &g_level, sizeof(g_level));
	PE_parse_boot_argn("vayu_venus_real", &g_real, sizeof(g_real));
	if (g_real > 2) {
		g_real = 2;
	}
	if (g_vt_mode != 0) {
		g_level = 2;
		g_hfi = 1;
		g_gdsc_mask |= 2;
		say("vayu-venus: vayu_venus_vt=%u: enabling /dev/vayu-venus VideoToolbox service mode\n",
		    g_vt_mode);
	} else if (!have_venus27) {
		if (g_real != 0) {
			g_level = 1;
			say("vayu-venus: vayu_venus_real=%u without vayu_venus27=: defaulting to level 1 (M1 + SMMU "
			    "stream family survey)\n", g_real);
		} else {
			return;
		}
	} else if (g_level == 0) {
		if (g_real != 0) {
			say("vayu-venus: vayu_venus27=0 explicit: Venus disabled despite vayu_venus_real=%u\n", g_real);
		}
		return;
	}
	if (g_level > 1) {
		if (g_level > 2) {
			say("vayu-venus: vayu_venus27=%u: the levels are 1 (M1) and 2 (M1+M2+M3); 2 is used\n",
			    g_level);
		}
		g_level = 2;
	}
	PE_parse_boot_argn("vayu_venus_hfi", &g_hfi, sizeof(g_hfi));
	if (g_real >= 2) {
		g_smmu_sid = VENUS_SID_VENDOR;
		g_smmu_sid_mask = VENUS_SID_MASK;
		say("vayu-venus: vayu_venus_real=2: the streams %#x/%#x are used (the vendor sm8150-vidc.dtsi's family, not "
		    "the live DT's %#x)\n", g_smmu_sid, g_smmu_sid_mask, VENUS_SID);
	}
	if (g_level >= 2 && g_hfi == 0) {
		/* an encode session is nothing but HFI: without the handshake's argument, M1 alone is what runs */
		say("vayu-venus: vayu_venus27=2 needs vayu_venus_hfi=1 for the handshake and M2/M3: level 1 is used\n");
		g_level = 1;
	}
	PE_parse_boot_argn("vayu_venus_wait", &g_wait_ms, sizeof(g_wait_ms));
	if (g_wait_ms < 100) {
		g_wait_ms = 100;
	}
	if (g_wait_ms > 30000) {
		g_wait_ms = 30000;
	}
	PE_parse_boot_argn("vayu_venus_secs", &g_secs, sizeof(g_secs));
	if (g_secs > 30) {
		g_secs = 30;
	}
	PE_parse_boot_argn("vayu_venus_rails", &g_rails, sizeof(g_rails));
	PE_parse_boot_argn("vayu_venus_level", &g_rail_level, sizeof(g_rail_level));
	if (g_rail_level == 0 || g_rail_level > 1024) {
		g_rail_level = 384;
	}
	PE_parse_boot_argn("vayu_venus_rate", &g_rate_mhz, sizeof(g_rate_mhz));
	if (g_rate_mhz != 200 && g_rate_mhz != 225 && g_rate_mhz != 300 && g_rate_mhz != 365 &&
	    g_rate_mhz != 432 && g_rate_mhz != 480) {
		say("vayu-venus: vayu_venus_rate=%u is not one of 200/225/300/365/432/480; 200 is used\n", g_rate_mhz);
		g_rate_mhz = 200;
	}
	PE_parse_boot_argn("vayu_venus_xo", &g_xo, sizeof(g_xo));
	PE_parse_boot_argn("vayu_venus_gdsc", &g_gdsc_mask, sizeof(g_gdsc_mask));
	g_gdsc_mask &= 7;
	if (g_gdsc_mask == 0) {
		g_gdsc_mask = 1;
	}
	if (g_level >= 2) {
		/* the encoder core's own GDSC; M1 alone leaves it as found */
		g_gdsc_mask |= 2;
	}
	PE_parse_boot_argn("vayu_venus_debug", &g_debug, sizeof(g_debug));
	PE_parse_boot_argn("vayu_venus_bcm", &g_bcm, sizeof(g_bcm));
	/* F42_06_VENUS_VT_PWR4_DEFAULTS */
	{
		bool have_pwr = PE_parse_boot_argn("vayu_venus_pwr", &g_pwr, sizeof(g_pwr));
		if (!have_pwr && g_vt_mode != 0) {
			g_pwr = VAYU_VENUS_POWER_GDSC_THEN_REST;
		}
	}
	if (g_pwr >= VAYU_VENUS_POWER_MODES) {
		say("vayu-venus: vayu_venus_pwr=%u is not one of 0..4; 0 (the k25 order) is used\n", g_pwr);
		g_pwr = VAYU_VENUS_POWER_LEGACY;
	}
	PE_parse_boot_argn("vayu_venus_memprot", &g_memprot, sizeof(g_memprot));
	if (g_memprot > 2) {
		say("vayu-venus: vayu_venus_memprot=%u is not 0/1/2; 0 (no call) is used\n", g_memprot);
		g_memprot = 0;
	}
	/* F43_06_VENUS_REGS_UMBRELLA: vayu_i27_f43=1 implies vayu_venus_regs=1 (explicit =0 overrides) */
	if (!PE_parse_boot_argn("vayu_venus_regs", &g_regs, sizeof(g_regs)) && vayu_i27_f43_on()) {
		g_regs = 1;
	}
	{
		bool have_voted = PE_parse_boot_argn("vayu_venus27_voted", &g_voted, sizeof(g_voted));
		if (!have_voted && (g_vt_mode != 0 || g_pwr == VAYU_VENUS_POWER_GDSC_THEN_REST)) {
			g_voted = 1u;
		}
	}
	if (g_level >= 2) {
		uint32_t codec = 1, width = g_width, height = g_height, fps = g_fps;
		uint32_t bitrate = g_bitrate, frame_ms = g_frame_ms, dump = g_dump;

		PE_parse_boot_argn("vayu_venus_codec", &codec, sizeof(codec));
		PE_parse_boot_argn("vayu_venus_width", &width, sizeof(width));
		PE_parse_boot_argn("vayu_venus_height", &height, sizeof(height));
		PE_parse_boot_argn("vayu_venus_fps", &fps, sizeof(fps));
		PE_parse_boot_argn("vayu_venus_bitrate", &bitrate, sizeof(bitrate));
		PE_parse_boot_argn("vayu_venus_frame_ms", &frame_ms, sizeof(frame_ms));
		PE_parse_boot_argn("vayu_venus_dump", &dump, sizeof(dump));
		g_codec = codec == 0 ? VAYU_HFI_CODEC_H264 : VAYU_HFI_CODEC_HEVC;
		if (width < 128 || width > 1920 || (width & 1) != 0) {
			say("vayu-venus: vayu_venus_width=%u is not 128..1920 even; 1920 is used\n", width);
			width = 1920;
		}
		if (height < 128 || height > 1080 || (height & 1) != 0) {
			say("vayu-venus: vayu_venus_height=%u is not 128..1080 even; 1080 is used\n", height);
			height = 1080;
		}
		if (fps < 1 || fps > 60) {
			say("vayu-venus: vayu_venus_fps=%u is not 1..60; 30 is used\n", fps);
			fps = 30;
		}
		if (bitrate < 64000 || bitrate > 100000000) {
			say("vayu-venus: vayu_venus_bitrate=%u is not 64000..100000000; 8000000 is used\n", bitrate);
			bitrate = 8000000;
		}
		if (frame_ms < 100 || frame_ms > 30000) {
			frame_ms = 3000;
		}
		g_width = width;
		g_height = height;
		g_fps = fps;
		g_bitrate = bitrate;
		g_frame_ms = frame_ms;
		g_dump = dump != 0;
	}
	/* F44_01_VENUS_NC_BOOTARG + F46_08_VENUS_M2_BOOTARG */
	PE_parse_boot_argn("vayu_venus_nc", &g_nc_req, sizeof(g_nc_req));
	PE_parse_boot_argn("vayu_venus_vpu5_m2", &g_vpu5_m2, sizeof(g_vpu5_m2));
	/* F47_01_BOOTARGS: opt-in single-variable VPU5 Frame 0+ encode knobs */
	{
		struct vayu_venus_f47_raw_args raw;

		memset(&raw, 0, sizeof(raw));
		(void)PE_parse_boot_argn("vayu_venus_f47", &raw.f47_umbrella, sizeof(raw.f47_umbrella));
		raw.has_mvs0_sw = PE_parse_boot_argn("vayu_venus_mvs0_sw", &raw.mvs0_sw, sizeof(raw.mvs0_sw));
		raw.has_core_usage = PE_parse_boot_argn("vayu_venus_core_usage", &raw.core_usage, sizeof(raw.core_usage));
		raw.has_work_mode = PE_parse_boot_argn("vayu_venus_work_mode", &raw.work_mode, sizeof(raw.work_mode));
		raw.has_work_route = PE_parse_boot_argn("vayu_venus_work_route", &raw.work_route, sizeof(raw.work_route));
		raw.has_out_ftb_min = PE_parse_boot_argn("vayu_venus_out_ftb_min", &raw.out_ftb_min, sizeof(raw.out_ftb_min));
		raw.has_recon_setbuf = PE_parse_boot_argn("vayu_venus_recon_setbuf", &raw.recon_setbuf, sizeof(raw.recon_setbuf));
		vayu_venus_f47_resolve_cfg(&raw, &g_f47_cfg);
		say("vayu-venus: F47-01: f47=%u mvs0_sw=%u core_usage=%u work_mode=%u low_lat=%u "
		    "work_route=%u out_ftb_min=%u recon_setbuf=%u\n",
		    g_f47_cfg.umbrella ? 1u : 0u, g_f47_cfg.mvs0_sw ? 1u : 0u,
		    g_f47_cfg.core_usage ? 1u : 0u, g_f47_cfg.work_mode,
		    g_f47_cfg.low_latency ? 1u : 0u, g_f47_cfg.work_route,
		    g_f47_cfg.out_ftb_min, g_f47_cfg.recon_setbuf ? 1u : 0u);
	}
	say("vayu-venus: vayu_venus27=%u real=%u hfi=%u nc=%u vpu5_m2=%u wait=%u secs=%u rails=%u level=%u rate=%u xo=%u gdsc=%#x debug=%#x "
	    "bcm=%u pwr=%u memprot=%u regs=%u voted=%u\n",
	    g_level, g_real, g_hfi, g_nc_req, g_vpu5_m2, g_wait_ms, g_secs, g_rails, g_rail_level, g_rate_mhz, g_xo, g_gdsc_mask, g_debug,
	    g_bcm, g_pwr, g_memprot, g_regs, g_voted);
	if (g_level >= 2) {
		say("vayu-venus: M2/M3: %s %ux%u at %u fps, %u bit/s, %u ms for one frame, dump %s, session %#x\n",
		    g_codec == VAYU_HFI_CODEC_HEVC ? "HEVC" : "H.264", g_width, g_height, g_fps,
		    g_bitrate, g_frame_ms, g_dump ? "on" : "off", g_session);
	}
	/*
	 * A powered island that the kernel cannot put down on its way back to the loader is the one thing this driver
	 * must not do: no slot, no power-up (as vayu_haptic.c).
	 */
	if (loader_quiesce_register("vayu_venus", vayu_venus_quiesce) != 0) {
		say("vayu-venus: no quiesce slot: the island could not be put down on the way out; nothing is touched\n");
		return;
	}
	if (kernel_thread_start(venus_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		say("vayu-venus: no thread; nothing is touched\n");
	}
}

VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, venus, vayu_venus_init);
