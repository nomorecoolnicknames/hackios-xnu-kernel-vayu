/* Copyright (c) 2026 HakiOS. APSL-2.0; see APPLE_LICENSE. */
#ifndef _SYS_VAYU_UFS_ROOT_H_
#define _SYS_VAYU_UFS_ROOT_H_

#include "vayu_ufs_mailbox.h"

static inline int
ufs_mailbox_operation_allowed(uint32_t op, uint32_t part, uint64_t lba, uint64_t count, int bcb_part)
{
	return op == BLOCK_OP_READ || (op == BLOCK_OP_WRITE && bcb_part >= 0 && part == (uint32_t)bcb_part &&
	           lba == 0 && count == 1);
}

static inline int
ufs_root_partition(const struct loader_block_part *table, uint32_t parts, const char *name, uint32_t *index)
{
	uint32_t found = 0, selected = 0;

	if (!name || !name[0] || parts > BLOCK_MAX_PARTS) {
		return EINVAL;
	}
	if (!strcmp(name, "userdata") || !strcmp(name, "darwin") || strcmp(name, "ios27")) {
		return EACCES;
	}
	for (uint32_t i = 0; i < parts; i++) {
		if (strnlen(table[i].name, sizeof(table[i].name)) == sizeof(table[i].name)) {
			return EINVAL;
		}
		if (!strcmp(table[i].name, name)) {
			selected = i;
			found++;
		}
	}
	if (found != 1) {
		return found ? EEXIST : ENOENT;
	}
	if (table[selected].flags || table[selected].block_size != 4096 || table[selected].blocks < 256 ||
	    table[selected].blocks > UINT64_MAX / 4096 || table[selected].start_lba == 0 ||
	    table[selected].blocks > UINT64_MAX - table[selected].start_lba) {
		return EINVAL;
	}
	*index = selected;
	return 0;
}

#endif /* _SYS_VAYU_UFS_ROOT_H_ */
