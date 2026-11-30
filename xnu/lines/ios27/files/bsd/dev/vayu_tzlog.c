/*
 * I27-RESET: vayu_tzlog_ro=1 takes a startup snapshot; vayu_tzlog_live=1 polls every 2 s in the
 * existing thermal thread. Both default to 0. No SMC, IRQ, PMIC, IMEM or buffer writes.
 * Source: MiCode/Xiaomi_Kernel_OpenSource vayu-r-oss drivers/firmware/qcom/tz_log.c
 * and ds-sm8150.dtsi tz-log@146bf720 (0x3000; hyp address/size at +0x410/+0x414).
 * The IMEM words contain pointers, NOT an inline tzdbg_t. Only firmware-declared buffers are read.
 */
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <mach/vm_prot.h>
#include <pexpert/pexpert.h>
#include <pexpert/boot.h>
#include <sys/vayu_dma_compat.h>
#include <sys/systm.h>
#include <sys/vayu_mdp.h>
#include <sys/vayu_tzlog.h>
#include "vayu_tzlog_format.h"

#define TZ_IMEM 0x146bf720UL
#define TZ_SIZE 0x3000u
#define HYP_MAX_SIZE 0x10000u

static struct diag_source {
	const char *name;
	vm_offset_t map;
	uint32_t size;
	uint32_t ring_off, ring_len;
	uint16_t wrap, pos;
	bool hyp, seen;
} sources[2] = { { .name = "tz" }, { .name = "hyp", .hyp = true } };
static uint8_t snapshot[HYP_MAX_SIZE];
static uint32_t live;

static void
diag_read(struct diag_source *s, bool startup)
{
	struct vayu_diag_ring r;
	if (!s->map) {
		return;
	}
	/* Copy aligned words from Device memory; parse the local copy, never packed MMIO structures. */
	for (uint32_t i = 0; i < s->size; i += 4) {
		uint32_t word = *(volatile const uint32_t *)(s->map + i);
		memcpy(snapshot + i, &word, 4);
	}
	if (startup) {
		printf("tzlog-ro: %s magic=%#x header=%#x cpus/reset=%#x/%#x\n", s->name,
		    vayu_diag_u32(snapshot), vayu_diag_u32(snapshot + 4),
		    vayu_diag_u32(snapshot + 8), vayu_diag_u32(snapshot + 20));
	}
	if (!vayu_diag_ring(snapshot, s->size, s->hyp, &r)) {
		if (startup) {
			printf("tzlog-ro: %s unsupported or malformed ring (no payload read beyond declared size)\n", s->name);
		}
		return;
	}
	uint32_t pos_off = s->hyp ? 12 : r.off - 4;
	uint32_t current = *(volatile const uint32_t *)(s->map + pos_off);
	if (current != vayu_diag_u32(snapshot + pos_off)) {
		if (startup) {
			printf("tzlog-ro: %s producer moved during snapshot; deferred to live poll\n", s->name);
		}
		return;
	}
	if (s->ring_off != r.off || s->ring_len != r.len) {
		s->seen = false;
	}
	if (startup && !s->hyp) {
		uint32_t cpus = vayu_diag_u32(snapshot + 8), off = vayu_diag_u32(snapshot + 20);
		if (off >= 40 && vayu_diag_span(off, cpus * 8, s->size) && off + cpus * 8 <= r.off - 4) {
			for (uint32_t cpu = 0; cpu < cpus; cpu++) {
				printf("tzlog-ro: reset cpu%u type=%#x count=%u\n", cpu,
				    vayu_diag_u32(snapshot + off + cpu * 8), vayu_diag_u32(snapshot + off + cpu * 8 + 4));
			}
		}
	}
	uint32_t n = s->seen ? vayu_diag_new_bytes(&r, s->wrap, s->pos) : r.wrap ? r.len : r.pos;
	if (n > 4096) {
		printf("tzlog-ro: %s overrun/tail: %u bytes omitted\n", s->name, n - 4096);
		n = 4096;
	}
	uint32_t at = (r.pos + r.len - n) % r.len;
	char line[193];
	unsigned used = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t c = snapshot[r.off + (at + i) % r.len];
		if (c == '\n' || used == sizeof(line) - 1) {
			line[used] = 0;
			if (used) {
				printf("tzlog-%s: %s\n", s->name, line);
			}
			used = 0;
		}
		if (c != '\n' && c != '\r' && c != 0) {
			line[used++] = c >= 32 && c < 127 ? c : '.';
		}
	}
	if (used) {
		line[used] = 0;
		printf("tzlog-%s: %s\n", s->name, line);
	}
	s->wrap = r.wrap;
	s->pos = r.pos;
	s->seen = true;
	s->ring_off = r.off;
	s->ring_len = r.len;
}

static void
diag_map(struct diag_source *s, uint32_t pa, uint32_t size)
{
	/* Firmware gives 32-bit PAs. Reject null, misalignment, wrapping and XNU's own cached RAM window. */
	const boot_args *ba = (const boot_args *)PE_state.bootArgs;
	uint64_t end = (uint64_t)pa + size;
	if (pa < 0x10000000u || (pa & 3) || size < 40 || (size & 3) || size > HYP_MAX_SIZE ||
	    end > 0x100000000ULL || (pa < ba->physBase + ba->memSize &&
	    end > ba->physBase)) {
		printf("tzlog-ro: %s refused firmware buffer pa=%#x size=%#x\n", s->name, pa, size);
		return;
	}
	s->map = ml_io_map_with_prot(pa, size, VM_PROT_READ);
	s->size = size;
	printf("tzlog-ro: %s firmware buffer pa=%#x size=%#x map=%s (read only)\n",
	    s->name, pa, size, s->map ? "ok" : "failed");
}

void
vayu_tzlog_init(void)
{
	uint32_t once = 0;
	PE_parse_boot_argn("vayu_tzlog_ro", &once, sizeof(once));
	PE_parse_boot_argn("vayu_tzlog_live", &live, sizeof(live));
	if ((!once && !live) || !vayu_display_hw_present()) {
		live = 0;
		return;
	}
	vm_offset_t imem = ml_io_map_with_prot(TZ_IMEM, 0x418, VM_PROT_READ);
	if (!imem) {
		return;
	}
	uint32_t tz = *(volatile const uint32_t *)imem;
	uint32_t hyp = *(volatile const uint32_t *)(imem + 0x410);
	uint32_t size = *(volatile const uint32_t *)(imem + 0x414);
	printf("tzlog-ro: IMEM %#lx tz=%#x hyp=%#x hyp_size=%#x\n", TZ_IMEM, tz, hyp, size);
	diag_map(&sources[0], tz, TZ_SIZE);
	diag_map(&sources[1], hyp, size);
	for (unsigned i = 0; i < 2; i++) {
		diag_read(&sources[i], true);
	}
}

void
vayu_tzlog_poll(void)
{
	if (live) {
		for (unsigned i = 0; i < 2; i++) {
			diag_read(&sources[i], false);
		}
	}
}
