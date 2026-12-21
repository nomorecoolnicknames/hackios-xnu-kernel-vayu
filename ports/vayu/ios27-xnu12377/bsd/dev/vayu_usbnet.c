/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * The USB controller as UEFI left it (POCO X3 Pro, vayu, SM8150), bsd/dev/vayu_usbnet.c: a look, reading
 * only, at the DWC3 core and its QSCRATCH glue, the GCC USB clocks, the Synopsys femto HS PHY and the apps
 * SMMU.
 *
 * Origin: rb-k33 nbd d0e149d bsd/dev/vayu_usbnet.c (the 8796 line, b4-tree 6a36d992). Ported to xnu-12377 (A-K6):
 *  - only with vayu27=1 (the hook, bsd/dev/vayu_storage.c), and levels 2/3 only with usb_handover=1 as well: the
 *    8796 line's "usb_handover=1 alone is level 3" is gone, both are said;
 *  - the DMA area is A-K3's write-back RAM with cache maintenance (sys/vayu_dma_compat.h): vayu_dma_alloc below
 *    4 GiB, vayu_dma_sync_for_device/_for_cpu, no pmap_set_cache_attributes(WCOMB) -- the physical aperture of this
 *    kernel would keep a write-back alias of the rings. The rings are laid out so that no cache line is written by
 *    the CPU and the controller at once (sys/vayu_usbnet.h);
 *  - the quiesce is registered with the loader (loader_quiesce_register, sys/vayu_loader.h), not called by name;
 *  - printf() alone: every console line reaches the loader's log on this kernel (sweet_log_append, A-K1); the
 *    quiesce, with interrupts off, writes the loader's log directly.
 *
 * Why nothing is written at level 1: during the run the loader's UEFI USB stack drives this controller from its
 * own core (dwc3-msm, the same event buffers, endpoints and clocks), so a write here -- GEVNTCOUNT, DEPCMD, a clock
 * or a reset -- would take the controller away from it. Only 32-bit volatile reads are done. The SMMU scan
 * writes nothing either (no SMR/S2CR is claimed); it only reports what the boot chain set up.
 *
 * Boot-arg vayu_usbnet=1: one look 15 s after the start, another 45 s later, then the thread ends.
 *
 * vayu_usbnet=2 and =3 (which also need usb_handover=1) take the controller over instead: the
 * loader stops touching USB, and the kernel enumerates as a CDC-ECM device (2) and carries frames
 * between the host's usb0 and en2 (3). Above DWC3 that is bsd/dev/vayu_usbnet_ecm.c; the sequence
 * below is Linux's drivers/usb/dwc3, polled from one thread -- no interrupt is attached.
 *
 * Boot-arg vayu_usbnet_early_dma=1 (default 0), levels 2 and 3: the rings' 144 KiB below 4 GiB are reserved by a
 * STARTUP hook, as the surface pool reserves its slots (osfmk/arm64/vayu_mem.c:220), and not in dma_area() 30 s
 * after the thread starts, when nothing that large is left below 4 GiB on one cpu (run: "no 147456 contiguous bytes
 * below 4 GiB for the rings: 3"). The area is kept until dma_area() takes it and given back if the level's checks
 * in vayu_usbnet_init() never let the thread take the controller. If the earliest attempt finds nothing, the
 * reservation is retried at the end of kernel startup, and dma_area() itself tries USB_DMA_TRIES times. Off: one
 * attempt, in dma_area(), exactly as the base does it.
 *
 * Boot-arg vayu_usbnet_phy_lock=1 (default 0), levels 2 and 3: GUSB2PHYCFG0 is one register read and written by two
 * threads -- the event loop (event_loop(), no lock) and the frame paths under usbnet_lock
 * (vayu_usbnet_ecm.c:493) -- so the whole command sequence of vayu_usbnet_ep_cmd_rsc() runs under one lock: no
 * thread's restore of SUSPHY/ENBLSLPM can land between another's clear and its command (gadget.c:411-436). Off: no
 * lock at all, as the base.
 *
 * Boot-arg vayu_usb_idle_ms= (f15x's idle timer; absent or 0 is this base's 5 ms, the value 5..200), levels 2 and
 * 3: how long a quiet pass of event_loop() waits before GEVNTCOUNT is read again -- the interval in which a link
 * that came back is noticed. Off: the 5 ms, exactly as the base does it. Two i16-f15x error paths are here as well,
 * the 300 ms endpoint command (ep_cmd_rsc_run) and the five SETUP arms (vayu_usbnet_setup_arm): on a controller
 * that answers they change nothing.
 *
 * Where everything is:
 *   DWC3 core + glue  0x0a600000, 0x100000   vendor arch/arm64/boot/dts/qcom/sm8150-usb.dtsi:21-22;
 *                                           DWC3 regs at +0xc100.., QSCRATCH at +0xf8800,
 *                                           drivers/usb/dwc3/dwc3-msm.c:84
 *   GCC               0x00100000, 0x100000   vayu_qup_spi.c's GCC_PHYS; the USB registers from vendor
 *                                           drivers/clk/qcom/gcc-sm8150.c and sm8150-gdsc.dtsi:51-56
 *   HS PHY            0x088e2000, 0x1000     sm8150-usb.dtsi:141-144 (Synopsys femto PHY)
 *   apps SMMU         0x15000000, 0x100000   vayu_qup_spi.c's APPS_SMMU_PHYS/SIZE; the USB SID 0x140
 *                                           from sm8150-usb.dtsi:24 iommus = <&apps_smmu 0x140 0x0>
 * The controller is given physical addresses, as on 8796 (UEFI leaves SID 0x140 in bypass: level 1 says so).
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <sys/systm.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_dma_compat.h>
#include <sys/vayu_loader.h>
#include <sys/vayu_usbnet.h>
#include <sys/vayu_usbnet_mux.h> /* M01_USB_MUX */

extern kern_return_t thread_terminate(thread_t thread);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority,
    thread_t *new_thread);
extern void IOSleep(unsigned int milliseconds);
/* bsd/dev/vayu_usbnet_ecm.c: the two the loop below calls (sys/vayu_usbnet.h's list, said here as well). */
extern void vayu_usbnet_ecm_link(uint32_t state);
extern void vayu_usbnet_ecm_tick(void);

#define DWC3_PHYS               0x0a600000UL
#define DWC3_SIZE               0x100000UL
#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x100000UL
#define HSPHY_PHYS              0x088e2000UL
#define HSPHY_SIZE              0x1000UL
#define SMMU_PHYS               0x15000000UL
#define SMMU_SIZE               0x100000UL

#define GSBUSCFG0               0xc100
#define GSBUSCFG1               0xc104
#define GCTL                    0xc110
#define GSTS                    0xc118
#define GUCTL1                  0xc11c
#define GSNPSID                 0xc120
#define GUID                    0xc128
#define GUCTL                   0xc12c
#define GDBGLTSSM               0xc164
#define GUCTL2                  0xc19c
#define GUSB2PHYCFG0            0xc200
#define GUSB3PIPECTL0           0xc2c0
#define GHWPARAMS0              0xc140
#define GHWPARAMS8              0xc600
#define GFLADJ                  0xc630
#define GTXFIFOSIZ(n)           (0xc300 + 4 * (n))
#define GRXFIFOSIZ(n)           (0xc380 + 4 * (n))
#define GEVNTADRLO(n)           (0xc400 + 16 * (n))
#define GEVNTADRHI(n)           (0xc404 + 16 * (n))
#define GEVNTSIZ(n)             (0xc408 + 16 * (n))
#define GEVNTCOUNT(n)           (0xc40c + 16 * (n))
#define DCFG                    0xc700
#define DCTL                    0xc704
#define DEVTEN                  0xc708
#define DSTS                    0xc70c
#define DGCMDPAR                0xc710
#define DGCMD                   0xc714
#define DALEPENA                0xc720
#define DEP(n, o)               (0xc800 + 16 * (n) + (o))

#define QSCRATCH(o)             (0xf8800 + (o))
#define GENERAL_CFG             0x08
#define HS_PHY_CTRL             0x10
#define CGCTL                   0x28
#define SS_PHY_CTRL             0x30
#define PWR_EVNT_IRQ_STAT       0x58
#define PWR_EVNT_IRQ_MASK       0x5c

#define USB30_PRIM_BCR          0xf000
#define USB30_PRIM_GDSCR        0xf004
#define USB30_PRIM_MASTER_CBCR  0xf010
#define USB30_PRIM_SLEEP_CBCR   0xf014
#define USB30_PRIM_MOCK_UTMI_CBCR 0xf018
#define USB3_PRIM_PHY_AUX_CBCR  0xf050
#define USB3_PRIM_PHY_COM_AUX_CBCR 0xf054
#define USB3_PRIM_PHY_PIPE_CBCR 0xf058
#define CFG_NOC_USB3_PRIM_AXI_CBCR 0xf078
#define AGGRE_USB3_PRIM_AXI_CBCR 0xf07c
#define USB3_PRIM_CLKREF        0x8c008
#define USB3_SEC_CLKREF         0x8c028
#define QUSB2PHY_PRIM_BCR       0x12000

#define SMMU_SCR0               0x0
#define SMMU_ID0                0x20
#define SMMU_ID1                0x24
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define SMMU_CB_SCTLR           0x0
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TCR             0x30

static vm_offset_t dwc3, gcc, hsphy, smmu;

static inline uint32_t
rd(vm_offset_t base, vm_offset_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static void
dump(const char *name, vm_offset_t base, uint32_t from, uint32_t to)
{
	for (uint32_t o = from; o < to; o += 0x20) {
		printf("vayu-usbnet: %s +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", name, o, rd(base, o), rd(base, o + 4),
		    rd(base, o + 8), rd(base, o + 12), rd(base, o + 16), rd(base, o + 20), rd(base, o + 24), rd(base, o + 28));
	}
}

static void
gcc_cbcr(const char *name, vm_offset_t off)
{
	uint32_t value = rd(gcc, off);

	printf("vayu-usbnet: %s %08x %s\n", name, value, (value >> 31) ? "OFF" : "on");
}

/* The read-only SMR/S2CR scan of vayu_qup_spi.c: USFCFG/CLIENTPD when nothing matches. */
static void
smmu_sid(uint32_t sid)
{
	uint32_t scr0 = rd(smmu, SMMU_SCR0), id0 = rd(smmu, SMMU_ID0), id1 = rd(smmu, SMMU_ID1);
	uint32_t numsmrg = id0 & 0xff, pgshift = (id1 & (1u << 31)) ? 16 : 12;
	uint32_t numpage = 1u << (((id1 >> 28) & 7) + 1);
	bool exids = (scr0 & (1u << 3)) != 0, found = false;

	printf("vayu-usbnet: SMMU sCR0 %08x ID0 %08x (NUMSMRG %u, EXIDS %u) ID1 %08x (NUMCB %u)\n", scr0, id0,
	    numsmrg, (id0 >> 8) & 1, id1, id1 & 0xff);
	for (uint32_t i = 0; i < numsmrg; i++) {
		uint32_t smr = rd(smmu, SMMU_SMR(i)), s2cr = rd(smmu, SMMU_S2CR(i));
		bool valid = exids ? (s2cr & (1u << 10)) != 0 : (smr & (1u << 31)) != 0;
		uint32_t id = smr & 0xffff, mask = (smr >> 16) & (exids ? 0xffff : 0x7fff);

		if (!valid || ((sid ^ id) & ~mask & 0xffff) != 0) {
			continue;
		}
		found = true;
		uint32_t type = (s2cr >> 16) & 3, cb = s2cr & 0xff;
		printf("vayu-usbnet: SMMU SID %#x matches SMR%u %08x, S2CR %08x: %s, cb %u\n", sid, i, smr, s2cr,
		    type == 0 ? "TRANSLATE" : type == 1 ? "BYPASS" : type == 2 ? "FAULT" : "?", cb);
		if (type == 0 && ((numpage + cb + 1) << pgshift) <= SMMU_SIZE) {
			vm_offset_t cbase = smmu + ((numpage + cb) << pgshift);

			printf("vayu-usbnet: SMMU cb %u: sctlr %08x ttbr0 %08x_%08x tcr %08x\n", cb, rd(cbase, SMMU_CB_SCTLR),
			    rd(cbase, SMMU_CB_TTBR0 + 4), rd(cbase, SMMU_CB_TTBR0), rd(cbase, SMMU_CB_TCR));
		}
	}
	if (!found) {
		printf("vayu-usbnet: SMMU SID %#x: no valid SMR matches; sCR0.USFCFG %u (1 = fault, 0 = bypass), "
		    "CLIENTPD %u\n", sid, (scr0 >> 10) & 1, scr0 & 1);
	}
}

static void
look(unsigned when)
{
	uint32_t hwparams0 = 0, hwparams3 = 0, gsnpsid, gctl;

	printf("vayu-usbnet: look %u: DWC3 at %#lx, read only\n", when, DWC3_PHYS);
	printf("vayu-usbnet: GSBUSCFG0 %08x\n", rd(dwc3, GSBUSCFG0));
	printf("vayu-usbnet: GSBUSCFG1 %08x\n", rd(dwc3, GSBUSCFG1));
	gctl = rd(dwc3, GCTL);
	printf("vayu-usbnet: GCTL %08x\n", gctl);
	printf("vayu-usbnet: GUCTL1 %08x\n", rd(dwc3, GUCTL1));
	printf("vayu-usbnet: GSTS %08x\n", rd(dwc3, GSTS));
	gsnpsid = rd(dwc3, GSNPSID);
	printf("vayu-usbnet: GSNPSID %08x\n", gsnpsid);
	printf("vayu-usbnet: GUID %08x\n", rd(dwc3, GUID));
	printf("vayu-usbnet: GUCTL %08x\n", rd(dwc3, GUCTL));
	printf("vayu-usbnet: GDBGLTSSM %08x\n", rd(dwc3, GDBGLTSSM));
	printf("vayu-usbnet: GUCTL2 %08x\n", rd(dwc3, GUCTL2));
	printf("vayu-usbnet: GUSB2PHYCFG0 %08x\n", rd(dwc3, GUSB2PHYCFG0));
	printf("vayu-usbnet: GUSB3PIPECTL0 %08x\n", rd(dwc3, GUSB3PIPECTL0));
	for (unsigned i = 0; i < 8; i++) {
		uint32_t value = rd(dwc3, GHWPARAMS0 + 4 * i);

		if (i == 0) {
			hwparams0 = value;
		} else if (i == 3) {
			hwparams3 = value;
		}
		printf("vayu-usbnet: GHWPARAMS%u %08x\n", i, value);
	}
	printf("vayu-usbnet: GHWPARAMS8 %08x\n", rd(dwc3, GHWPARAMS8));
	printf("vayu-usbnet: GFLADJ %08x\n", rd(dwc3, GFLADJ));
	printf("vayu-usbnet: GSNPSID core id %04x (%s), revision %04x\n", gsnpsid >> 16,
	    (gsnpsid >> 16) == 0x5533 ? "DWC3" : (gsnpsid >> 16) == 0x3331 ? "DWC3.1" : "?", gsnpsid & 0xffff);
	printf("vayu-usbnet: GCTL.PRTCAPDIR %u (%s)\n", (gctl >> 12) & 3,
	    ((gctl >> 12) & 3) == 1 ? "host" : ((gctl >> 12) & 3) == 2 ? "device" : ((gctl >> 12) & 3) == 3 ? "otg" : "?");
	printf("vayu-usbnet: GHWPARAMS3 DWC3_NUM_EPS %u\n", (hwparams3 >> 18) & 0x1f);
	printf("vayu-usbnet: GHWPARAMS0 mode %u (%s)\n", hwparams0 & 7,
	    (hwparams0 & 7) == 0 ? "device" : (hwparams0 & 7) == 1 ? "host" : (hwparams0 & 7) == 2 ? "drd" : "?");

	printf("vayu-usbnet: GTXFIFOSIZ 0-7: %08x %08x %08x %08x %08x %08x %08x %08x\n", rd(dwc3, GTXFIFOSIZ(0)),
	    rd(dwc3, GTXFIFOSIZ(1)), rd(dwc3, GTXFIFOSIZ(2)), rd(dwc3, GTXFIFOSIZ(3)), rd(dwc3, GTXFIFOSIZ(4)),
	    rd(dwc3, GTXFIFOSIZ(5)), rd(dwc3, GTXFIFOSIZ(6)), rd(dwc3, GTXFIFOSIZ(7)));
	printf("vayu-usbnet: GTXFIFOSIZ 8-15: %08x %08x %08x %08x %08x %08x %08x %08x\n", rd(dwc3, GTXFIFOSIZ(8)),
	    rd(dwc3, GTXFIFOSIZ(9)), rd(dwc3, GTXFIFOSIZ(10)), rd(dwc3, GTXFIFOSIZ(11)), rd(dwc3, GTXFIFOSIZ(12)),
	    rd(dwc3, GTXFIFOSIZ(13)), rd(dwc3, GTXFIFOSIZ(14)), rd(dwc3, GTXFIFOSIZ(15)));
	printf("vayu-usbnet: GRXFIFOSIZ 0-2: %08x %08x %08x\n", rd(dwc3, GRXFIFOSIZ(0)), rd(dwc3, GRXFIFOSIZ(1)),
	    rd(dwc3, GRXFIFOSIZ(2)));

	for (unsigned i = 0; i < 4; i++) {
		printf("vayu-usbnet: GEVNT%u ADRLO %08x ADRHI %08x SIZ %08x COUNT %08x\n", i, rd(dwc3, GEVNTADRLO(i)),
		    rd(dwc3, GEVNTADRHI(i)), rd(dwc3, GEVNTSIZ(i)), rd(dwc3, GEVNTCOUNT(i)));
	}

	{
		uint32_t dcfg = rd(dwc3, DCFG), dctl = rd(dwc3, DCTL), dsts = rd(dwc3, DSTS);

		printf("vayu-usbnet: DCFG %08x (DEVADDR %u, SPEED %u)\n", dcfg, (dcfg >> 3) & 0x7f, dcfg & 7);
		printf("vayu-usbnet: DCTL %08x (RUN_STOP %u)\n", dctl, dctl >> 31);
		printf("vayu-usbnet: DEVTEN %08x\n", rd(dwc3, DEVTEN));
		printf("vayu-usbnet: DSTS %08x (CONNECTSPD %u %s, USBLNKST %u, DEVCTRLHLT %u)\n", dsts, dsts & 7,
		    (dsts & 7) == 0 ? "HS" : (dsts & 7) == 1 ? "FS" : (dsts & 7) == 4 ? "SS" : "?", (dsts >> 18) & 0xf,
		    (dsts >> 22) & 1);
		printf("vayu-usbnet: DGCMDPAR %08x\n", rd(dwc3, DGCMDPAR));
		printf("vayu-usbnet: DGCMD %08x\n", rd(dwc3, DGCMD));
		printf("vayu-usbnet: DALEPENA %08x\n", rd(dwc3, DALEPENA));
	}

	for (unsigned n = 0; n < 8; n++) {
		printf("vayu-usbnet: DEP%u PAR2 %08x PAR1 %08x PAR0 %08x CMD %08x\n", n, rd(dwc3, DEP(n, 0)),
		    rd(dwc3, DEP(n, 4)), rd(dwc3, DEP(n, 8)), rd(dwc3, DEP(n, 0xc)));
	}

	printf("vayu-usbnet: QSCRATCH GENERAL_CFG %08x\n", rd(dwc3, QSCRATCH(GENERAL_CFG)));
	printf("vayu-usbnet: QSCRATCH HS_PHY_CTRL %08x\n", rd(dwc3, QSCRATCH(HS_PHY_CTRL)));
	printf("vayu-usbnet: QSCRATCH CGCTL %08x\n", rd(dwc3, QSCRATCH(CGCTL)));
	printf("vayu-usbnet: QSCRATCH SS_PHY_CTRL %08x\n", rd(dwc3, QSCRATCH(SS_PHY_CTRL)));
	printf("vayu-usbnet: QSCRATCH PWR_EVNT_IRQ_STAT %08x\n", rd(dwc3, QSCRATCH(PWR_EVNT_IRQ_STAT)));
	printf("vayu-usbnet: QSCRATCH PWR_EVNT_IRQ_MASK %08x\n", rd(dwc3, QSCRATCH(PWR_EVNT_IRQ_MASK)));

	gcc_cbcr("USB30_PRIM_MASTER_CBCR", USB30_PRIM_MASTER_CBCR);
	gcc_cbcr("USB30_PRIM_SLEEP_CBCR", USB30_PRIM_SLEEP_CBCR);
	gcc_cbcr("USB30_PRIM_MOCK_UTMI_CBCR", USB30_PRIM_MOCK_UTMI_CBCR);
	gcc_cbcr("USB3_PRIM_PHY_AUX_CBCR", USB3_PRIM_PHY_AUX_CBCR);
	gcc_cbcr("USB3_PRIM_PHY_COM_AUX_CBCR", USB3_PRIM_PHY_COM_AUX_CBCR);
	gcc_cbcr("USB3_PRIM_PHY_PIPE_CBCR", USB3_PRIM_PHY_PIPE_CBCR);
	gcc_cbcr("CFG_NOC_USB3_PRIM_AXI_CBCR", CFG_NOC_USB3_PRIM_AXI_CBCR);
	gcc_cbcr("AGGRE_USB3_PRIM_AXI_CBCR", AGGRE_USB3_PRIM_AXI_CBCR);
	gcc_cbcr("USB3_PRIM_CLKREF", USB3_PRIM_CLKREF);
	gcc_cbcr("USB3_SEC_CLKREF", USB3_SEC_CLKREF);
	{
		uint32_t gdscr = rd(gcc, USB30_PRIM_GDSCR);

		printf("vayu-usbnet: USB30_PRIM_GDSCR %08x PWR_ON %u\n", gdscr, gdscr >> 31);
	}
	printf("vayu-usbnet: USB30_PRIM_BCR %08x\n", rd(gcc, USB30_PRIM_BCR));
	printf("vayu-usbnet: QUSB2PHY_PRIM_BCR %08x\n", rd(gcc, QUSB2PHY_PRIM_BCR));

	/* (the SMMU first: if a PHY read stalls the bus, its answer is in the log already) */
	if (when == 1) {
		smmu_sid(0x140);
	}
	dump("hsphy", hsphy, 0x00, 0x110);

	{
		uint32_t lo = rd(dwc3, GEVNTADRLO(0)), hi = rd(dwc3, GEVNTADRHI(0)), siz = rd(dwc3, GEVNTSIZ(0)) & 0xffff;

		if ((lo != 0 || hi != 0) && siz >= 4 && siz <= 65536) {
			printf("vayu-usbnet: UEFI event buffer 0 at %08x_%08x, %u bytes, not mapped\n", hi, lo, siz);
		}
	}
	printf("vayu-usbnet: look %u done, nothing written\n", when);
}

/* ---- levels 2 and 3: the controller taken from the loader ------------------------------------ */

#define USB_TAKE_WAIT_MS        3000    /* our patience with the loader's usb_given */
#define USB_TAKE_STEP_MS        10
#define USB_DMA_TRIES           5       /* vayu_usbnet_early_dma=: the attempts at the rings' area */
#define USB_DMA_RETRY_MS        200     /* ... and the wait between them */

/* The bits of the registers the sequence below reads and writes (drivers/usb/dwc3/core.h). */
#define DCTL_RUN_STOP           (1u << 31)
#define DCTL_CSFTRST            (1u << 30)
#define DSTS_DEVCTRLHLT         (1u << 22)
#define GCTL_PRTCAP_MASK        (3u << 12)
#define GCTL_PRTCAP_DEVICE      (2u << 12)
#define GUSB2PHYCFG_SUSPHY      (1u << 6)
#define GUSB2PHYCFG_ENBLSLPM    (1u << 8)
#define GUCTL1_TX_IPGAP_LINECHECK_DIS (1u << 28) /* sm8150.dtsi: snps,dis-tx-ipgap-linecheck-quirk */
#define DCFG_SPEED_MASK         0x7u
#define DCFG_DEVADDR_MASK       USB_DCFG_DEVADDR
#define DCFG_LPMCAP             (1u << 22)      /* DWC3_DCFG_LPM_CAP */
#define DCTL_HIRDTHRES_MASK     (0x1fu << 24)   /* DWC3_DCTL_HIRD_THRES_MASK */
#define DCTL_LPM_NYET_THRES_MASK (0xfu << 20)   /* DWC3_DCTL_LPM_ERRATA_MASK */
#define DCTL_U1U2_MASK          ((1u << 9) | (1u << 10) | (1u << 11) | (1u << 12))
#define USB_RECOVERY_GRACE_MS   3000u
#define USB_RECOVERY_MAX_MS     30000u
#define USB_RECOVERY_DETACH_MS  300u
#define USB_RECOVERY_MAX_TRIES  5u
#define USB_THREAD_PRI_STABLE   92              /* BASEPRI_PREEMPT */
#define DEVTEN_DISCONNECT       (1u << 0)
#define DEVTEN_USBRST           (1u << 1)
#define DEVTEN_CONNECTDONE      (1u << 2)
#define DEVTEN_ULSTCNG          (1u << 3)
#define GEVNTSIZ_INTMASK        (1u << 31)

/* A device event's type and an endpoint event's fields (core.h:1270-1334). */
#define DEVICE_EVENT_TYPE(raw)  (((raw) >> 8) & 0xf)
#define DEPEVT_PHYS(raw)        (((raw) >> 1) & 0x1f)
#define DEPEVT_EVENT(raw)       (((raw) >> 6) & 0xf)
#define DEPEVT_STATUS(raw)      (((raw) >> 12) & 0xf)
#define DEPEVT_PARAM(raw)       ((raw) >> 16)

static uint32_t usb_level;              /* vayu_usbnet=: what the thread was started for */
static uint32_t usb_idle_ms;            /* vayu_usb_idle_ms=: the loop's quiet interval, 5 ms unless given */
static uint32_t usb_unplugged_ms;       /* f38-i27: vayu_usb_unplugged_ms=200 only when !VBUS */
extern bool hakios_spmi_peek(uint16_t id, uint8_t reg, uint8_t *value) __attribute__((weak));
static bool
usb_vbus_present(void)
{
	static uint64_t last_ns;
	static bool cached = true;
	uint64_t now = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	if (last_ns != 0 && now - last_ns < 1000000000ULL) return cached;
	last_ns = now;
	if (hakios_spmi_peek == NULL) return true;
	uint8_t rt = 0;
	if (!hakios_spmi_peek(0x213, 0x10, &rt)) return true;
	cached = ((rt & 0x10u) != 0);
	return cached;
}
static uint32_t usb_delay = 30;         /* usbnet_delay=: seconds before the loader is asked */
static uint32_t usb_ip = 0x0a0b0002;    /* usbnet_ip=: 10.11.0.2, one uint32 */

static uint32_t usb_early_dma;          /* vayu_usbnet_early_dma=: the rings reserved at startup */
static uint32_t usb_phy_lock;           /* vayu_usbnet_phy_lock=: GUSB2PHYCFG0 under one lock */
static uint32_t usb_stable;             /* vayu_usb_stable=1: SM8150 quirks + safe EP0 + auto recovery */
static bool usb_dma_wanted;             /* ... and the level's checks passed: reserve the rings */
static bool usb_dma_reserved;           /* the startup hook has them: dma_area() takes them over */

static bool usb_was_addressed;          /* host assigned DEVADDR != 0 at least once */
static bool usb_recovery_armed;         /* waiting for host to enumerate after reset/disconnect */
static uint64_t usb_recovery_deadline;
static uint32_t usb_recovery_wait_ms;
static uint32_t usb_recovery_tries;
static uint32_t usb_recoveries_total;

static vm_offset_t usb_dma;             /* the rings: physically contiguous, write-back (sys/vayu_usbnet.h) */
static uint64_t usb_dma_pa;
static uint32_t usb_event_at;           /* the running offset in event buffer 0 */
static uint64_t usb_events;             /* how many events have been processed */
static uint32_t usb_link_state = 0xffffffffu;  /* the last USBLNKST said */
static volatile bool usb_taken;         /* this kernel has the controller: quiesce has work */
static volatile bool usb_quiesced;      /* ... and must not be touched any more */

uint32_t
vayu_usbnet_level(void)
{
	return usb_level;
}

bool
vayu_usbnet_stable(void)
{
	return usb_stable != 0;
}

uint32_t
vayu_usbnet_ip(void)
{
	return usb_ip;
}

uint64_t
vayu_usbnet_events(void)
{
	return usb_events;
}

uint32_t
vayu_usbnet_rd(vm_offset_t offset)
{
	return rd(dwc3, offset);
}

void
vayu_usbnet_wr(vm_offset_t offset, uint32_t value)
{
	*(volatile uint32_t *)(dwc3 + offset) = value;
}

/* Every write of the bring-up, in the log: what the loader's UEFI had set can be read from it. */
static void
reg_write_logged(const char *name, vm_offset_t offset, uint32_t value)
{
	uint32_t old = rd(dwc3, offset);

	*(volatile uint32_t *)(dwc3 + offset) = value;
	printf("vayu-usbnet: w %s %08x -> %08x\n", name, old, value);
}

/*
 * The rings: one physically contiguous piece of write-back RAM below 4 GiB (vayu_dma_alloc_contig_below4g, A-K3),
 * laid out in sys/vayu_usbnet.h so that every cache line is the CPU's or the controller's at any one time. The
 * layout is cut in 64-byte lines: a core whose line or writeback granule (CTR_EL0.DminLine, CWG) is larger would
 * write a neighbour back over what the controller put there, so this kernel does not start the controller on one.
 */
static bool
dma_line_ok(void)
{
	uint64_t ctr = __builtin_arm_rsr64("CTR_EL0");
	uint32_t dline = 4u << ((ctr >> 16) & 0xf), cwg = (uint32_t)((ctr >> 24) & 0xf);

	/* (CWG 0: not given, up to 2 KB by the architecture) */
	if (dline > USB_DMA_LINE || cwg == 0 || (4u << cwg) > USB_DMA_LINE) {
		printf("vayu-usbnet: CTR_EL0 %#llx: a cache line of %u bytes, writeback granule %u: the rings are cut "
		    "in %u-byte lines; not started\n", ctr, dline, cwg ? 4u << cwg : 2048u, USB_DMA_LINE);
		return false;
	}
	return true;
}

/*
 * One attempt at the rings' area, early (vayu_usbnet_early_dma=1). The area, once had, is kept for dma_area() and not
 * looked for a second time: another allocation beside it would only take the space it needs.
 */
static kern_return_t
dma_reserve_try(void)
{
	vm_size_t size = round_page(USB_DMA_SIZE);
	vm_offset_t va = 0;
	uint64_t pa = 0;
	kern_return_t kr = vayu_dma_alloc_contig_below4g(size, &va, &pa);

	if (kr != KERN_SUCCESS) {
		return kr;
	}
	usb_dma = va;
	usb_dma_pa = pa;
	usb_dma_reserved = true;
	printf("vayu-usbnet: the rings reserved at startup: %lu bytes at %#lx, physical %#llx\n", (unsigned long)size,
	    (unsigned long)va, pa);
	return KERN_SUCCESS;
}

/*
 * vayu_usbnet_early_dma=1: the area as early as the surface pool reserves its slots (osfmk/arm64/vayu_mem.c:220) --
 * before IOKit, the root and the root/COW/GEM allocations, which is what leaves a 30 s late dma_area() without
 * 144 KiB below 4 GiB. This hook also reads vayu_usbnet_phy_lock: both arguments are in place before the first
 * endpoint command (the thread starts long after this rank).
 */
static void
usbnet_dma_reserve(void)
{
	uint32_t level = 0, on = 0;
	kern_return_t kr;

	PE_parse_boot_argn("vayu_usbnet_phy_lock", &usb_phy_lock, sizeof(usb_phy_lock));
	if (!PE_parse_boot_argn("vayu_usbnet_early_dma", &usb_early_dma, sizeof(usb_early_dma)) || usb_early_dma == 0) {
		return;
	}
	PE_parse_boot_argn("vayu_usbnet", &level, sizeof(level));
	PE_parse_boot_argn("vayu27", &on, sizeof(on));
	if (!on || level < 2) {
		printf("vayu-usbnet: vayu_usbnet_early_dma=1 needs vayu27=1 and vayu_usbnet=2 or 3: no reservation\n");
		return;
	}
	if (!dma_line_ok()) {
		return;
	}
	usb_dma_wanted = true;
	kr = dma_reserve_try();
	if (kr != KERN_SUCCESS) {
		printf("vayu-usbnet: no %lu contiguous bytes below 4 GiB at the start (%d): tried again at the end of "
		    "startup\n", (unsigned long)round_page(USB_DMA_SIZE), kr);
	}
}
STARTUP(KTRACE, STARTUP_RANK_FIRST, usbnet_dma_reserve);

/*
 * ... and at the end of kernel startup, the memory below 4 GiB having been given back and taken on meanwhile: the
 * waits between the attempts block (delay_for_interval() -> thread_block()), which the first rank cannot do -- the
 * scheduler comes after it (kern/startup.h).
 */
static void
usbnet_dma_reserve_retry(void)
{
	if (!usb_dma_wanted || usb_dma_reserved) {
		return;
	}
	for (uint32_t tries = USB_DMA_TRIES; tries > 1; tries--) {
		delay_for_interval(USB_DMA_RETRY_MS, NSEC_PER_MSEC);
		if (dma_reserve_try() == KERN_SUCCESS) {
			return;
		}
	}
	printf("vayu-usbnet: no %lu contiguous bytes below 4 GiB by the end of startup either: dma_area() tries again\n",
	    (unsigned long)round_page(USB_DMA_SIZE));
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, usbnet_dma_reserve_retry);

/* The reserved area given back: vayu_usbnet_init() found that no thread will take the controller. */
static void
dma_unreserve(void)
{
	if (!usb_dma_reserved) {
		return;
	}
	printf("vayu-usbnet: the rings reserved at startup given back: %lu bytes, the controller is left alone\n",
	    (unsigned long)round_page(USB_DMA_SIZE));
	vayu_dma_free(usb_dma, round_page(USB_DMA_SIZE));
	usb_dma = 0;
	usb_dma_pa = 0;
	usb_dma_reserved = false;
}

static bool
dma_area(void)
{
	vm_size_t size = round_page(USB_DMA_SIZE);
	vm_offset_t va = 0;
	uint64_t pa = 0;
	kern_return_t kr = KERN_NO_SPACE;
	uint32_t tries = usb_early_dma != 0 ? USB_DMA_TRIES : 1;

	if (usb_dma_reserved) {
		usb_dma_reserved = false;       /* (the startup hook's area, taken as it is) */
		printf("vayu-usbnet: the rings: %lu bytes at %#lx, physical %#llx, reserved at startup, write-back "
		    "(synced by hand)\n", (unsigned long)size, (unsigned long)usb_dma, usb_dma_pa);
		return true;
	}
	if (!dma_line_ok()) {
		return false;
	}
	while (tries-- != 0) {
		kr = vayu_dma_alloc_contig_below4g(size, &va, &pa);
		if (kr == KERN_SUCCESS) {
			usb_dma = va;
			usb_dma_pa = pa;
			printf("vayu-usbnet: the rings: %lu bytes at %#lx, physical %#llx, write-back (synced by hand)\n",
			    (unsigned long)size, (unsigned long)usb_dma, pa);
			return true;
		}
		if (tries != 0) {
			delay_for_interval(USB_DMA_RETRY_MS, NSEC_PER_MSEC);
		}
	}
	printf("vayu-usbnet: no %lu contiguous bytes below 4 GiB for the rings: %d\n", (unsigned long)size, kr);
	return false;
}

vm_offset_t
vayu_usbnet_dma_va(vm_offset_t offset)
{
	return usb_dma + offset;
}

uint64_t
vayu_usbnet_dma_pa(vm_offset_t offset)
{
	return usb_dma_pa + offset;
}

/* [offset, offset + len) of the area out to memory, whole lines (they are laid out a line each) */
void
vayu_usbnet_for_device(vm_offset_t offset, vm_size_t len)
{
	vm_offset_t start = offset & ~(vm_offset_t)(USB_DMA_LINE - 1);
	vm_offset_t end = (offset + (len ? len : 1) + USB_DMA_LINE - 1) & ~(vm_offset_t)(USB_DMA_LINE - 1);

	if (end > USB_DMA_SIZE || !vayu_dma_sync_for_device(usb_dma + start, end - start)) {
		panic("vayu-usbnet: sync for the device of %#lx+%#lx", (unsigned long)offset, (unsigned long)len);
	}
}

/* the controller's bytes in [offset, offset + len) seen: whole lines, none of which the CPU wrote since */
void
vayu_usbnet_for_cpu(vm_offset_t offset, vm_size_t len)
{
	vm_offset_t start = offset & ~(vm_offset_t)(USB_DMA_LINE - 1);
	vm_offset_t end = (offset + (len ? len : 1) + USB_DMA_LINE - 1) & ~(vm_offset_t)(USB_DMA_LINE - 1);

	if (end > USB_DMA_SIZE || !vayu_dma_sync_for_cpu(usb_dma + start, end - start)) {
		panic("vayu-usbnet: sync for the CPU of %#lx+%#lx", (unsigned long)offset, (unsigned long)len);
	}
}

void
vayu_usbnet_trb(vm_offset_t trb, uint64_t buffer_pa, uint32_t size, uint32_t ctrl)
{
	volatile struct vayu_usbnet_trb *entry = (volatile struct vayu_usbnet_trb *)vayu_usbnet_dma_va(trb);

	entry->bpl = (uint32_t)buffer_pa;
	entry->bph = (uint32_t)(buffer_pa >> 32);
	entry->size = size;
	entry->ctrl = ctrl & ~USB_TRB_HWO;
	vayu_usbnet_for_device(trb, sizeof(*entry));
	if ((ctrl & USB_TRB_HWO) != 0) {
		/* (the line is out of the cache now: this store brings it back, with the three words above) */
		entry->ctrl = ctrl;
		vayu_usbnet_for_device(trb, sizeof(*entry));
	}
}

void
vayu_usbnet_trb_read(vm_offset_t trb, uint32_t *ctrl, uint32_t *size)
{
	volatile struct vayu_usbnet_trb *entry = (volatile struct vayu_usbnet_trb *)vayu_usbnet_dma_va(trb);

	vayu_usbnet_for_cpu(trb, sizeof(*entry));
	*ctrl = entry->ctrl;
	__asm__ volatile ("dmb oshld" ::: "memory");    /* (the size the controller wrote with HWO) */
	*size = entry->size;
}

/*
 * One endpoint command, polled to completion: gadget.c:397 dwc3_send_gadget_ep_cmd. In high speed
 * SUSPHY and ENBLSLPM hold endpoint commands off, so they are lifted for the command and put back
 * after it (gadget.c:411-436). The resource index a STARTTRANSFER is answered with is what
 * UPDATETRANSFER and ENDTRANSFER want back (core.h:475-505).
 */
int
vayu_usbnet_ep_cmd(unsigned int phys, uint32_t cmd, uint32_t param0, uint32_t param1, uint32_t param2)
{
	return vayu_usbnet_ep_cmd_rsc(phys, cmd, param0, param1, param2, NULL);
}

/*
 * GUSB2PHYCFG0 is read and written by two threads (vayu_usbnet_phy_lock=1): the event loop's ep0 commands and the
 * frame paths', which hold usbnet_lock (vayu_usbnet_ecm.c:493) -- that one does not cover the event loop, so the
 * register's read-modify-write is serialized here, where every writer comes through. A lock of its own and not
 * usbnet_lock: vayu_usbnet.c owns the register and cannot take the ECM side's lock (that would be the reverse order
 * of the two and one deadlock away). Held over the whole sequence, command included: SUSPHY/ENBLSLPM stay clear for
 * it, as gadget.c:411-436 has them, and no other thread's restore lands in the middle of this one's.
 */
static LCK_GRP_DECLARE(usbnet_phy_lck_grp, "vayu-usbnet-phy");
static LCK_MTX_DECLARE(usbnet_phy_lock, &usbnet_phy_lck_grp);

static int
ep_cmd_rsc_run(unsigned int phys, uint32_t cmd, uint32_t param0, uint32_t param1, uint32_t param2, uint32_t *rsc)
{
	uint32_t cfg = rd(dwc3, GUSB2PHYCFG0), saved = 0, reg = 0;
	bool done = false;

	if ((cfg & GUSB2PHYCFG_SUSPHY) != 0) {
		saved |= GUSB2PHYCFG_SUSPHY;
		cfg &= ~GUSB2PHYCFG_SUSPHY;
	}
	if ((cfg & GUSB2PHYCFG_ENBLSLPM) != 0) {
		saved |= GUSB2PHYCFG_ENBLSLPM;
		cfg &= ~GUSB2PHYCFG_ENBLSLPM;
	}
	if (saved != 0) {
		vayu_usbnet_wr(GUSB2PHYCFG0, cfg);
		if (usb_stable != 0) {
			/* sm8150.dtsi snps,dis_u2_susphy_quirk + snps,dis_enblslpm_quirk: keep clear permanently */
			saved = 0;
		}
	}
	vayu_usbnet_wr(DEP(phys, 8), param0);
	vayu_usbnet_wr(DEP(phys, 4), param1);
	vayu_usbnet_wr(DEP(phys, 0), param2);
	if ((cmd & 0xf) == USB_DEPCMD_UPDATETRANSFER) {
		/* the no-response form (gadget.c:452): the TRB cache is updated, nothing is waited for */
		vayu_usbnet_wr(DEP(phys, 0xc), cmd & ~USB_DEPCMD_CMDIOC);
		if (saved != 0) {
			vayu_usbnet_wr(GUSB2PHYCFG0, cfg | saved);
		}
		if (rsc != NULL) {
			*rsc = 0;
		}
		return 0;
	}
	vayu_usbnet_wr(DEP(phys, 0xc), cmd | USB_DEPCMD_CMDACT);
	/* f15x: 300 ms (100 us x 100, then 1 ms x 300) like Linux dwc3_send_gadget_ep_cmd */
	for (unsigned int i = 0; i < 400; i++) {
		reg = rd(dwc3, DEP(phys, 0xc));
		if ((reg & USB_DEPCMD_CMDACT) == 0) {
			done = true;
			break;
		}
		delay(i < 100 ? 100 : 1000);
	}
	if (saved != 0) {
		vayu_usbnet_wr(GUSB2PHYCFG0, cfg | saved);
	}
	if (!done) {
		printf("vayu-usbnet: ep%u: command %#x does not complete in 300 ms\n", phys, cmd & 0xf);
		return 0x10;
	}
	if (rsc != NULL) {
		*rsc = USB_DEPCMD_GET_RSC(reg);
	}
	if (((reg >> 12) & 0xf) != 0) {
		printf("vayu-usbnet: ep%u: command %#x: status %u\n", phys, cmd & 0xf, (reg >> 12) & 0xf);
		return (int)((reg >> 12) & 0xf);
	}
	return 0;
}

int
vayu_usbnet_ep_cmd_rsc(unsigned int phys, uint32_t cmd, uint32_t param0, uint32_t param1, uint32_t param2,
    uint32_t *rsc)
{
	int result;

	if (usb_phy_lock == 0 && usb_stable == 0) {
		return ep_cmd_rsc_run(phys, cmd, param0, param1, param2, rsc);
	}
	lck_mtx_lock(&usbnet_phy_lock);
	result = ep_cmd_rsc_run(phys, cmd, param0, param1, param2, rsc);
	lck_mtx_unlock(&usbnet_phy_lock);
	return result;
}

int
vayu_usbnet_ep_config(unsigned int phys, uint32_t type, uint32_t maxpacket, uint32_t fifo, uint32_t binterval,
    bool xfer_in_progress, uint32_t action)
{
	uint32_t param0, param1;

	param0 = ((type & 3) << 1) | ((maxpacket & 0x7ff) << 3) | ((fifo & 0x1f) << 17) | ((action & 3) << 30);
	param1 = USB_DEPCFG_XFER_COMPLETE_EN | USB_DEPCFG_XFER_NOT_READY_EN | ((phys & 0x1f) << 25);
	if (xfer_in_progress) {
		param1 |= USB_DEPCFG_XFER_IN_PROGRESS_EN;
	}
	if (binterval != 0) {
		param1 |= ((binterval - 1) & 0xff) << 16;
	}
	return vayu_usbnet_ep_cmd(phys, USB_DEPCMD_SETEPCONFIG, param0, param1, 0);
}

static uint32_t ep0_setup_rsc;
static bool ep0_setup_active;

void
vayu_usbnet_setup_done(void)
{
	ep0_setup_active = false;
	if (usb_stable != 0) {
		ep0_setup_rsc = 0;
	}
}

void
vayu_usbnet_setup_arm(void)
{
	uint64_t trb = vayu_usbnet_dma_pa(USB_DMA_EP0_TRB);
	int error = 0;

	if (usb_stable != 0) {
		if (ep0_setup_active) {
			uint32_t ctrl = 0, sz = 0;

			vayu_usbnet_trb_read(USB_DMA_EP0_TRB, &ctrl, &sz);
			if ((ctrl & USB_TRB_HWO) != 0 && ((ctrl >> 4) & 0x3f) == USB_TRBCTL_CONTROL_SETUP) {
				/* Live CONTROL_SETUP TRB survives USB Reset; never overwrite or double-arm */
				return;
			}
			ep0_setup_active = false;
			ep0_setup_rsc = 0;
		}
		for (unsigned int attempt = 0; attempt < 5; attempt++) {
			uint32_t rsc = 0;

			vayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 8,
			    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC |
			    USB_TRB_TYPE(USB_TRBCTL_CONTROL_SETUP));
			error = vayu_usbnet_ep_cmd_rsc(USB_EP_EP0OUT, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32),
			    (uint32_t)trb, 0, &rsc);
			if (error == 0) {
				ep0_setup_rsc = rsc;
				ep0_setup_active = true;
				return;
			}
			/* Never issue ENDTRANSFER(rsc=0) (f24 hang) and never guess rsc=1 on EP0OUT */
			if (ep0_setup_rsc != 0) {
				vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM |
				    USB_DEPCMD_CMDIOC | USB_DEPCMD_PARAM(ep0_setup_rsc), 0, 0, 0);
				ep0_setup_rsc = 0;
				delay(1000);
			} else {
				delay(500);
			}
		}
		printf("vayu-usbnet: ep0: SETUP STARTTRANSFER failed (%d); core recovery armed\n", error);
		return;
	}

	/* f24: DWC3 EP0 OUT validly uses rsc 0; ENDTRANSFER any active SETUP before re-arming */
	if (ep0_setup_active && ep0_setup_rsc != 0) {
		vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM |
		    USB_DEPCMD_CMDIOC | USB_DEPCMD_PARAM(ep0_setup_rsc), 0, 0, 0);
		delay(100);
		ep0_setup_active = false;
	}
	for (unsigned int attempt = 0; attempt < 5; attempt++) {
		uint32_t rsc = 0;
		vayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 8,
		    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_SETUP));
		error = vayu_usbnet_ep_cmd_rsc(USB_EP_EP0OUT, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32),
		    (uint32_t)trb, 0, &rsc);
		if (error == 0) {
			ep0_setup_rsc = rsc;
			ep0_setup_active = true;
			return;
		}
		vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM |
		    USB_DEPCMD_CMDIOC | USB_DEPCMD_PARAM(ep0_setup_rsc ? ep0_setup_rsc : 1), 0, 0, 0);
		vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
		vayu_usbnet_ep_cmd(USB_EP_EP0IN, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
		delay(200);
	}
	printf("vayu-usbnet: ep0: the SETUP transfer cannot be started (%d); event loop keeps trying\n", error);
}

static bool
wait_bits(vm_offset_t offset, uint32_t mask, bool set, unsigned int ms)
{
	for (unsigned int i = 0; i < ms; i++) {
		if (((rd(dwc3, offset) & mask) != 0) == set) {
			return true;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

/* The loader's half of the handover (xnuloader/loader.c: kernel_live's usb_take/usb_given). */
static bool
usb_handover(void)
{
	unsigned int waited;

	loader_live_usb_take_set(1);
	__builtin_arm_dsb(0xf);
	for (waited = 0; waited < USB_TAKE_WAIT_MS; waited += USB_TAKE_STEP_MS) {
		if (loader_live_usb_given() != 0) {
			printf("vayu-usbnet: the loader gave USB up after %u ms\n", waited);
			return true;
		}
		delay_for_interval(USB_TAKE_STEP_MS, NSEC_PER_MSEC);
	}
	printf("vayu-usbnet: the loader did not give USB up in 3 s (an older loader?): left alone\n");
	loader_live_usb_take_set(0);
	return false;
}

static bool
dwc3_endpoints(void)
{
	/* (gadget.c:639 dwc3_gadget_start_config: XferRscIdx 0, then a resource for every ep) */
	if (vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_DEPSTARTCFG, 0, 0, 0) != 0) {
		printf("vayu-usbnet: DEPSTARTCFG failed\n");
		return false;
	}
	/* EP0 OUT and IN: control, 64-byte packets (dwc3_gadget_set_ep_config, gadget.c:670) */
	if (vayu_usbnet_ep_config(USB_EP_EP0OUT, USB_DEPCFG_TYPE_CONTROL, 64, 0, 0, false, 0) != 0 ||
	    vayu_usbnet_ep_config(USB_EP_EP0IN, USB_DEPCFG_TYPE_CONTROL, 64, 0, 0, false, 0) != 0) {
		printf("vayu-usbnet: ep0 cannot be configured\n");
		return false;
	}
	/* one transfer resource per endpoint, once until the next core reset (gadget.c:742-752): ep0 and
	 * the ECM function's 3, 4, 5 (and 2, unused, so that the indices stay in order) */
	for (unsigned int phys = USB_EP_EP0OUT; phys <= USB_EP_IN; phys++) {
		if (vayu_usbnet_ep_cmd(phys, USB_DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) != 0) {
			printf("vayu-usbnet: ep%u has no transfer resource\n", phys);
			return false;
		}
	}
	if (vayu_usbnet_mux_wanted()) { /* M01_USB_MUX */
		static const unsigned int mux_phys[] = { USB_EP_MUX_OUT, USB_EP_MUX_IN };
		for (unsigned int i = 0; i < sizeof(mux_phys) / sizeof(mux_phys[0]); i++) {
			if (vayu_usbnet_ep_cmd(mux_phys[i], USB_DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) != 0) {
				printf("vayu-usbnet: ep%u (USBMux) has no transfer resource\n", mux_phys[i]);
				return true;
			}
		}
		printf("vayu-usbnet: USBMux endpoints 3 OUT/IN have their transfer resources\n");
	}
	reg_write_logged("DALEPENA", USB_DALEPENA,
	    vayu_usbnet_rd(USB_DALEPENA) | (1u << USB_EP_EP0OUT) | (1u << USB_EP_EP0IN));
	return true;
}

/*
 * The sequence: stop, reset, device mode, event buffer, high speed, endpoints, SETUP, events, run.
 * Linux's drivers/usb/dwc3 in the same order (the line numbers are in each step).
 */
static bool
dwc3_take_internal(bool is_recovery)
{
	uint32_t gctl, dcfg, dctl;

	/*
	 * (1) gadget.c:2150 dwc3_gadget_run_stop(is_on = 0): UEFI's transfers ended first (the data book
	 * wants no active transfer when RUN_STOP drops, gadget.c:2200), then RUN_STOP, then UEFI's events
	 * acknowledged until the core halts: "Controller is not halted until the events are acknowledged"
	 * (gadget.c:2216). Run 051220 (usb2): without that, DEVCTRLHLT never came.
	 */
	reg_write_logged("DEVTEN", DEVTEN, 0);
	if (!is_recovery) {
		for (unsigned int phys = 0; phys < 16; phys++) {
			uint32_t rsc = (rd(dwc3, DEP(phys, 0xc)) >> 16) & 0x7f;     /* the last STARTTRANSFER's index */

			if ((rd(dwc3, DALEPENA) & (1u << phys)) == 0) {
				continue;
			}
			printf("vayu-usbnet: ep%u (UEFI's): ENDTRANSFER rsc %u: %d\n", phys, rsc, vayu_usbnet_ep_cmd(phys,
			    USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC | USB_DEPCMD_PARAM(rsc), 0, 0, 0));
			delay(100);
		}
	}
	reg_write_logged("DCTL", DCTL, rd(dwc3, DCTL) & ~DCTL_RUN_STOP);
	for (unsigned int ms = 0; ms < (is_recovery ? 100u : 500u) && (rd(dwc3, DSTS) & DSTS_DEVCTRLHLT) == 0; ms++) {
		uint32_t pending = rd(dwc3, GEVNTCOUNT(0)) & 0xfffc;

		if (pending != 0) {
			vayu_usbnet_wr(GEVNTCOUNT(0), pending);      /* (UEFI's events, unread: acknowledged) */
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	printf("vayu-usbnet: DSTS %08x, GEVNTCOUNT0 %08x after the stop\n", rd(dwc3, DSTS), rd(dwc3, GEVNTCOUNT(0)));
	if ((rd(dwc3, DSTS) & DSTS_DEVCTRLHLT) == 0) {
		/* (UEFI's transfers may still be active; the core soft reset below stops the device anyway) */
		printf("vayu-usbnet: DSTS.DEVCTRLHLT does not come up in %u ms; soft reset anyway\n",
		    is_recovery ? 100u : 500u);
	}
	if (is_recovery) {
		/* Hold D+ pull-up off for 300 ms so xHCI root hub unambiguously sees PORT_CSC detach */
		delay_for_interval(USB_RECOVERY_DETACH_MS, NSEC_PER_MSEC);
		usb_event_at = 0;
		usb_link_state = 0xffffffffu;
	}

	/* (2) core.c:206 dwc3_core_soft_reset */
	reg_write_logged("DCTL", DCTL, rd(dwc3, DCTL) | DCTL_CSFTRST);
	if (!wait_bits(DCTL, DCTL_CSFTRST, false, 100)) {
		printf("vayu-usbnet: DCTL.CSFTRST does not clear\n");
		return false;
	}
	/* the data book's PHY sync delay after a soft reset (core.c:206, then msleep(50)) */
	delay_for_interval(50, NSEC_PER_MSEC);

	/* (3) device mode; under vayu_usb_stable=1 apply mandatory SM8150 DWC3 hardware quirks */
	gctl = rd(dwc3, GCTL);
	if ((gctl & GCTL_PRTCAP_MASK) != GCTL_PRTCAP_DEVICE) {
		reg_write_logged("GCTL", GCTL, (gctl & ~GCTL_PRTCAP_MASK) | GCTL_PRTCAP_DEVICE);
	}
	if (usb_stable != 0) {
		uint32_t phycfg = rd(dwc3, GUSB2PHYCFG0);
		uint32_t guctl1 = rd(dwc3, GUCTL1);

		if ((phycfg & (GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM)) != 0) {
			reg_write_logged("GUSB2PHYCFG0", GUSB2PHYCFG0,
			    phycfg & ~(GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM));
		}
		if ((guctl1 & GUCTL1_TX_IPGAP_LINECHECK_DIS) == 0) {
			reg_write_logged("GUCTL1", GUCTL1, guctl1 | GUCTL1_TX_IPGAP_LINECHECK_DIS);
		} else {
			printf("vayu-usbnet: GUCTL1 %08x (TX_IPGAP_LINECHECK_DIS already set)\n", guctl1);
		}
	}
	printf("vayu-usbnet: GCTL %08x, GUSB2PHYCFG0 %08x\n", rd(dwc3, GCTL), rd(dwc3, GUSB2PHYCFG0));

	/* (4) event buffer 0 (core.c: dwc3_event_buffers_setup); 1..3 only masked away */
	reg_write_logged("GEVNTADRLO0", GEVNTADRLO(0), (uint32_t)vayu_usbnet_dma_pa(USB_DMA_EVENTS));
	reg_write_logged("GEVNTADRHI0", GEVNTADRHI(0), (uint32_t)(vayu_usbnet_dma_pa(USB_DMA_EVENTS) >> 32));
	/* (INTMASK: no interrupt is routed; the controller writes events all the same) */
	reg_write_logged("GEVNTSIZ0", GEVNTSIZ(0), USB_EVENT_SIZE | GEVNTSIZ_INTMASK);
	reg_write_logged("GEVNTCOUNT0", GEVNTCOUNT(0), 0);
	for (unsigned int n = 1; n < 4; n++) {
		char name[16];

		if (rd(dwc3, GEVNTSIZ(n)) == 0) {
			continue;
		}
		snprintf(name, sizeof(name), "GEVNTSIZ%u", n);
		reg_write_logged(name, GEVNTSIZ(n), rd(dwc3, GEVNTSIZ(n)) | GEVNTSIZ_INTMASK);
	}

	/* (5) high speed, address 0 (gadget.c:2165, the run_stop's DCFG) */
	dcfg = rd(dwc3, DCFG) & ~(DCFG_SPEED_MASK | DCFG_DEVADDR_MASK);
	if (usb_stable != 0) {
		dcfg &= ~DCFG_LPMCAP;           /* USB 2.0 CDC-ECM has no BOS/LPM */
	}
	reg_write_logged("DCFG", DCFG, dcfg);

	/* (6) the endpoints */
	if (!dwc3_endpoints()) {
		return false;
	}
	/* the loader's FIFOs (GTXFIFOSIZ(0) is ep0's): used as they are, not resized */
	printf("vayu-usbnet: GTXFIFOSIZ 1 %08x, 2 %08x%s\n", rd(dwc3, GTXFIFOSIZ(1)), rd(dwc3, GTXFIFOSIZ(2)),
	    rd(dwc3, GTXFIFOSIZ(1)) != 0 && rd(dwc3, GTXFIFOSIZ(2)) != 0 ? "" :
	    ": NOT ALLOCATED, the notify and bulk IN endpoints will not move");

	/* (7) one SETUP TRB waiting (ep0.c: dwc3_ep0_out_start) */
	ep0_setup_active = false;
	ep0_setup_rsc = 0;
	vayu_usbnet_setup_arm();

	/* (8) the events the loop wants (core.h:405-416) */
	reg_write_logged("DEVTEN", DEVTEN, DEVTEN_DISCONNECT | DEVTEN_USBRST | DEVTEN_CONNECTDONE | DEVTEN_ULSTCNG);

	/* (9) and run (gadget.c:2185) */
	dctl = rd(dwc3, DCTL);
	if (usb_stable != 0) {
		dctl &= ~(DCTL_HIRDTHRES_MASK | DCTL_LPM_NYET_THRES_MASK | DCTL_U1U2_MASK);
	}
	reg_write_logged("DCTL", DCTL, dctl | DCTL_RUN_STOP);
	if (!wait_bits(DSTS, DSTS_DEVCTRLHLT, false, 100)) {
		printf("vayu-usbnet: DSTS.DEVCTRLHLT does not clear: the controller does not run\n");
		return false;
	}
	printf("vayu-usbnet: running as a USB device (ECM), waiting for the host\n");
	return true;
}

static bool
dwc3_take(void)
{
	return dwc3_take_internal(false);
}

static void
usb_arm_recovery(void)
{
	if (usb_stable == 0 || usb_recovery_armed) {
		return;
	}
	usb_recovery_armed = true;
	usb_recovery_tries = 0;
	usb_recovery_wait_ms = USB_RECOVERY_GRACE_MS;
	clock_interval_to_deadline(usb_recovery_wait_ms, NSEC_PER_MSEC, &usb_recovery_deadline);
}

static void
usb_recovery_poll(void)
{
	uint32_t dcfg, dctl, dsts;

	if (usb_stable == 0 || usb_quiesced) {
		return;
	}
	dcfg = rd(dwc3, DCFG);
	if ((dcfg & DCFG_DEVADDR_MASK) != 0) {
		usb_was_addressed = true;
		if (usb_recovery_armed) {
			usb_recovery_armed = false;
			usb_recovery_tries = 0;
		}
		return;
	}
	dctl = rd(dwc3, DCTL);
	dsts = rd(dwc3, DSTS);
	if ((dctl & DCTL_RUN_STOP) != 0 && (dsts & DSTS_DEVCTRLHLT) != 0) {
		usb_arm_recovery();
	}
	if (!usb_recovery_armed || mach_absolute_time() < usb_recovery_deadline) {
		return;
	}
	if (usb_recovery_tries >= USB_RECOVERY_MAX_TRIES) {
		usb_recovery_armed = false;
		printf("vayu-usbnet: recovery: no host after %u soft-resets (unplugged?); waiting quietly\n",
		    USB_RECOVERY_MAX_TRIES);
		return;
	}
	usb_recovery_tries++;
	usb_recoveries_total++;
	printf("vayu-usbnet: recovery #%u (try %u/%u): DEVADDR=0 for %u ms -> detach (%u ms) + CSFTRST\n",
	    usb_recoveries_total, usb_recovery_tries, USB_RECOVERY_MAX_TRIES, usb_recovery_wait_ms,
	    USB_RECOVERY_DETACH_MS);
	vayu_usbnet_ecm_quiesce_soft();
	(void)dwc3_take_internal(true);
	if (usb_recovery_wait_ms < USB_RECOVERY_MAX_MS) {
		usb_recovery_wait_ms *= 2;
		if (usb_recovery_wait_ms > USB_RECOVERY_MAX_MS) {
			usb_recovery_wait_ms = USB_RECOVERY_MAX_MS;
		}
	}
	clock_interval_to_deadline(usb_recovery_wait_ms, NSEC_PER_MSEC, &usb_recovery_deadline);
}

/* ---- the event buffer, one event at a time --------------------------------------------------- */

static void
event_one(uint32_t raw)
{
	if ((raw & 1) != 0) {                                   /* a device event (core.h:1327) */
		switch (DEVICE_EVENT_TYPE(raw)) {
		case 0:
			printf("vayu-usbnet: the host is gone (disconnect)\n");
			vayu_usbnet_ecm_disconnect();
			if (usb_stable != 0 && usb_was_addressed) {
				usb_arm_recovery();
			}
			break;
		case 1:
			printf("vayu-usbnet: USB reset\n");
			vayu_usbnet_wr(USB_DCFG, vayu_usbnet_rd(USB_DCFG) & ~DCFG_DEVADDR_MASK);
			vayu_usbnet_ecm_reset();
			usb_arm_recovery();
			break;
		case 2: {
			static const char *const speed[] = { "high", "full", "low", "?", "super" };
			uint32_t dsts = rd(dwc3, DSTS);

			printf("vayu-usbnet: connect done: %s speed (DSTS %08x)\n",
			    speed[(dsts & 7) < 5 ? (dsts & 7) : 3], dsts);
			vayu_usbnet_ecm_connect();
			usb_arm_recovery();
			break;
		}
		case 3: {
			uint32_t state = (rd(dwc3, DSTS) >> 18) & 0xf;

			/* (once per change, as gadget.c:3660 keeps dwc->link_state) */
			if (state != usb_link_state) {
				usb_link_state = state;
				printf("vayu-usbnet: link state %u\n", state);
			}
			/* (vayu_usb_recover=1: the suspend and the resume, for the rings and ep0) */
			vayu_usbnet_ecm_link(state);
			break;
		}
		default:
			printf("vayu-usbnet: device event %u\n", DEVICE_EVENT_TYPE(raw));
			break;
		}
		return;
	}
	switch (DEPEVT_EVENT(raw)) {
	case USB_DEPEVT_XFERCOMPLETE:
	case USB_DEPEVT_XFERINPROGRESS:
	case USB_DEPEVT_XFERNOTREADY:
		vayu_usbnet_ecm_ep_event(DEPEVT_PHYS(raw), DEPEVT_EVENT(raw), DEPEVT_STATUS(raw), DEPEVT_PARAM(raw));
		break;
	case USB_DEPEVT_EPCMDCMPLT:
		break;
	default:
		printf("vayu-usbnet: endpoint %u event %u\n", DEPEVT_PHYS(raw), DEPEVT_EVENT(raw));
		break;
	}
}

/*
 * The loop: every millisecond while anything has happened in the last second, every five when it
 * has been quiet (a quiet controller costs one read of GEVNTCOUNT). No interrupt is attached, as in
 * hakios.ufshc.c and hakios.net.c.
 */
static void
event_loop(void)
{
	uint32_t quiet = 0, said = 0;

	for (;;) {
		uint32_t count = rd(dwc3, GEVNTCOUNT(0)) & 0xfffc;
		uint32_t interval;

		if (usb_quiesced) {
			thread_terminate(current_thread());
		}
		if (count != 0) {
			uint32_t done = 0;

			while (done < count) {
				volatile uint32_t *event = (volatile uint32_t *)(usb_dma + USB_DMA_EVENTS + usb_event_at);

				/* (GEVNTCOUNT read first: the events it counts are in memory; the line read afresh) */
				vayu_usbnet_for_cpu(USB_DMA_EVENTS + usb_event_at, sizeof(*event));
				event_one(*event);
				usb_event_at = (usb_event_at + 4) % USB_EVENT_SIZE;
				done += 4;
				usb_events++;
			}
			vayu_usbnet_wr(GEVNTCOUNT(0), done);
			quiet = 0;
		} else if (quiet < 1000) {
			quiet++;
		}
		interval = (count != 0 || quiet < 1000 || (usb_stable != 0 && usb_recovery_armed)) ? 1 : usb_idle_ms;
		if (count == 0 && quiet >= 1000 && usb_unplugged_ms > interval && !usb_recovery_armed && !usb_vbus_present()) {
			interval = usb_unplugged_ms;
		}
		/* (vayu_usb_recover=1: what should be running and is not, once a pass) */
		vayu_usbnet_mux_tick(); /* M01_USB_MUX */
		vayu_usbnet_ecm_tick();
		usb_recovery_poll();
		said += interval;
		if (said >= 30000) {
			said = 0;
			vayu_usbnet_ecm_counters();
		}
		delay_for_interval(interval, NSEC_PER_MSEC);
	}
}

/* Into the loader's log only: quiesce runs with interrupts off, where printf panics ("Console I/O from
 * interrupt-disabled context", run 051220). */
static void quiet_log(const char *format, ...) __printflike(1, 2);

static void
quiet_log(const char *format, ...)
{
	char line[200];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

/*
 * On the way back to the loader (loader_return.c), interrupts off: no sleeping, no printf. Stopped as
 * in dwc3_take() (events acknowledged until the halt); the loader restarts its own USB stack after the
 * run anyway (stop + start_ex).
 */
void
vayu_usbnet_quiesce(void)
{
	unsigned int ms;

	if (!usb_taken || dwc3 == 0) {
		return;
	}
	usb_quiesced = true;
	vayu_usbnet_wr(DEVTEN, 0);
	vayu_usbnet_wr(DCTL, rd(dwc3, DCTL) & ~DCTL_RUN_STOP);
	for (ms = 0; ms < 100 && (rd(dwc3, DSTS) & DSTS_DEVCTRLHLT) == 0; ms++) {
		uint32_t pending = rd(dwc3, GEVNTCOUNT(0)) & 0xfffc;

		if (pending != 0) {
			vayu_usbnet_wr(GEVNTCOUNT(0), pending);
		}
		delay(1000);
	}
	vayu_usbnet_wr(GEVNTSIZ(0), rd(dwc3, GEVNTSIZ(0)) | GEVNTSIZ_INTMASK);
	quiet_log("vayu-usbnet: quiesce: RUN_STOP 0, %s after %u ms (usb_take stays 1)\n",
	    (rd(dwc3, DSTS) & DSTS_DEVCTRLHLT) != 0 ? "halted" : "STILL RUNNING", ms);
}

static void
vayu_usbnet_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t level = (uint32_t)(uintptr_t)parameter;

	dwc3 = ml_io_map(DWC3_PHYS, DWC3_SIZE);
	if (dwc3 == 0) {
		printf("vayu-usbnet: dwc3 cannot be mapped\n");
		thread_terminate(current_thread());
	}
	if (level == 1) {
		gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
		if (gcc == 0) {
			printf("vayu-usbnet: gcc cannot be mapped\n");
			thread_terminate(current_thread());
		}
		hsphy = ml_io_map(HSPHY_PHYS, HSPHY_SIZE);
		if (hsphy == 0) {
			printf("vayu-usbnet: hsphy cannot be mapped\n");
			thread_terminate(current_thread());
		}
		smmu = ml_io_map(SMMU_PHYS, SMMU_SIZE);
		if (smmu == 0) {
			printf("vayu-usbnet: smmu cannot be mapped\n");
			thread_terminate(current_thread());
		}
		IOSleep(15000);
		look(1);
		IOSleep(45000);
		look(2);
		printf("vayu-usbnet: step 1 done, nothing written\n");
		thread_terminate(current_thread());
	}

	/*
	 * en2 and its IOKit object at once, long before configd starts, so that configd meets it in its
	 * first look at the interfaces (run 055212: published after the delay, configd made no service of
	 * it and net_test's DHCP setservice had to). The link stays down until the host selects alternate 1.
	 */
	vayu_usbnet_ecm_init();
	/* (the log streams through the loader's USB until it is asked to let go) */
	IOSleep(usb_delay * 1000);
	/* (the memory first: a kernel that cannot have it leaves the loader its USB) */
	if (!dma_area()) {
		thread_terminate(current_thread());
	}
	if (!usb_handover()) {
		thread_terminate(current_thread());
	}
	usb_taken = true;
	if (!dwc3_take()) {
		printf("vayu-usbnet: the controller is not ours; nothing more is done\n");
		thread_terminate(current_thread());
	}
	event_loop();
}

void
vayu_usbnet_init(void)
{
	thread_t thread;
	uint32_t level = 0, handover = 0;

	if (!PE_parse_boot_argn("vayu_usbnet", &level, sizeof(level)) || level == 0) {
		if (PE_parse_boot_argn("usb_handover", &handover, sizeof(handover)) && handover != 0) {
			printf("vayu-usbnet: usb_handover=%u without vayu_usbnet=: nothing (12377: say vayu_usbnet=3 too)\n",
			    handover);
		}
		return;
	}
	if (level > 3) {
		printf("vayu-usbnet: level %u: there are 1, 2 and 3; 3 is used\n", level);
		level = 3;
	}
	if (level >= 2) {
		PE_parse_boot_argn("usbnet_delay", &usb_delay, sizeof(usb_delay));
		if (usb_delay > 3600) {
			usb_delay = 3600;
		}
		PE_parse_boot_argn("usbnet_ip", &usb_ip, sizeof(usb_ip));
		/* (vayu_usb_idle_ms=: absent or 0 is the base's 5 ms, as i16's own clamp has it) */
		usb_idle_ms = 5;
		PE_parse_boot_argn("vayu_usb_idle_ms", &usb_idle_ms, sizeof(usb_idle_ms));
		if (usb_idle_ms < 5) {
			usb_idle_ms = 5;
		}
		if (usb_idle_ms > 200) {
			usb_idle_ms = 200;
		}
		if (!PE_parse_boot_argn("usb_handover", &handover, sizeof(handover)) || handover != 1) {
			printf("vayu-usbnet: level %u needs usb_handover=1 (the loader owns USB): the controller is left alone\n",
			    level);
			dma_unreserve();
			return;
		}
		if (!loader_present()) {
			printf("vayu-usbnet: level %u: no loader listens (no usb_given can come): the controller is left alone\n",
			    level);
			dma_unreserve();
			return;
		}
		/* (registered before the controller can be taken: a panic on the way there finds it) */
		if (loader_quiesce_register("vayu_usbnet", vayu_usbnet_quiesce) != 0) {
			printf("vayu-usbnet: no room for the quiesce: the controller is left alone\n");
			dma_unreserve();
			return;
		}
	}
	usb_level = level;
	{
		uint32_t _f38 = 0, _pwr = 0;
		if (PE_parse_boot_argn("vayu_i27_f38", &_f38, sizeof(_f38)) && _f38 != 0) {
			usb_stable = 1;
			usb_unplugged_ms = 200;
		}
		if (PE_parse_boot_argn("vayu_i27_power_save", &_pwr, sizeof(_pwr)) && _pwr != 0) {
			usb_unplugged_ms = 200;
		}
	}
	PE_parse_boot_argn("vayu_usb_stable", &usb_stable, sizeof(usb_stable));
	PE_parse_boot_argn("vayu_usb_unplugged_ms", &usb_unplugged_ms, sizeof(usb_unplugged_ms));
	if (usb_unplugged_ms > 500) usb_unplugged_ms = 500;
	printf("vayu-usbnet: level %u%s, the loader asked in %u s\n", level,
	    level == 3 ? " (CDC-ECM, en2)" : level == 2 ? " (enumeration only)" : " (a look, read only)",
	    level >= 2 ? usb_delay : 0);
	if (usb_stable != 0) {
		printf("vayu-usbnet: vayu_usb_stable=1 (SM8150 GUCTL1/LPM/SUSPHY quirks, safe EP0, prio %u, auto detach+CSFTRST)\n",
		    USB_THREAD_PRI_STABLE);
	}
	if ((usb_stable != 0 ?
	    kernel_thread_start_priority(vayu_usbnet_thread, (void *)(uintptr_t)level, USB_THREAD_PRI_STABLE, &thread) :
	    kernel_thread_start(vayu_usbnet_thread, (void *)(uintptr_t)level, &thread)) != KERN_SUCCESS) {
		printf("vayu-usbnet: the thread cannot be started\n");
		dma_unreserve();
		return;
	}
	thread_deallocate(thread);
}
