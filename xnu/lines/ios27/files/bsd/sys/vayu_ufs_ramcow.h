/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 * Distributed under the Apple Public Source License 2.0; see APPLE_LICENSE.
 */
#ifndef _SYS_VAYU_UFS_RAMCOW_H_
#define _SYS_VAYU_UFS_RAMCOW_H_

/* The caller serializes all operations, including flush. Backend has no write callback. */
#include <stdint.h>
#include <stddef.h>

#define UFS_COW_PAGE 16384u

struct ufs_cow {
	uint64_t size, limit, used, pages;
	size_t map_bytes, index_bytes;
	uint8_t *map;
	uint8_t **data;
	void *context;
	void *(*alloc)(void *, size_t);
	void (*release)(void *, void *, size_t);
	int (*read_base)(void *, uint64_t, void *, size_t);
};

static inline int
ufs_cow_present(const struct ufs_cow *c, uint64_t page)
{
	return (c->map[page / 8] >> (page % 8)) & 1;
}

static inline void
ufs_cow_destroy(struct ufs_cow *c)
{
	if (c->data) {
		for (uint64_t i = 0; i < c->pages; i++) {
			if (c->data[i]) {
				c->release(c->context, c->data[i], UFS_COW_PAGE);
			}
		}
		c->release(c->context, c->data, c->index_bytes);
	}
	if (c->map) {
		c->release(c->context, c->map, c->map_bytes);
	}
	c->data = NULL;
	c->map = NULL;
	c->used = 0;
}

/* Call with a zeroed, unused instance and callbacks installed. Limit includes bitmap and page index. */
static inline int
ufs_cow_init(struct ufs_cow *c, uint64_t size, uint64_t limit)
{
	uint64_t pages = size / UFS_COW_PAGE + (size % UFS_COW_PAGE != 0);

	if (!size || pages > (SIZE_MAX - UFS_COW_PAGE) / sizeof(*c->data)) {
		return EINVAL;
	}
	c->size = size;
	c->limit = limit;
	c->pages = pages;
	c->index_bytes = ((size_t)pages * sizeof(*c->data) + UFS_COW_PAGE - 1) & ~(size_t)(UFS_COW_PAGE - 1);
	c->map_bytes = ((size_t)((pages + 7) / 8) + UFS_COW_PAGE - 1) & ~(size_t)(UFS_COW_PAGE - 1);
	c->used = c->index_bytes + c->map_bytes;
	if (c->used > limit || limit - c->used < UFS_COW_PAGE) {
		c->used = 0;
		return ENOSPC;
	}
	c->map = c->alloc(c->context, c->map_bytes);
	if (!c->map) {
		c->used = 0;
		return ENOMEM;
	}
	memset(c->map, 0, c->map_bytes);
	c->data = c->alloc(c->context, c->index_bytes);
	if (!c->data) {
		ufs_cow_destroy(c);
		return ENOMEM;
	}
	memset(c->data, 0, c->index_bytes);
	return 0;
}

static inline int
ufs_cow_read(struct ufs_cow *c, uint64_t offset, void *dst, size_t len)
{
	uint8_t *out = dst;

	if (offset > c->size || len > c->size - offset) {
		return EINVAL;
	}
	while (len) {
		uint64_t page = offset / UFS_COW_PAGE;
		size_t skip = offset % UFS_COW_PAGE, take = UFS_COW_PAGE - skip;
		int error;

		if (take > len) {
			take = len;
		}
		if (ufs_cow_present(c, page)) {
			memcpy(out, c->data[page] + skip, take);
		} else {
			/* Coalesce clean pages so enabling COW does not split every base read into 16K requests. */
			while (take < len && !ufs_cow_present(c, (offset + take) / UFS_COW_PAGE)) {
				size_t next = len - take;
				if (next > UFS_COW_PAGE) {
					next = UFS_COW_PAGE;
				}
				take += next;
			}
			error = c->read_base(c->context, offset, out, take);
			if (error) {
				return error;
			}
		}
		offset += take;
		out += take;
		len -= take;
	}
	return 0;
}

static inline int
ufs_cow_write(struct ufs_cow *c, uint64_t offset, const void *src, size_t len)
{
	uint64_t first, last, needed = 0;
	const uint8_t *in = src;
	int error = 0;

	if (offset > c->size || len > c->size - offset) {
		return EINVAL;
	}
	if (!len) {
		return 0;
	}
	first = offset / UFS_COW_PAGE;
	last = (offset + len - 1) / UFS_COW_PAGE;
	for (uint64_t i = first; i <= last; i++) {
		needed += !ufs_cow_present(c, i);
	}
	if (needed > (c->limit - c->used) / UFS_COW_PAGE) {
		return ENOSPC;
	}
	/* Prepare every new page before changing any old page. Failed writes leave the overlay unchanged. */
	for (uint64_t i = first; i <= last; i++) {
		uint64_t at = i * UFS_COW_PAGE;
		size_t bytes = c->size - at < UFS_COW_PAGE ? (size_t)(c->size - at) : UFS_COW_PAGE;

		if (ufs_cow_present(c, i)) {
			continue;
		}
		c->data[i] = c->alloc(c->context, UFS_COW_PAGE);
		if (!c->data[i]) {
			error = ENOMEM;
			break;
		}
		if (offset > at || offset + len < at + bytes) {
			error = c->read_base(c->context, at, c->data[i], bytes);
			if (error) {
				break;
			}
		}
	}
	if (error) {
		for (uint64_t i = first; i <= last; i++) {
			if (!ufs_cow_present(c, i) && c->data[i]) {
				c->release(c->context, c->data[i], UFS_COW_PAGE);
				c->data[i] = NULL;
			}
		}
		return error;
	}
	c->used += needed * UFS_COW_PAGE;
	while (len) {
		uint64_t page = offset / UFS_COW_PAGE;
		size_t skip = offset % UFS_COW_PAGE, take = UFS_COW_PAGE - skip;

		if (take > len) {
			take = len;
		}
		memcpy(c->data[page] + skip, in, take);
		c->map[page / 8] |= (uint8_t)(1u << (page % 8));
		offset += take;
		in += take;
		len -= take;
	}
	return 0;
}

#endif /* _SYS_VAYU_UFS_RAMCOW_H_ */
