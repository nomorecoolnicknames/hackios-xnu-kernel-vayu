/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * vayu_cell*.c, vayu_sms.c, vayu_voice*.c) had one switch per driver there and no switch for the domain.
 *
 * start QMI clients of its own, and a run without the modem has nothing for these files to talk to; with
 * vayu_cell27 absent every entry point below returns before it allocates, binds a thread or maps a register, so the
 * behaviour of this base is the base's own. With vayu_cell27=1 the 8796 line's own arguments decide in addition
 * (vayu_ipa=N, vayu_cell=N, vayu_sms=N, vayu_call=N, vayu_cell_data=1, ...): none of their defaults changes.
 *
 * Reads the argument once (a boot argument does not change while the kernel runs) and answers false when the
 * platform expert cannot parse it, which is what "absent" is.
 */
#ifndef _SYS_VAYU_CELL27_H_
#define _SYS_VAYU_CELL27_H_

#ifdef KERNEL
#include <stdbool.h>
#include <stdint.h>
#include <pexpert/pexpert.h>

/* Is the cellular domain of this base asked for? vayu_cell27=1 only; any other value, or none, is off. */
static inline bool
vayu_cell27_on(void)
{
	static int64_t asked = -1;       /* -1: not read yet */
	uint32_t value = 0;

	if (asked < 0) {
		asked = (PE_parse_boot_argn("vayu_cell27", &value, sizeof(value)) && value == 1) ? 1 : 0;
	}
	return asked == 1;
}

#endif /* KERNEL */
#endif /* _SYS_VAYU_CELL27_H_ */
