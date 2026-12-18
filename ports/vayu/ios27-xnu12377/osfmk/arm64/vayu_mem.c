/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * VAYU (A-K3): DMA memory for the vayu drivers, and what vayu_mem_diag=1 says about this kernel's memory. New work of
 * this tree; the contract is in bsd/sys/vayu_dma_compat.h.
 *
 * DMA memory here is ordinary write-back RAM: physically contiguous pages from kmem_alloc_contig(), mapped WB in the
 * kernel map, with the same WB alias in the physical aperture. Data reaches the device and comes back by cache
 * maintenance to the point of coherency (vayu_dma_sync_for_device / _for_cpu), never by switching the pages to WCOMB:
 * this kernel has no monitor (VAYU.h), so __ARM_PTE_PHYSMAP__ is 0, the aperture is built of WB L2 blocks
 * (arm_vm_init.c) and pmap_set_cache_attributes() leaves it as it is -- a WCOMB page would keep a WB alias there.
 *
 * vayu_mem_guard=1 (default 0) turns on the two checks this file can make and otherwise does not:
 *   - every run handed out is checked against what the device tree reserves: the vendor's carveouts under
 *     /reserved-memory and the regions the kernel keeps in /chosen/memory-map. A run that meets one is given back
 *     instead of being written into by a master the XPU keeps out of it (that is a silent cold reset, not a panic).
 *     No address is written down here -- the tree is the only source -- so a tree that names no carveout says so in
 *     the log and nothing else changes.
 *   - a contiguous surface's pages are not given back while a device still maps them: the surface pool keeps a
 *     per-slot count (vayu_surface_pool_hold() below, iokit/Kernel/arm/SweetSurface.cpp pins the range) and a slot
 *     with holders is not handed to the next owner. vayu_mem_guard_ms (default 50, at most 1000) bounds the wait for
 *     the surface's last GPU submission there.
 * With 0, or without the argument, no tree is read, no count is kept and every path is the one described above.
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <arm/vayu_surface_pool.h>
#include <machine/atomic.h>
#include <vm/pmap.h>
#include <vm/vm_kern_xnu.h>
#include <arm/caches_internal.h>
#include <arm/pmap.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>
#include <string.h>
/* B-f33: the pure-C placement arithmetic (vayu_surfpool_f33_math.h, host-tested by tools/vayu/tests/f33) */
#include "vayu_surfpool_f33_math.h"

/*
 * What this file and the DMA contract are written for; a build that changes any of it has to look at them again.
 */
#if defined(ARM_LARGE_MEMORY)
#error "VAYU: ARM_LARGE_MEMORY changes the kernel's VA layout and link address (A-K3: keep it off)"
#endif
#if !defined(__ARM_16K_PG__) || !__ARM_16K_PG__
#error "VAYU: 16K pages (VAYU.h)"
#endif
#if XNU_MONITOR
#error "VAYU: no PPL on this board"
#endif
#if __ARM_PTE_PHYSMAP__
#error "VAYU: the DMA contract assumes the physical aperture is not updated by pmap_set_cache_attributes()"
#endif

/* ---- vayu_mem_guard=1: what the device tree reserves, and who still maps a run ---- */

#define VAYU_MEM_GUARD_RANGES   32u
#define VAYU_MEM_GUARD_WHAT     32u

struct vayu_mem_guard_range {
	uint64_t base, end;
	char what[VAYU_MEM_GUARD_WHAT];         /* the node or property it was read from */
};

static struct vayu_mem_guard_range vayu_guard_ranges[VAYU_MEM_GUARD_RANGES];
static uint32_t vayu_guard_count;               /* ranges kept */
static uint32_t vayu_guard_lost;                /* ranges that did not fit */
static uint32_t vayu_guard_unread;              /* nodes whose reg this tree does not say how to read */
static uint64_t vayu_guard_refused;             /* runs not handed out */
static volatile bool vayu_guard_parsed;
static int vayu_guard_on = -1;
static LCK_GRP_DECLARE(vayu_guard_lck_grp, "vayu_mem_guard");
static LCK_MTX_DECLARE(vayu_guard_lock, &vayu_guard_lck_grp);

bool vayu_mem_guard_enabled(void);

static void
vayu_guard_keep(uint64_t base, uint64_t size, const char *what)
{
	uint64_t end;

	if (size == 0 || __builtin_add_overflow(base, size, &end)) {
		return;
	}
	if (vayu_guard_count == VAYU_MEM_GUARD_RANGES) {
		vayu_guard_lost++;
		return;
	}
	vayu_guard_ranges[vayu_guard_count].base = base;
	vayu_guard_ranges[vayu_guard_count].end = end;
	strlcpy(vayu_guard_ranges[vayu_guard_count].what, what, VAYU_MEM_GUARD_WHAT);
	vayu_guard_count++;
}

/* The cells a node's reg is written in: from the node, else from the parent, else from the root; 0: not said */
static uint32_t
vayu_guard_cells_at(DTEntry node, const char *property)
{
	void const *value = NULL;
	unsigned int size = 0;

	if (node != NULL && SecureDTGetProperty(node, property, &value, &size) == kSuccess &&
	    size == sizeof(uint32_t)) {
		return *(uint32_t const *)value;
	}
	return 0;
}

static uint32_t
vayu_guard_cells(DTEntry parent, DTEntry node, const char *property)
{
	uint32_t cells = vayu_guard_cells_at(node, property);
	DTEntry root;

	if (cells == 0) {
		cells = vayu_guard_cells_at(parent, property);
	}
	if (cells == 0 && SecureDTLookupEntry(NULL, "/", &root) == kSuccess) {
		cells = vayu_guard_cells_at(root, property);
	}
	return cells;
}

static bool
vayu_guard_disabled(DTEntry node)
{
	void const *value = NULL;
	unsigned int size = 0;
	char const *status;

	if (SecureDTGetProperty(node, "status", &value, &size) != kSuccess || size < 8) {
		return false;
	}
	status = (char const *)value;
	if (*status == '\0') {          /* ("\0disabled" is what a disabled node's status looks like) */
		status++;
	}
	return strncmp(status, "disabled", 8) == 0;
}

/*
 * A node's reg, one range per (address, size) pair. The tree here is the loader's own (Apple's format,
 * pexpert/gen/device_tree.c) and its numbers are written in the host's order: no byte swap.
 */
static void
vayu_guard_reg(DTEntry parent, DTEntry node, const char *what)
{
	void const *value = NULL;
	unsigned int size = 0;
	uint32_t address = vayu_guard_cells(parent, node, "#address-cells");
	uint32_t length = vayu_guard_cells(parent, node, "#size-cells");
	uint32_t const *cell;
	uint32_t cells;

	if ((address != 1 && address != 2) || (length != 1 && length != 2) ||
	    SecureDTGetProperty(node, "reg", &value, &size) != kSuccess) {
		vayu_guard_unread++;
		return;
	}
	cells = address + length;
	cell = (uint32_t const *)value;
	for (unsigned int i = 0; i + cells <= size / sizeof(uint32_t); i += cells) {
		uint64_t base = address == 2 ? ((uint64_t)cell[i] << 32) | cell[i + 1] : cell[i];
		uint64_t bytes = length == 2 ? ((uint64_t)cell[i + address] << 32) | cell[i + address + 1] :
		    cell[i + address];
		vayu_guard_keep(base, bytes, what);
	}
}

static void
vayu_guard_reserved_memory(void)
{
	DTEntry node, child;
	OpaqueDTEntryIterator iter;
	void const *value;
	unsigned int size;
	char what[VAYU_MEM_GUARD_WHAT];

	if (SecureDTLookupEntry(NULL, "/reserved-memory", &node) != kSuccess) {
		printf("VAYU MEM GUARD: no /reserved-memory in this device tree: the vendor's carveouts are not named "
		    "here, only what /chosen/memory-map keeps\n");
		return;
	}
	if (SecureDTInitEntryIterator(node, &iter) != kSuccess) {
		return;
	}
	while (SecureDTIterateEntries(&iter, &child) == kSuccess) {
		if (vayu_guard_disabled(child) || SecureDTGetProperty(child, "name", &value, &size) != kSuccess) {
			continue;
		}
		snprintf(what, sizeof(what), "reserved-memory/%s", (char const *)value);
		vayu_guard_reg(node, child, what);
	}
}

/* what this kernel keeps in RAM itself (RAMDisk, TrustCache, ...): each property is one DTMemoryMapRange */
static void
vayu_guard_memory_map(void)
{
	DTEntry node;
	OpaqueDTPropertyIterator iter;
	char const *name;
	DTMemoryMapRange const *range;
	unsigned int size;
	char what[VAYU_MEM_GUARD_WHAT];

	if (SecureDTLookupEntry(NULL, "chosen/memory-map", &node) != kSuccess ||
	    SecureDTInitPropertyIterator(node, &iter) != kSuccess) {
		return;
	}
	while (SecureDTIterateProperties(&iter, &name) == kSuccess) {
		if (strcmp(name, "name") == 0 ||
		    SecureDTGetProperty(node, name, (void const **)&range, &size) != kSuccess ||
		    size != sizeof(DTMemoryMapRange)) {
			continue;
		}
		snprintf(what, sizeof(what), "memory-map/%s", name);
		vayu_guard_keep(range->paddr, range->length, what);
	}
}

/*
 * Read once, from the first check: the tree is mapped from boot (pe_init.c) and stays readable, and what the check
 * needs afterwards are the numbers alone.
 */
static void
vayu_guard_parse(void)
{
	uint32_t on = 0;

	vayu_guard_on = PE_parse_boot_argn("vayu_mem_guard", &on, sizeof(on)) && on != 0;
	if (!vayu_guard_on) {
		return;
	}
	vayu_guard_reserved_memory();
	vayu_guard_memory_map();
	printf("VAYU MEM GUARD: %u range(s) the device tree reserves, %u not read, %u lost: device memory is checked "
	    "against them\n", vayu_guard_count, vayu_guard_unread, vayu_guard_lost);
	for (uint32_t i = 0; i < vayu_guard_count; i++) {
		printf("VAYU MEM GUARD: %s [%#llx, %#llx) %llu KiB\n", vayu_guard_ranges[i].what,
		    vayu_guard_ranges[i].base, vayu_guard_ranges[i].end,
		    (unsigned long long)((vayu_guard_ranges[i].end - vayu_guard_ranges[i].base) >> 10));
	}
	if (vayu_guard_count == 0) {
		printf("VAYU MEM GUARD: nothing to check against: this tree names no reserved range\n");
	}
}

bool
vayu_mem_guard_enabled(void)
{
	if (!vayu_guard_parsed) {
		lck_mtx_lock(&vayu_guard_lock);
		if (!vayu_guard_parsed) {
			vayu_guard_parse();
			vayu_guard_parsed = true;
		}
		lck_mtx_unlock(&vayu_guard_lock);
	}
	return vayu_guard_on != 0;
}

/* 0: the run is clear of everything the tree reserves; n: the n-th range it meets (1-based) */
static uint32_t
vayu_guard_meets(uint64_t base, uint64_t end)
{
	for (uint32_t i = 0; i < vayu_guard_count; i++) {
		if (base < vayu_guard_ranges[i].end && end > vayu_guard_ranges[i].base) {
			return i + 1;
		}
	}
	return 0;
}

/* true: the run meets a range the tree reserves, and must not be handed out */
static bool
vayu_guard_refuse(uint64_t base, vm_size_t bytes, const char *who)
{
	uint64_t end;
	uint32_t hit;

	if (!vayu_mem_guard_enabled() || vayu_guard_count == 0 ||
	    __builtin_add_overflow(base, (uint64_t)bytes, &end) || (hit = vayu_guard_meets(base, end)) == 0) {
		return false;
	}
	if (__atomic_add_fetch(&vayu_guard_refused, 1, __ATOMIC_RELAXED) <= 16) {
		printf("VAYU MEM GUARD: %s: %#llx + %lu KiB meets %s [%#llx, %#llx): given back, not handed to a device\n",
		    who, base, (unsigned long)(bytes >> 10), vayu_guard_ranges[hit - 1].what,
		    vayu_guard_ranges[hit - 1].base, vayu_guard_ranges[hit - 1].end);
	}
	return true;
}

/* ---- the DMA calls ---- */

/* the smallest data cache line (CTR_EL0.DminLine) */
static vm_size_t
vayu_dma_line(void)
{
	uint64_t ctr = __builtin_arm_rsr64("CTR_EL0");

	return (vm_size_t)4 << ((ctr >> 16) & 0xf);
}

kern_return_t vayu_dma_alloc(vm_size_t size, uint64_t max_pa, uint64_t align, vm_offset_t *va, uint64_t *pa);
kern_return_t vayu_dma_alloc_contig_below4g(vm_size_t size, vm_offset_t *va, uint64_t *pa);
void vayu_dma_free(vm_offset_t va, vm_size_t size);
bool vayu_dma_sync_for_device(vm_offset_t va, vm_size_t len);
bool vayu_dma_sync_for_cpu(vm_offset_t va, vm_size_t len);

kern_return_t
vayu_dma_alloc(vm_size_t size, uint64_t max_pa, uint64_t align, vm_offset_t *va, uint64_t *pa)
{
	vm_offset_t addr = 0;
	vm_size_t bytes;
	ppnum_t max_pnum = 0, pnum_mask = 0;
	uint64_t first, last;
	kern_return_t kr;

	*va = 0;
	*pa = 0;
	if (size == 0 || size > (1ULL << 30)) {
		return KERN_INVALID_ARGUMENT;
	}
	bytes = round_page(size);
	if (align != 0) {
		if ((align & (align - 1)) != 0 || align < PAGE_SIZE || (align >> PAGE_SHIFT) > UINT32_MAX) {
			return KERN_INVALID_ARGUMENT;
		}
		pnum_mask = (ppnum_t)((align >> PAGE_SHIFT) - 1);
	}
	if (max_pa != 0) {
		if (max_pa < bytes || (max_pa >> PAGE_SHIFT) == 0 || (max_pa >> PAGE_SHIFT) - 1 > UINT32_MAX) {
			return KERN_INVALID_ARGUMENT;
		}
		max_pnum = (ppnum_t)((max_pa >> PAGE_SHIFT) - 1);    /* the last page number allowed */
	}
	kr = kmem_alloc_contig(kernel_map, &addr, bytes, PAGE_MASK, max_pnum, pnum_mask,
	    KMA_KOBJECT | KMA_DATA | KMA_ZERO | KMA_NOPAGEWAIT, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	/* what the device is given is checked, not assumed: every page where it should be, below the limit */
	first = kvtophys(addr);
	if (first == 0 || (first & PAGE_MASK) != 0 || __builtin_add_overflow(first, (uint64_t)bytes - 1, &last) ||
	    (max_pa != 0 && last >= max_pa) || (align != 0 && (first & (align - 1)) != 0)) {
		kmem_free(kernel_map, addr, bytes);
		return KERN_FAILURE;
	}
	for (vm_size_t off = PAGE_SIZE; off < bytes; off += PAGE_SIZE) {
		if (kvtophys(addr + off) != first + off) {
			kmem_free(kernel_map, addr, bytes);
			return KERN_FAILURE;
		}
	}
	/* vayu_mem_guard=1: a run the tree reserves for someone else is not one this kernel may hand to a device */
	if (vayu_guard_refuse(first, bytes, "contig")) {
		kmem_free(kernel_map, addr, bytes);
		return KERN_FAILURE;
	}
	/* the zeroing's lines out of the cache before the device sees the memory */
	FlushPoC_DcacheRegion(addr, bytes);
	__asm__ volatile ("dsb sy" ::: "memory");
	*va = addr;
	*pa = first;
	return KERN_SUCCESS;
}

kern_return_t
vayu_dma_alloc_contig_below4g(vm_size_t size, vm_offset_t *va, uint64_t *pa)
{
	return vayu_dma_alloc(size, 1ULL << 32, 0, va, pa);
}

void
vayu_dma_free(vm_offset_t va, vm_size_t size)
{
	if (va != 0 && size != 0) {
		kmem_free(kernel_map, va, round_page(size));
	}
}

/* the CPU's writes in [va, va + len) to the point of coherency, and the lines out of the cache: the device may read */
bool
vayu_dma_sync_for_device(vm_offset_t va, vm_size_t len)
{
	vm_size_t line = vayu_dma_line();
	vm_offset_t start = va & ~(line - 1), end;

	if (len == 0 || __builtin_add_overflow(va, len, &end)) {
		return false;
	}
	__asm__ volatile ("dmb sy" ::: "memory");       /* the CPU's stores before the maintenance */
	FlushPoC_DcacheRegion(start, end - start);
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

/*
 * After the device has written [va, va + len): no stale line is left for the CPU to read. Clean+invalidate: a line the
 * CPU did not write since vayu_dma_sync_for_device() is clean, so it is only dropped. The range must be whole cache
 * lines: a partial line would be written back over what the device put in the rest of it (false, nothing done).
 */
bool
vayu_dma_sync_for_cpu(vm_offset_t va, vm_size_t len)
{
	vm_size_t line = vayu_dma_line();
	vm_offset_t end;

	if (len == 0 || ((va | len) & (line - 1)) != 0 || __builtin_add_overflow(va, len, &end)) {
		return false;
	}
	__asm__ volatile ("dsb sy" ::: "memory");       /* the device's completion seen (by the caller) before this */
	FlushPoC_DcacheRegion(va, len);
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

/*
 * vayu_surface_pool=N (default 0, at most 8): keep native full-screen runs below 4 GiB before IOKit, root/COW and GEM
 * allocations. Each slot stays wired for the boot; a surface returns it only after its mappings and GPU/display
 * references are gone. Exhaustion falls back to a normal IOSurface, without another contiguous scan/zone GC.
 *
 * B-f33, why N = 3 kept two slots on real hardware (f32d, 11cc4e72, 8 GB, vayu_surface_pool=3):
 *
 *	VAYU SURFPOOL: reserve slot 0 pa 0xfe848000 bytes 10452992 below4g
 *	VAYU SURFPOOL: reserve slot 1 pa 0xff240000 bytes 10452992 below4g
 *	VAYU SURFPOOL: reserve slot 2 failed (3); keeping 2 slots
 *
 * 0xfe848000 + 0x9f8000 = 0xff240000: the two slots are one 20.9 MB run in the topmost 24.8 MB of the window below
 * 4 GiB (0x100000000 - 0xfe848000), and what is left of that band -- 3.78 MB -- is not the 10.45 MB the third slot
 * needs. The third call came back 3, KERN_NO_SPACE.
 * That is not "SM8150 has no memory below 4 GiB" -- it has ~2 GiB there, and three slots are 31.35 MB of it. It is how
 * the pool asked: three times with one and the same ceiling (vayu_dma_alloc_contig_below4g() -> max_pnum = the last page
 * below 4 GiB), each answer from the top of that window, no check that the addresses came back as a set, and no second
 * question when the top band ran out. The placement was the bug; and two slots instead of three is what made SpringBoard
 * miss a buffer during animations (source=buffer, 120 Hz -> 60 Hz).
 *
 * So with N >= 3 (and, by name, with vayu_surface_pool_plan=1) the slots are planned by vayu_surfpool_f33_math.h
 * instead of hoped for:
 *   - vayu_surface_pool_block (default 1): ONE kmem_alloc_contig() of N x slot, split into the N slots. One 31.35 MB
 *     contiguity is one request, searched over the whole map below the ceiling instead of only at its top.
 *   - vayu_surface_pool_ladder (default 1): failing that, one slot at a time over a ladder of ceilings (the ceiling,
 *     then three quarters of the span above gDramBase, then a half, then a quarter), so a fragmented top band costs a
 *     rung and not a slot.
 *   - vayu_surface_pool_guard_kb (default 2048): the band at the top of the window that is never used, so no slot sits
 *     in the last pages below 4 GiB, where the kernel's own low allocations land.
 *   - vayu_surface_pool_max_mb (default 4096): the ceiling itself (never above 4096).
 *   - vayu_surface_pool_plan=0 (default: 1 for N >= 3, 0 for N = 1 and 2): the f32 path, one call per slot and one
 *     ceiling, kept so the f32d log can be reproduced on purpose.
 * Every address the allocator hands back is checked before it is kept (16K aligned, wholly below the ceiling, outside
 * the guard band, on no page another slot owns); a run that fails the check is given back and the next rung is tried.
 * Fewer slots than asked for is not an error: it is logged with the exact addresses, slot size, alignment, ceiling and
 * return code, and the pool carries on with what it has.
 *
 * With N = 1 or 2 and no vayu_surface_pool_plan argument every line below is the f32 line: one ceiling, one request per
 * slot, the same addresses, the same log.
 */
static struct vayu_surface_pool vayu_surfaces;
static LCK_GRP_DECLARE(vayu_surface_lck_grp, "vayu_surface_pool");
static LCK_MTX_DECLARE(vayu_surface_lock, &vayu_surface_lck_grp);

/* B-f33: how the slots are placed, and what the placement settled on (all zero: the f32 path) */
static bool vayu_surface_pool_planned;          /* the planner is in force for this boot */
static bool vayu_surface_pool_block;            /* vayu_surface_pool_block: one N-slot reservation first */
static bool vayu_surface_pool_ladder;           /* vayu_surface_pool_ladder: retry lower after a KERN_NO_SPACE */
static uint64_t vayu_surface_pool_ceiling = VAYU_F33_GIB4;      /* vayu_surface_pool_max_mb, in bytes */
static uint64_t vayu_surface_pool_guard;        /* vayu_surface_pool_guard_kb, in bytes */

bool vayu_surface_pool_enabled(void);
kern_return_t vayu_surface_pool_alloc(vm_size_t size, vm_offset_t *va, uint64_t *pa);
bool vayu_surface_pool_free(vm_offset_t va, vm_size_t size, uint32_t id);
bool vayu_surface_pool_hold(vm_offset_t va);
void vayu_surface_pool_unhold(vm_offset_t va);
void vayu_surface_pool_snapshot(char *buf, unsigned size);
void vayu_surface_pool_result(const char *caller, int pid, uint32_t id, uint32_t bytes, bool pooled, int result);

/* The slot size the planner can work with: 1..1 GiB and a whole number of pages, else 0 (and the pool stays off). */
static uint64_t
vayu_surface_pool_slot_bytes(void)
{
	uint64_t bytes = (uint64_t)VAYU_SURFACE_POOL_BYTES;

	if (bytes == 0 || (bytes & PAGE_MASK) != 0 || bytes > (1ULL << 30)) {
		return 0;
	}
	return bytes;
}

/*
 * The addresses that come back are checked, not trusted: vayu_f33_validate() -- the same lines the host test runs --
 * over the slots already kept plus the run that was just handed over. false: the run is outside the contract.
 */
static bool
vayu_surface_pool_accept(const uint64_t *pa, uint32_t count, uint64_t bytes)
{
	struct vayu_f33_plan plan;
	uint32_t bad, i;

	if (pa == NULL || count == 0 || count > VAYU_F33_MAX_SLOTS) {
		return false;
	}
	vayu_f33_plan_clear(&plan, bytes);
	for (i = 0; i < count; i++) {
		plan.pa[i] = pa[i];
	}
	plan.slots = count;
	/* (the ceiling the check uses is the one the slots are planned below: the guard band is not a place to live) */
	bad = vayu_f33_validate(&plan, bytes, (uint64_t)PAGE_SIZE,
	    vayu_surface_pool_ceiling - vayu_surface_pool_guard, NULL);
	if (bad != 0) {
		printf("VAYU SURFPOOL: %u run(s) from pa %#llx refused: %s (%#x); given back\n", count, pa[0],
		    vayu_f33_problem(bad), bad);
		return false;
	}
	return true;
}

/* the slots already kept, plus `pa`, as the set the check above wants */
static bool
vayu_surface_pool_accept_one(uint64_t pa, uint64_t bytes)
{
	uint64_t set[VAYU_F33_MAX_SLOTS];
	uint32_t count = 0;

	for (uint32_t i = 0; i < vayu_surfaces.slots && i < VAYU_F33_MAX_SLOTS; i++) {
		set[count++] = vayu_surfaces.pa[i];
	}
	if (count == VAYU_F33_MAX_SLOTS) {
		printf("VAYU SURFPOOL: %u slot(s) already kept: no room to check another\n", count);
		return false;
	}
	set[count++] = pa;
	return vayu_surface_pool_accept(set, count, bytes);
}

/*
 * One slot, from the ceiling ladder (vayu_surfpool_f33_math.h): each rung is one kmem_alloc_contig() through
 * vayu_dma_alloc(), which also applies vayu_mem_guard=1's answer. `rungs_max` 1: the f32 call, one ceiling, no retry.
 */
static kern_return_t
vayu_surface_pool_reserve_slot(uint32_t index, uint64_t bytes, uint32_t rungs_max, uint64_t *used_ceiling)
{
	uint64_t rungs[VAYU_F33_LADDER];
	uint32_t n, i;
	kern_return_t last = KERN_NO_SPACE;

	if (used_ceiling != NULL) {
		*used_ceiling = 0;
	}

	n = vayu_f33_ladder(vayu_surface_pool_ceiling, (uint64_t)gDramBase, bytes, rungs);
	if (n > rungs_max) {
		n = rungs_max;
	}
	if (n == 0) {
		printf("VAYU SURFPOOL: slot %u: no ceiling below %#llx can hold %llu bytes above gDramBase %#llx\n", index,
		    vayu_surface_pool_ceiling, bytes, (unsigned long long)gDramBase);
		return KERN_NO_SPACE;
	}
	for (i = 0; i < n; i++) {
		vm_offset_t va = 0;
		uint64_t pa = 0;
		kern_return_t kr = vayu_dma_alloc((vm_size_t)bytes, rungs[i], 0, &va, &pa);

		if (kr == KERN_SUCCESS && vayu_surface_pool_accept_one(pa, bytes)) {
			vayu_surfaces.va[index] = va;
			vayu_surfaces.pa[index] = pa;
			vayu_surfaces.slots = index + 1;
			if (used_ceiling != NULL) {
				*used_ceiling = rungs[i];
			}
			return KERN_SUCCESS;
		}
		if (kr == KERN_SUCCESS) {
			vayu_dma_free(va, (vm_size_t)bytes);
			last = KERN_FAILURE;            /* (outside the contract: give it back, ask again lower) */
		} else {
			last = kr;
		}
		if (vayu_surface_pool_planned) {
			printf("VAYU SURFPOOL: slot %u: ceiling %#llx (rung %u of %u): %s (%d)\n", index, rungs[i], i + 1, n,
			    vayu_f33_reason((uint32_t)last), last);
		}
	}
	return last;
}

/*
 * One reservation for every slot: N x slot bytes in one kmem_alloc_contig(), split into the slots at pa + k x bytes.
 * All of them or none: the set is checked before any is kept, so a block that fails the contract leaves no slot behind.
 */
static bool
vayu_surface_pool_block_take(uint32_t count, uint64_t bytes)
{
	uint64_t rungs[VAYU_F33_LADDER], total, set[VAYU_F33_MAX_SLOTS];
	uint32_t n, i;

	if (count < 2 || count > VAYU_F33_MAX_SLOTS || bytes > UINT64_MAX / count) {
		return false;
	}
	total = bytes * count;
	if (total > (1ULL << 30)) {
		return false;
	}
	n = vayu_f33_ladder(vayu_surface_pool_ceiling, (uint64_t)gDramBase, total, rungs);
	for (i = 0; i < n; i++) {
		vm_offset_t va = 0;
		uint64_t pa = 0;
		kern_return_t kr = vayu_dma_alloc((vm_size_t)total, rungs[i], 0, &va, &pa);

		if (kr != KERN_SUCCESS) {
			printf("VAYU SURFPOOL: block of %u x %llu bytes: ceiling %#llx (rung %u of %u): %s (%d)\n", count, bytes,
			    rungs[i], i + 1, n, vayu_f33_reason((uint32_t)kr), kr);
			continue;
		}
		for (uint32_t k = 0; k < count; k++) {
			set[k] = pa + (uint64_t)k * bytes;
		}
		if (!vayu_surface_pool_accept(set, count, bytes)) {
			vayu_dma_free(va, (vm_size_t)total);
			continue;
		}
		for (uint32_t k = 0; k < count; k++) {
			vayu_surfaces.va[k] = va + (vm_size_t)k * (vm_size_t)bytes;
			vayu_surfaces.pa[k] = set[k];
		}
		vayu_surfaces.slots = count;
		printf("VAYU SURFPOOL: one reservation of %u slot(s): pa %#llx..%#llx, bytes %llu each, ceiling %#llx, "
		    "top guard %#llx\n", count, pa, set[count - 1] + bytes, bytes, rungs[i], vayu_surface_pool_guard);
		return true;
	}
	return false;
}

static void
vayu_surface_pool_start(void)
{
	uint32_t count = 0, on = 0, contig = 0, arg = 0, block = 1, ladder = 1, guard_kb = 0, max_mb = 0;
	uint64_t bytes;

	PE_parse_boot_argn("vayu_surface_pool", &count, sizeof(count));
	if (!count) {
		return;
	}
	PE_parse_boot_argn("vayu27", &on, sizeof(on));
	PE_parse_boot_argn("vayu_surface_contig", &contig, sizeof(contig));
	if (!on || !contig || count > VAYU_SURFACE_POOL_MAX) {
		printf("VAYU SURFPOOL: disabled (needs vayu27=1 vayu_surface_contig=1 and N=1..%u)\n",
		    VAYU_SURFACE_POOL_MAX);
		return;
	}
	bytes = vayu_surface_pool_slot_bytes();
	if (bytes == 0) {
		printf("VAYU SURFPOOL: disabled: VAYU_SURFACE_POOL_BYTES %u is not 1..1 GiB of whole %lu byte pages\n",
		    (unsigned)VAYU_SURFACE_POOL_BYTES, (unsigned long)PAGE_SIZE);
		return;
	}
	/*
	 * B-f33: N >= 3 is planned; N = 1 and 2 keep the f32 path unless the planner is asked for by name, and
	 * vayu_surface_pool_plan=0 puts even N >= 3 back on it (the f32d log, on purpose).
	 */
	vayu_surface_pool_planned = count >= 3;
	if (PE_parse_boot_argn("vayu_surface_pool_plan", &arg, sizeof(arg))) {
		vayu_surface_pool_planned = arg != 0;
	}
	if (vayu_surface_pool_planned) {
		if (!PE_parse_boot_argn("vayu_surface_pool_block", &block, sizeof(block))) {
			block = 1;
		}
		if (!PE_parse_boot_argn("vayu_surface_pool_ladder", &ladder, sizeof(ladder))) {
			ladder = 1;
		}
		if (!PE_parse_boot_argn("vayu_surface_pool_guard_kb", &guard_kb, sizeof(guard_kb))) {
			guard_kb = (uint32_t)(VAYU_F33_DEFAULT_GUARD >> 10);
		}
		if (!PE_parse_boot_argn("vayu_surface_pool_max_mb", &max_mb, sizeof(max_mb)) || max_mb == 0) {
			max_mb = 4096;
		}
		if (count > VAYU_F33_POOL_CAP) {
			printf("VAYU SURFPOOL: %u slot(s) asked for: at most %u are planned below 4 GiB\n", count,
			    VAYU_F33_POOL_CAP);
			count = VAYU_F33_POOL_CAP;
		}
		vayu_surface_pool_block = block != 0;
		vayu_surface_pool_ladder = ladder != 0;
		vayu_surface_pool_ceiling = (uint64_t)(max_mb > 4096 ? 4096 : max_mb) << 20;
		vayu_surface_pool_guard = (uint64_t)guard_kb << 10;
		if (vayu_surface_pool_guard >= vayu_surface_pool_ceiling) {
			vayu_surface_pool_guard = 0;
		}
		printf("VAYU SURFPOOL: plan %u slot(s) of %llu bytes (%llu KiB, %lu byte aligned), ceiling %#llx, top guard "
		    "%#llx, %s, %s\n", count, bytes, bytes >> 10, (unsigned long)PAGE_SIZE, vayu_surface_pool_ceiling,
		    vayu_surface_pool_guard, vayu_surface_pool_block ? "one reservation first" : "one slot at a time",
		    vayu_surface_pool_ladder ? "ceilings stepped down on failure" : "no retry");
	}
	vayu_surfaces.requested = count;
	if (vayu_surface_pool_planned && vayu_surface_pool_block && vayu_surface_pool_block_take(count, bytes)) {
		/* (the slots are in: nothing left to ask for) */
	} else {
		uint32_t first = vayu_surface_pool_planned ? vayu_surfaces.slots : 0;

		for (uint32_t i = first; i < count; i++) {
			uint32_t rungs = vayu_surface_pool_ladder ? VAYU_F33_LADDER : 1;
			uint64_t used = 0;
			kern_return_t kr = vayu_surface_pool_reserve_slot(i, bytes, rungs, &used);

			if (kr != KERN_SUCCESS) {
				printf("VAYU SURFPOOL: reserve slot %u failed (%d); keeping %u slots\n", i, kr, vayu_surfaces.slots);
				if (vayu_surface_pool_planned) {
					printf("VAYU SURFPOOL: slot %u: %s (%d) for %llu bytes at %lu alignment below %#llx "
					    "(top guard %#llx): %u of %u slot(s) placed, %#llx..%#llx\n", i,
					    vayu_f33_reason((uint32_t)kr), kr, bytes, (unsigned long)PAGE_SIZE,
					    vayu_surface_pool_ceiling, vayu_surface_pool_guard, vayu_surfaces.slots, count,
					    vayu_surfaces.slots != 0 ? vayu_surfaces.pa[0] : 0,
					    vayu_surfaces.slots != 0 ? vayu_surfaces.pa[vayu_surfaces.slots - 1] + bytes : 0);
				}
				break;
			}
			printf("VAYU SURFPOOL: reserve slot %u pa %#llx bytes %u below4g", i, vayu_surfaces.pa[i],
			    VAYU_SURFACE_POOL_BYTES);
			if (vayu_surface_pool_planned) {
				printf(" (ceiling %#llx, guard %#llx, %lu byte aligned)", used,
				    vayu_surface_pool_guard, (unsigned long)PAGE_SIZE);
			}
			printf("\n");
		}
	}
	printf("VAYU SURFPOOL: ready requested=%u slots=%u bytes=%u (f30 EARLY_BOOT, before IOKit/root/COW/GEM)\n",
	    count, vayu_surfaces.slots, vayu_surfaces.slots * VAYU_SURFACE_POOL_BYTES);
	if (vayu_surfaces.slots < count) {
		printf("VAYU SURFPOOL: %u of %u slot(s) below %#llx: callers without one fall back to a normal IOSurface\n",
		    vayu_surfaces.slots, count, vayu_surface_pool_ceiling);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, vayu_surface_pool_start);

bool
vayu_surface_pool_enabled(void)
{
	return vayu_surfaces.requested != 0;
}

kern_return_t
vayu_surface_pool_alloc(vm_size_t size, vm_offset_t *va, uint64_t *pa)
{
	*va = 0;
	*pa = 0;
	lck_mtx_lock(&vayu_surface_lock);
	int slot = vayu_surface_pool_take(&vayu_surfaces, size);
	if (slot >= 0) {
		*va = (vm_offset_t)vayu_surfaces.va[slot];
		*pa = vayu_surfaces.pa[slot];
	}
	lck_mtx_unlock(&vayu_surface_lock);
	if (slot < 0) {
		return KERN_RESOURCE_SHORTAGE;
	}
	/* A different task may get the slot next: clear the entire slot, including the last mapped page. */
	bzero((void *)*va, VAYU_SURFACE_POOL_BYTES);
	(void)vayu_dma_sync_for_device(*va, VAYU_SURFACE_POOL_BYTES);
	return KERN_SUCCESS;
}

/*
 * vayu_mem_guard=1 (iokit/Kernel/arm/SweetSurface.cpp): a device maps this slot and its surface is gone, so the slot
 * keeps its pages and is not taken again until the last holder lets go. false: no room for another holder.
 */
bool
vayu_surface_pool_hold(vm_offset_t va)
{
	bool held = true;

	if (!vayu_surface_pool_enabled()) {
		return true;
	}
	lck_mtx_lock(&vayu_surface_lock);
	held = vayu_surface_pool_hold_at(&vayu_surfaces, (uint64_t)va) != 0;
	lck_mtx_unlock(&vayu_surface_lock);
	if (!held) {
		printf("VAYU SURFPOOL: slot of va %#lx: no room to hold it\n", (unsigned long)va);
	}
	return held;
}

void
vayu_surface_pool_unhold(vm_offset_t va)
{
	if (!vayu_surface_pool_enabled()) {
		return;
	}
	lck_mtx_lock(&vayu_surface_lock);
	vayu_surface_pool_unhold_at(&vayu_surfaces, (uint64_t)va);
	lck_mtx_unlock(&vayu_surface_lock);
}

bool
vayu_surface_pool_free(vm_offset_t va, vm_size_t size, uint32_t id)
{
	if (!vayu_surface_pool_enabled()) {
		return false;
	}
	lck_mtx_lock(&vayu_surface_lock);
	int result = vayu_surface_pool_give(&vayu_surfaces, va, size);
	uint64_t returns = vayu_surfaces.returns;
	uint32_t busy = vayu_surfaces.busy;
	lck_mtx_unlock(&vayu_surface_lock);
	assert(result >= 0);
	if (result > 0 && (returns <= 32 || returns % 64 == 0)) {
		printf("VAYU SURFPOOL: return id=%u busy=%u returns=%llu\n", id, busy, returns);
	}
	return result != 0;
}

void
vayu_surface_pool_snapshot(char *buf, unsigned size)
{
	struct vayu_surface_pool p;
	lck_mtx_lock(&vayu_surface_lock);
	p = vayu_surfaces;
	lck_mtx_unlock(&vayu_surface_lock);
	snprintf(buf, size, "requested=%u slots=%u bytes=%u busy=%u peak=%u takes=%llu misses=%llu returns=%llu "
	    "fallback_ok=%llu fallback_failed=%llu holds_taken=%llu holds_blocked=%llu", p.requested, p.slots,
	    p.slots * VAYU_SURFACE_POOL_BYTES, p.busy, p.peak, p.takes, p.misses, p.returns, p.fallback_ok,
	    p.fallback_failed, p.holds_taken, p.holds_blocked);
}

void
vayu_surface_pool_result(const char *caller, int pid, uint32_t id, uint32_t bytes, bool pooled, int result)
{
	uint64_t events, fallbacks;
	lck_mtx_lock(&vayu_surface_lock);
	if (!pooled) {
		if (result == 0) {
			vayu_surfaces.fallback_ok++;
		} else {
			vayu_surfaces.fallback_failed++;
		}
	}
	fallbacks = vayu_surfaces.fallback_ok + vayu_surfaces.fallback_failed;
	events = vayu_surfaces.takes + fallbacks;
	lck_mtx_unlock(&vayu_surface_lock);
	if (result || events <= 32 || events % 64 == 0 || (!pooled && fallbacks <= 16)) {
		char stats[256];
		vayu_surface_pool_snapshot(stats, sizeof(stats));
		printf("VAYU SURFPOOL: %s[%d] create id=%u size=%u source=%s result=%#x %s\n",
		    caller, pid, id, bytes, pooled ? "pool" : "buffer", result, stats);
	}
}

/* ---- vayu_mem_diag=1 ---- */

extern vm_map_address_t physmap_base, physmap_end;     /* arm_vm_init.c */
extern unsigned int vayu_pmap_alias_pages;              /* pmap.c: managed pages made non-WB, their WB alias kept */
void vayu_wcomb_report(void);
void vayu_mem_diag_run(void);

static const uint64_t vayu_diag_magic = 0x5641595544494147ULL;   /* "VAYUDIAG" */

/*
 * One buffer, both CPU aliases (the kernel map's and the physical aperture's, both WB): every page where kvtophys says
 * and WB in the pmap, a pattern written through one alias and read through the other, around the sync calls.
 */
static bool
vayu_diag_buffer(const char *what, vm_offset_t va, uint64_t pa, vm_size_t bytes)
{
	vm_offset_t alias = (vm_offset_t)phystokv(pa);
	bool ok = true, pages = true;
	unsigned int bad_attr = 0, bad_word = 0;

	for (vm_size_t off = 0; off < bytes; off += PAGE_SIZE) {
		ppnum_t pn = (ppnum_t)atop(pa + off);

		/* pp -> pa -> pp in 64 bits, and both aliases on the same page */
		if (ptoa((uint64_t)pn) != pa + off || kvtophys(va + off) != pa + off ||
		    phystokv(pa + off) != alias + off) {
			pages = false;
		}
		if ((pmap_cache_attributes(pn) & VM_WIMG_MASK) != VM_WIMG_DEFAULT) {
			bad_attr++;
		}
	}
	for (vm_size_t off = 0; off < bytes; off += sizeof(uint64_t)) {
		((volatile uint64_t *)va)[off / sizeof(uint64_t)] = (pa + off) ^ vayu_diag_magic;
	}
	(void)vayu_dma_sync_for_device(va, bytes);
	for (vm_size_t off = 0; off < bytes; off += sizeof(uint64_t)) {
		if (((volatile uint64_t *)alias)[off / sizeof(uint64_t)] != ((pa + off) ^ vayu_diag_magic)) {
			bad_word++;
		}
		((volatile uint64_t *)alias)[off / sizeof(uint64_t)] = ~((pa + off) ^ vayu_diag_magic);
	}
	(void)vayu_dma_sync_for_device(alias, bytes);
	if (!vayu_dma_sync_for_cpu(va, bytes)) {
		ok = false;
	}
	for (vm_size_t off = 0; off < bytes; off += sizeof(uint64_t)) {
		if (((volatile uint64_t *)va)[off / sizeof(uint64_t)] != ~((pa + off) ^ vayu_diag_magic)) {
			bad_word++;
		}
	}
	ok = ok && pages && bad_attr == 0 && bad_word == 0;
	printf("VAYU MEM: %s: %lu KiB at pa %#llx..%#llx, va %#lx, aperture %#lx: pages %s, %u non-WB page(s), %u bad "
	    "word(s): %s\n", what, (unsigned long)(bytes >> 10), pa, pa + bytes - 1, (unsigned long)va, (unsigned long)alias,
	    pages ? "where kvtophys says" : "NOT where kvtophys says", bad_attr, bad_word, ok ? "PASS" : "FAIL");
	return ok;
}

void
vayu_mem_diag_run(void)
{
	const uint64_t g4 = 1ULL << 32, win_end = gDramBase + gDramSize;
	const vm_size_t bytes = 64 * 1024;
	bool pass = true;
	vm_offset_t va = 0;
	uint64_t pa = 0;
	kern_return_t kr;

	printf("VAYU MEM: build: PAGE_SIZE %lu, __ARM_16K_PG__ 1, ARM_LARGE_MEMORY undefined, XNU_MONITOR 0, "
	    "__ARM_PTE_PHYSMAP__ 0, kernel VA [%#lx, %#lx], D-cache line %lu\n", (unsigned long)PAGE_SIZE,
	    (unsigned long)VM_MIN_KERNEL_ADDRESS, (unsigned long)VM_MAX_KERNEL_ADDRESS, (unsigned long)vayu_dma_line());
	printf("VAYU MEM: window (gDram) [%#llx, %#llx) %llu MiB; managed (gPhys) [%#lx, %#lx); mem_size %lu MiB, "
	    "max_mem %llu MiB\n", gDramBase, win_end, gDramSize >> 20, gPhysBase, gPhysBase + gPhysSize,
	    (unsigned long)(mem_size >> 20), max_mem >> 20);
	printf("VAYU MEM: physical aperture [%#lx, %#lx), gVirtBase %#lx; extra RAM: %u range(s), %u page(s)\n",
	    (unsigned long)physmap_base, (unsigned long)physmap_end, gVirtBase, hakios_extra_ram_count,
	    hakios_extra_ram_pages);
	for (unsigned int i = 0; i < hakios_extra_ram_count; i++) {
		printf("VAYU MEM: extra RAM [%#llx, %#llx)\n", hakios_extra_ram[i].pa, hakios_extra_ram[i].end);
	}
	if (gDramSize == 0 || PAGE_SIZE != 16384 || (gDramBase & PAGE_MASK) != 0) {
		pass = false;
	}
	vayu_wcomb_report();
	printf("VAYU MEM: %u managed page(s) made non-WB by pmap_set_cache_attributes() (their aperture alias stays WB)\n",
	    os_atomic_load(&vayu_pmap_alias_pages, relaxed));

	/* vayu_mem_guard=1: what the check is against, and what it has refused so far */
	if (vayu_mem_guard_enabled()) {
		char stats[256];

		printf("VAYU MEM GUARD: on: %u range(s) reserved by the tree, %u not read, %u lost; %llu run(s) refused\n",
		    vayu_guard_count, vayu_guard_unread, vayu_guard_lost, vayu_guard_refused);
		for (uint32_t i = 0; i < vayu_guard_count; i++) {
			printf("VAYU MEM GUARD: %s [%#llx, %#llx)\n", vayu_guard_ranges[i].what,
			    vayu_guard_ranges[i].base, vayu_guard_ranges[i].end);
		}
		vayu_surface_pool_snapshot(stats, sizeof(stats));
		printf("VAYU MEM GUARD: %s\n", stats);
	} else {
		printf("VAYU MEM: vayu_mem_guard=0: device memory is not checked against what the tree reserves\n");
	}

	/* below 4 GiB, for 32-bit DMA masters (MDP, ...) */
	kr = vayu_dma_alloc_contig_below4g(bytes, &va, &pa);
	if (gDramBase < g4) {
		if (kr != KERN_SUCCESS) {
			printf("VAYU MEM: below 4 GiB: no %lu KiB (%d) although the window starts at %#llx: FAIL\n",
			    (unsigned long)(bytes >> 10), kr, gDramBase);
			pass = false;
		} else {
			pass = vayu_diag_buffer("below 4 GiB", va, pa, bytes) && pa + bytes <= g4 && pass;
			vayu_dma_free(va, bytes);
		}
	} else if (kr == KERN_SUCCESS) {
		printf("VAYU MEM: below 4 GiB: got pa %#llx from a window above 4 GiB: FAIL\n", pa);
		vayu_dma_free(va, bytes);
		pass = false;
	} else {
		printf("VAYU MEM: below 4 GiB: none (the window starts at %#llx): 32-bit DMA needs memory the loader names\n",
		    gDramBase);
	}

	/* at or above 4 GiB: aligned to 4 GiB, then 1 GiB, then 256 MiB, until a buffer lies above it */
	if (win_end > g4) {
		static const uint64_t aligns[] = { 1ULL << 32, 1ULL << 30, 1ULL << 28, 1ULL << 24 };
		vm_offset_t held[4] = {};
		bool found = false;

		for (unsigned int i = 0; i < sizeof(aligns) / sizeof(aligns[0]) && !found; i++) {
			kr = vayu_dma_alloc(bytes, 0, aligns[i], &va, &pa);
			if (kr != KERN_SUCCESS) {
				continue;
			}
			if (pa >= g4) {
				found = true;
				pass = vayu_diag_buffer("above 4 GiB", va, pa, bytes) && pass;
				vayu_dma_free(va, bytes);
			} else {
				held[i] = va;   /* kept until the end, so the next try lands elsewhere */
			}
		}
		for (unsigned int i = 0; i < sizeof(held) / sizeof(held[0]); i++) {
			vayu_dma_free(held[i], bytes);
		}
		if (!found) {
			printf("VAYU MEM: above 4 GiB: no contiguous %lu KiB found there (the window ends at %#llx): FAIL\n",
			    (unsigned long)(bytes >> 10), win_end);
			pass = false;
		}
	} else {
		printf("VAYU MEM: above 4 GiB: the window ends at %#llx, nothing to test\n", win_end);
	}
	/* the contract's refusals */
	if (vayu_dma_sync_for_cpu(0x1000 + 8, 64) || vayu_dma_alloc(0, 0, 0, &va, &pa) == KERN_SUCCESS ||
	    vayu_dma_alloc(bytes, 0, 3 * PAGE_SIZE, &va, &pa) == KERN_SUCCESS) {
		printf("VAYU MEM: an unaligned sync or a bad allocation was not refused: FAIL\n");
		pass = false;
	}
	printf("VAYU MEM: diag %s\n", pass ? "PASS" : "FAIL");
}
