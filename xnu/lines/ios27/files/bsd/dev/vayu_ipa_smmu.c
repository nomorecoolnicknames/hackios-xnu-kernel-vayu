/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 *
 * here writes a PMIC, a pin or the flash, and with the argument absent it allocates nothing, maps nothing and starts
 * no thread.
 */
/*
 * IPA SMMU contexts: what the AP and its uC see of memory, before the modem's IPA driver runs.
 *
 * The application SMMU is at 0x15000000 (Arm MMU-500). vayu's live DT gives three IPA contexts
 * and stock attaches ALL of them before ipa_fws is loaded (android dmesg 9.035/9.039/9.042:
 * s1_bypass_arr[AP]=0, [WLAN]=0, [UC]=0, then PIL at 9.048):
 *   ipa_smmu_ap   SID 0x520  iova 0x20000000+1G, maps the SMEM filter table
 *   ipa_smmu_wlan SID 0x521  maps the IPA uC RAM 0x1e60000/0x80000 identity (ipa.c:8194)
 *   ipa_smmu_uc   SID 0x522  iova 0x40400000+
 * Until 0054 we programmed only 0x520 and 0x522; a transaction from the uC through SID 0x521
 * after AUTH therefore had no match and could stall the IPA bus (the async hang seen after
 * AUTH, where the host dies with no further MMIO). Each context gets a small set of page
 * tables: the first 2 GB of DDR, SMEM, IMEM and the uC RAM are identity-mapped. The global
 * SMMU configuration is not changed; a match and a context are used only if they are free.
 * Every write is read back. TTBR0 is always taken after the tables exist (vayu_ipa_ttbrfix is
 * still parsed for old command lines; it no longer changes anything).
 */
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <sys/vayu_dma_compat.h>        /* kmem_alloc() with KMA_* flags (vm/vm_kern_xnu.h on this base), kvtophys() */
#include <sys/vayu_ipa.h>
#include <sys/vayu_locks.h>             /* hakios_smmu_lock()/unlock(): a call on this base, not a global mutex */
#include <sys/vayu_pas.h>

#define APPS_SMMU               0x15000000
#define SMMU_SIZE               0x100000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SCR0               0x000
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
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
#define SMMU_SGFAR              0x040   /* the global (non-context) fault: Arm SMMUv2 / MMU-500 */
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR0           0x050
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R_64_BIT       1
#define PTE_ADDRESS             0x0000fffffffff000ULL
#define PTE_PAGE                (3ULL | 1ULL << 6 | 2ULL << 8 | 1ULL << 10 | 1ULL << 11)
#define PTE_BLOCK               ((PTE_PAGE & ~3ULL) | 1ULL)  /* 1 GiB/2 MiB block, not table */
#define PTE_DEVICE              (PTE_BLOCK | 2ULL << 2 | 1ULL << 53 | 1ULL << 54)

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);   /* arm/machine_routines.h */
extern void loader_log_putc(char c);
static uint32_t ipa_smmu_ttbrfix;      /* vayu_ipa_ttbrfix: parsed only; TTBR0 is always taken after the tables exist */

static int say(const char *format, ...) __printflike(1, 2);
static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;
	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) loader_log_putc(*c);
	printf("%s", line);
	return length;
}

struct ipa_smmu_stream {
	uint32_t sid, match, context;
	vm_offset_t base, second, context_base;
	vm_offset_t tables;
	bool found, on;
};
static struct ipa_smmu_stream ipa_smmu[3];
static uint32_t ipa_smmu_wlan = 1;     /* vayu_ipa_smmu_wlan=0: skip SID 0x521 (pre-0064) */
/*
 * vayu_ipa_smmu_high=1 (a9-ipa round 3, default 0): also identity-map the DDR above 4 GiB,
 * 0x100000000..0x27fffffff, with 1 GiB level-1 blocks root[4..9] (the RAM Linux reports on this
 * phone: /proc/iomem System RAM 0xc0000000-0x1ffffffff and 0x200000000-0x27fffffff, lab
 * docs/research/VAYU_QUP_HANG_ANALYSIS.md §10.6). Before, only root[2..3] (0x80000000..0xffffffff)
 * were mapped: an IPA/GSI DMA to a kernel buffer above 4 GiB would take a translation fault.
 * (vayu_ipa_data.c's DMA pool is a static array that refuses a PA outside the low window, so that
 * path is guarded already; the page tables themselves are walked by PA and need no mapping.)
 */
static uint32_t ipa_smmu_high;
/*
 * vayu_ipa_smmu_ucram_align=1 (C-CELL 22.11, default 0): the uC RAM's level-2 block gets its 2 MiB-aligned
 * output address 0x1e00000 (IOVA = PA 0x1e00000..0x1ffffff, a superset of 0x1e60000/0x80000). Before, the block
 * descriptor carried 0x1e60000: bits 20:17 of a 2 MiB block's output address must be 0 (Sol review,
 * reports/n22/cell-sol-answer.md), so the uC RAM translation was architecturally undefined.
 */
static uint32_t ipa_smmu_ucram_align;
static uint32_t ipa_smmu_counter_map;
#define IPA_COUNTER_PA 0x0c220000U
#define IPA_COUNTER_PAGES 4
#define IPA_COUNTER_INDEX ((IPA_COUNTER_PA >> 12) & 0x1ff)

static void
ipa_counter_ptes(uint64_t *l3)
{
	for (unsigned i = 0; i < IPA_COUNTER_PAGES; i++) {
		l3[IPA_COUNTER_INDEX + i] = (uint64_t)(IPA_COUNTER_PA + i * 0x1000) | ((PTE_DEVICE & ~3ULL) | 3ULL);
	}
}

static uint32_t
rd(vm_offset_t at)
{
	return *(volatile uint32_t *)at;
}
static void
wr(vm_offset_t at, uint32_t value)
{
	*(volatile uint32_t *)at = value;
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
ipa_smmu_find(struct ipa_smmu_stream *s, vm_offset_t base, uint32_t idr0, uint32_t idr1)
{
	bool used[256] = { false };
	uint32_t matches = idr0 & 0xff, contexts = idr1 & 0xff, pages = 2U << ((idr1 >> 28) & 7);
	uint32_t page = idr1 >> 31 ? 0x10000 : 0x1000;

	s->match = ~0U;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(base + SMMU_SMR(n)), s2cr = rd(base + SMMU_S2CR(n));
		if (smr >> 31) {
			uint32_t stream = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;

			/* SMR matches SID when the bits outside the mask are equal. The old "~(mask | sid)"
			 * also ignored the SID's own set bits, so 0x520 "covered" 0x522. */
			if (((stream ^ s->sid) & ~mask & 0x7fff) == 0) {
				say("vayu-ipa: SMMU match %u already covers SID %#x (smr %#x s2cr %#x); not overriding it\n",
				    n, s->sid, smr, s2cr);
				return false;
			}
			used[s2cr & 0xff] = true;
		} else if (s->match == ~0U) {
			s->match = n;
		}
	}
	for (s->context = 0; s->context < contexts && used[s->context]; s->context++) {
	}
	if (s->match == ~0U || s->context >= contexts) {
		say("vayu-ipa: SMMU: no free match register or context for SID %#x\n", s->sid);
		return false;
	}
	s->base = base;
	s->second = base + page;
	s->context_base = base + (pages + s->context) * page;
	if (rd(s->context_base + SMMU_CB_SCTLR) & 1) {
		say("vayu-ipa: SMMU context %u is already on; leaving it alone\n", s->context);
		return false;
	}
	s->found = true;
	return true;
}

static bool
ipa_smmu_map(struct ipa_smmu_stream *s)
{
	uint64_t *root, *ddr_l2, *low_l2;
	uint32_t pa;
	bool counter = ipa_smmu_counter_map == 1 && s->sid == 0x522;
	vm_size_t bytes = (counter ? 5 : 4) * PAGE_SIZE;

	/* root (one page), a low-VA L2 table (one page), and 1024 DDR L2
	 * descriptors (two 4 KiB pages). Four pages total; the layout is correct
	 * for either 4 KiB or 16 KiB kernel pages. Ported from the net1 line: the old
	 * 2-page table wrote 1024 entries into one 4 KiB L2 page and covered only
	 * the first GiB of DDR, while the IPA SMMU identity window is 2 GiB. */
	if (kmem_alloc(kernel_map, &s->tables, bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS || s->tables == 0) {
		say("vayu-ipa: no page tables for SID %#x\n", s->sid);
		return false;
	}
	root = (uint64_t *)s->tables;
	low_l2 = (uint64_t *)(s->tables + PAGE_SIZE);
	ddr_l2 = (uint64_t *)(s->tables + 2 * PAGE_SIZE);
	/* TG0=4 KiB, T0SZ=25: root[2] and root[3] cover the whole 2 GiB DDR
	 * window 0x80000000..0xffffffff with 2 MiB blocks. */
	root[2] = kvtophys((vm_offset_t)ddr_l2) | 3;
	root[3] = kvtophys((vm_offset_t)(ddr_l2 + 512)) | 3;
	for (unsigned i = 0; i < 1024; i++) {
		pa = 0x80000000U + i * 0x200000U;
		ddr_l2[i] = (uint64_t)pa | PTE_BLOCK;
	}
	/* SMEM is inside the DDR identity map above (normal non-cacheable MAIR0).
	 * vayu DT's additional AP mapping is IMEM 0x146bd000/0x2000; cover its
	 * aligned 2 MiB block as device memory at the same IOVA. */
	root[0] = kvtophys((vm_offset_t)low_l2) | 3;
	low_l2[(0x14600000U >> 21) & 0x1ff] = 0x14600000ULL | PTE_DEVICE;
	/* The IPA uC RAM 0x1e60000/0x80000: stock maps it identity as device memory in the WLAN
	 * context (sm8150.dtsi ipa_smmu_wlan "ipa-uc ram", ipa.c:8194). Mapping a superset of
	 * stock in every context cannot create a missing-translation fault. */
	low_l2[(0x1e60000U >> 21) & 0x1ff] = (ipa_smmu_ucram_align == 1 ? 0x1e00000ULL : 0x1e60000ULL) | PTE_DEVICE;
	if (counter) {
		uint64_t *l3 = (uint64_t *)(s->tables + 4 * PAGE_SIZE);
		uint64_t table_pa = kvtophys((vm_offset_t)l3);

		if (table_pa == 0 || (table_pa & PTE_ADDRESS) != table_pa) {
			say("ipa-counter: SID %#x cb %u: invalid L3 PA %#llx\n", s->sid, s->context, table_pa);
			return false;
		}
		ipa_counter_ptes(l3);
		low_l2[(IPA_COUNTER_PA >> 21) & 0x1ff] = table_pa | 3;
	}
	if (ipa_smmu_high == 1) {
		for (unsigned i = 4; i <= 9; i++) {
			root[i] = ((uint64_t)i << 30) | PTE_BLOCK;
		}
	}
	for (vm_offset_t line = s->tables; line < s->tables + bytes; line += 64) {
		__asm__ volatile("dc civac, %0" : : "r" (line));
	}
	return true;
}

static bool
ipa_smmu_on(struct ipa_smmu_stream *s)
{
	uint32_t smr = SMMU_SMR(s->match), s2cr = SMMU_S2CR(s->match), sees = 1U << 31 | s->sid;
	uint64_t root, pa;
	vm_offset_t second = s->second, context = s->context_base;   /* kernel VAs: 32-bit locals truncated them */

	if (!ipa_smmu_map(s)) return false;
	/* (taken before ipa_smmu_map() it was the PA of tables not yet allocated: TTBR0 = the ASID alone, R3.5) */
	pa = kvtophys(s->tables);
	if (pa == 0 || (pa & PTE_ADDRESS) != pa) {
		say("vayu-ipa: SID %#x tables PA %#llx is not a table address; context not programmed\n", s->sid,
		    (unsigned long long)pa);
		return false;
	}
	root = pa | (uint64_t)s->context << 48;
	say("vayu-ipa: SID %#x TTBR0 %#llx (tables PA %#llx)\n", s->sid, (unsigned long long)root, (unsigned long long)pa);
	wr(context + SMMU_CB_SCTLR, 0);
	wr(second + SMMU_CBA2R(s->context), SMMU_CBA2R_64_BIT);
	wr(second + SMMU_CBAR(s->context), SMMU_CBAR_STAGE_1);
	wr(context + SMMU_CB_TCR2, SMMU_TCR2);
	wr(context + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr(context + SMMU_CB_TTBR0, (uint32_t)root);
	wr(context + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	wr(context + SMMU_CB_TTBR1, 0);
	wr(context + SMMU_CB_TTBR1 + 4, 0);
	wr(context + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr(context + SMMU_CB_MAIR1, 0);
	wr(context + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(context + SMMU_CB_TLBIASID, s->context);
	wr(context + SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(context + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			say("vayu-ipa: SMMU context %u TLB invalidation timed out\n", s->context);
			return false;
		}
	}
	wr(context + SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	s->on = true;
	wr(s->base + s2cr, s->context);
	wr(s->base + smr, sees);
	if (rd(s->base + smr) != sees || (rd(s->base + s2cr) & 0x300ff) != s->context ||
	    !(rd(context + SMMU_CB_SCTLR) & 1) || rd(context + SMMU_CB_TTBR0) != (uint32_t)root ||
	    rd(context + SMMU_CB_TTBR0 + 4) != (uint32_t)(root >> 32)) {
		say("vayu-ipa: SMMU did not accept SID %#x into context %u (read-back failed): "
		    "smr %#x s2cr %#x sctlr %#x ttbr %#x_%08x; wanted smr %#x s2cr %#x ttbr %#llx\n",
		    s->sid, s->context, rd(s->base + smr), rd(s->base + s2cr), rd(context + SMMU_CB_SCTLR),
		    rd(context + SMMU_CB_TTBR0 + 4), rd(context + SMMU_CB_TTBR0), sees, s->context,
		    (unsigned long long)root);
		return false;
	}
	say("vayu-ipa: SMMU SID %#x -> context %u, match %u, root %#llx; DDR/SMEM/IMEM identity map read back OK\n",
	    s->sid, s->context, s->match, (unsigned long long)root);
	if (ipa_smmu_counter_map == 1 && s->sid == 0x522) {
		volatile uint64_t *l3 = (volatile uint64_t *)(s->tables + 4 * PAGE_SIZE);
		volatile uint64_t *l2 = (volatile uint64_t *)(s->tables + PAGE_SIZE);

		say("ipa-counter: before MPSS SID %#x cb %u SMR %#x S2CR %#x TTBR0 %#x_%08x "
		    "L2[%u] %#llx MAIR0 %#x SCTLR %#x\n", s->sid, s->context, rd(s->base + smr),
		    rd(s->base + s2cr), rd(context + SMMU_CB_TTBR0 + 4), rd(context + SMMU_CB_TTBR0),
		    (IPA_COUNTER_PA >> 21) & 0x1ff, l2[(IPA_COUNTER_PA >> 21) & 0x1ff],
		    rd(context + SMMU_CB_MAIR0), rd(context + SMMU_CB_SCTLR));
		for (unsigned i = 0; i < IPA_COUNTER_PAGES; i++) {
			uint64_t expected = (uint64_t)(IPA_COUNTER_PA + i * 0x1000) | ((PTE_DEVICE & ~3ULL) | 3ULL);

			say("ipa-counter: SID %#x cb %u IOVA/PA %#x PTE %#llx readback %s\n",
			    s->sid, s->context, IPA_COUNTER_PA + i * 0x1000, l3[IPA_COUNTER_INDEX + i],
			    l3[IPA_COUNTER_INDEX + i] == expected ? "OK" : "FAILED");
			if (l3[IPA_COUNTER_INDEX + i] != expected) return false;
		}
		say("ipa-counter: before MPSS FSR %#x valid %#x FAR %#x%08x FSYNR0 %#x\n",
		    rd(context + SMMU_CB_FSR), rd(context + SMMU_CB_FSR) & SMMU_FSR_ALL,
		    rd(context + SMMU_CB_FAR + 4), rd(context + SMMU_CB_FAR), rd(context + SMMU_CB_FSYNR0));
	}
	return true;
}

bool
vayu_ipa_smmu_enable(void)
{
	vm_offset_t base = ml_io_map_unmappable(APPS_SMMU, SMMU_SIZE, VM_WIMG_IO);
	uint32_t idr0, idr1;

	if (base == 0) {
		say("vayu-ipa: application SMMU did not map\n");
		return false;
	}
	PE_parse_boot_argn("vayu_ipa_smmu_counter_map", &ipa_smmu_counter_map, sizeof(ipa_smmu_counter_map));
	PE_parse_boot_argn("vayu_ipa_ttbrfix", &ipa_smmu_ttbrfix, sizeof(ipa_smmu_ttbrfix));
	PE_parse_boot_argn("vayu_ipa_smmu_wlan", &ipa_smmu_wlan, sizeof(ipa_smmu_wlan));
	PE_parse_boot_argn("vayu_ipa_smmu_high", &ipa_smmu_high, sizeof(ipa_smmu_high));
	PE_parse_boot_argn("vayu_ipa_smmu_ucram_align", &ipa_smmu_ucram_align, sizeof(ipa_smmu_ucram_align));
	if (ipa_smmu_ucram_align == 1) {
		say("vayu-ipa: SMMU uC RAM aligned: L2[15], IOVA/PA 0x1e00000..0x1ffffff (was the unaligned 0x1e60000 "
		    "in a 2 MiB block)\n");
	}
	if (ipa_smmu_high == 1) {
		say("vayu-ipa: SMMU: vayu_ipa_smmu_high=1: DDR 0x100000000..0x27fffffff identity-mapped too "
		    "(1 GiB blocks)\n");
	}
	idr0 = rd(base + SMMU_IDR0);
	idr1 = rd(base + SMMU_IDR1);
	if (rd(base + SMMU_SCR0) & (1U << 3)) {
		say("vayu-ipa: SMMU uses 16-bit stream IDs; this first context path is not for it\n");
		return false;
	}
	/* Finding and programming is one transaction with the other SMMU users: a test run had the QUP's GSI
	 * take match 6/7 and context 4/5 while this driver was taking context 4 too. */
	hakios_smmu_lock();
	for (unsigned i = 0; i < 3; i++) {
		if (i == 1 && ipa_smmu_wlan != 1) {
			say("vayu-ipa: SMMU SID 0x521 (WLAN/uC RAM) skipped (vayu_ipa_smmu_wlan=0)\n");
			continue;
		}
		vayu_ipa_step(i == 0 ? "program the AP SMMU context (SID 0x520)" :
		    i == 1 ? "program the WLAN SMMU context (SID 0x521, IPA uC RAM 0x1e60000)" :
		    "program the UC SMMU context (SID 0x522)");
		ipa_smmu[i].sid = i == 0 ? 0x520 : i == 1 ? 0x521 : 0x522;
		if (!ipa_smmu_find(&ipa_smmu[i], base, idr0, idr1) || !ipa_smmu_on(&ipa_smmu[i])) {
			if (i == 1) {
				/* No free match/context for the third stream: keep the two that stock
				 * always had and say so; the WLAN/uC context is the one 0064 adds. */
				say("vayu-ipa: SMMU enable failed for SID %#x; continuing without the WLAN/uC "
				    "context (run with vayu_ipa_smmu_wlan=0 to silence this)\n", ipa_smmu[i].sid);
				continue;
			}
			say("vayu-ipa: SMMU enable failed for SID %#x\n", ipa_smmu[i].sid);
			hakios_smmu_unlock();
			return false;
		}
	}
	hakios_smmu_unlock();
	return true;
}

/* The diagnostic name is CB6; do not read another user's dynamically assigned context. */
bool
vayu_ipa_smmu_cb6_read(uint32_t *fsr, uint64_t *far)
{
 struct ipa_smmu_stream *s=&ipa_smmu[0];
 if (!fsr || !far || !s->on || s->sid!=0x520 || s->context!=6 || !s->context_base) return false;
 *fsr=rd(s->context_base+SMMU_CB_FSR);
 uint32_t low=rd(s->context_base+SMMU_CB_FAR),high=rd(s->context_base+SMMU_CB_FAR+4);
 *far=low|(uint64_t)high<<32;
 return true;
}

/*
 * vayu_ipa_fault_dump=1 (a9-ipa): read-only, the faults the SMMU has recorded for the IPA's streams --
 * the global fault (sGFSR/sGFAR/sGFSYNR0) and each programmed IPA context's FSR/FAR/FSYNR0. The
 * contexts report faults (SCTLR CFRE) and terminate them (no CFCFG stall), so an IPA/uC DMA that missed
 * the identity map after AUTH leaves its address here instead of a stalled master. One "ipa-fault:"
 * line with the raw registers. Returns the global fault status and the context fault bits.
 */
uint32_t
vayu_ipa_smmu_faults(const char *when)
{
	static vm_offset_t global;
	char line[300];
	uint32_t gfsr, any;
	int at;

	if (global == 0) {
		global = ml_io_map_unmappable(APPS_SMMU, 0x1000, VM_WIMG_IO);
	}
	if (global == 0) {
		say("ipa-fault: %s: the SMMU did not map\n", when);
		return 0;
	}
	gfsr = rd(global + SMMU_SGFSR);
	any = gfsr;
	at = snprintf(line, sizeof(line), "ipa-fault: %s: sGFSR %#x sGFAR %#x%08x sGFSYNR0 %#x", when, gfsr,
	    rd(global + SMMU_SGFAR + 4), rd(global + SMMU_SGFAR), rd(global + SMMU_SGFSYNR0));
	if (ipa_smmu_counter_map == 1 && ipa_smmu[2].on && ipa_smmu[2].context_base != 0) {
		const struct ipa_smmu_stream *st = &ipa_smmu[2];
		uint32_t fsr = rd(st->context_base + SMMU_CB_FSR);

			say("ipa-counter: %s SID %#x cb %u FSR %#x valid %#x FAR %#x%08x FSYNR0 %#x\n",
			    when, st->sid, st->context, fsr, fsr & SMMU_FSR_ALL,
			    rd(st->context_base + SMMU_CB_FAR + 4), rd(st->context_base + SMMU_CB_FAR),
			    rd(st->context_base + SMMU_CB_FSYNR0));
	}
	for (unsigned i = 0; i < 3; i++) {
		const struct ipa_smmu_stream *st = &ipa_smmu[i];
		uint32_t fsr;

		if (!st->on || st->context_base == 0 || at >= (int)sizeof(line)) continue;
		fsr = rd(st->context_base + SMMU_CB_FSR);
		any |= fsr & SMMU_FSR_ALL;
		at += snprintf(line + at, sizeof(line) - (size_t)at, "; SID %#x cb %u FSR %#x FAR %#x%08x FSYNR0 %#x",
		    st->sid, st->context, fsr, rd(st->context_base + SMMU_CB_FAR + 4), rd(st->context_base + SMMU_CB_FAR),
		    rd(st->context_base + SMMU_CB_FSYNR0));
	}
	say("%s%s\n", line, any ? " -- FAULT RECORDED" : "");
	return any;
}
