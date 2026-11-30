/* Copyright (c) 2026 HakiOS. Distributed under APSL-2.0; see APPLE_LICENSE. */
#ifndef _ARM_VAYU_SURFACE_POOL_H_
#define _ARM_VAYU_SURFACE_POOL_H_

#include <stdint.h>
#include <stdbool.h>

#define VAYU_SURFACE_POOL_MAX 8u
#define VAYU_SURFACE_POOL_BYTES (638u * 16384u) /* 1080x2400 BGRA, 4352-byte rows */

/* All operations, including snapshots, are serialized by the caller. */
struct vayu_surface_pool {
	uint64_t va[VAYU_SURFACE_POOL_MAX], pa[VAYU_SURFACE_POOL_MAX];
	uint32_t requested, slots, busy, peak, mask;
	/* vayu_mem_guard=1: per slot, the devices that still map it (a returned but mapped slot is not handed out) */
	uint32_t holds[VAYU_SURFACE_POOL_MAX];
	uint64_t takes, misses, returns, fallback_ok, fallback_failed, holds_taken, holds_blocked;
};

static inline int
vayu_surface_pool_slot(const struct vayu_surface_pool *p, uint64_t va)
{
	for (uint32_t i = 0; i < p->slots; i++) {
		if (va >= p->va[i] && va - p->va[i] < VAYU_SURFACE_POOL_BYTES) {
			return (int)i;
		}
	}
	return -1;
}

/* 1: held (or no such slot, which holds nothing); 0: no room for another holder of this slot */
static inline int
vayu_surface_pool_hold_at(struct vayu_surface_pool *p, uint64_t va)
{
	int slot = vayu_surface_pool_slot(p, va);

	if (slot < 0) {
		return 1;
	}
	if (p->holds[slot] == UINT32_MAX) {
		return 0;
	}
	p->holds[slot]++;
	p->holds_taken++;
	return 1;
}

static inline void
vayu_surface_pool_unhold_at(struct vayu_surface_pool *p, uint64_t va)
{
	int slot = vayu_surface_pool_slot(p, va);

	if (slot >= 0 && p->holds[slot] != 0) {
		p->holds[slot]--;
	}
}

static inline int
vayu_surface_pool_take(struct vayu_surface_pool *p, uint64_t size)
{
	if (size != 0 && size <= VAYU_SURFACE_POOL_BYTES) {
		for (uint32_t i = 0; i < p->slots; i++) {
			if (!(p->mask & (1u << i))) {
				/* a slot a device still maps keeps its pages: the next owner would clear them under it */
				if (p->holds[i] != 0) {
					p->holds_blocked++;
					continue;
				}
				p->mask |= 1u << i;
				p->takes++;
				if (++p->busy > p->peak) {
					p->peak = p->busy;
				}
				return (int)i;
			}
		}
	}
	p->misses++;
	return -1;
}

/* 0: not ours; 1: returned; -1: ours, but invalid (must never be freed to VM). */
static inline int
vayu_surface_pool_give(struct vayu_surface_pool *p, uint64_t va, uint64_t size)
{
	for (uint32_t i = 0; i < p->slots; i++) {
		if (va >= p->va[i] && va - p->va[i] < VAYU_SURFACE_POOL_BYTES) {
			if (va != p->va[i] || !size || size > VAYU_SURFACE_POOL_BYTES || !(p->mask & (1u << i))) {
				return -1;
			}
			p->mask &= ~(1u << i);
			p->busy--;
			p->returns++;
			return 1;
		}
	}
	return 0;
}

#endif
