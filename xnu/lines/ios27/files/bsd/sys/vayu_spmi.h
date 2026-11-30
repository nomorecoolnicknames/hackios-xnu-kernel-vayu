/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 */
/*
 * VAYU: one register of a PMIC peripheral read through the SPMI arbiter, for drivers that only look at a PMIC (the
 * thermal throttle's temperature alarms and charger port in bsd/dev/vayu_cpufreq.c, the keys in bsd/dev/vayu_buttons.c):
 * bsd/dev/vayu_spmi.c.
 */
#ifndef _SYS_VAYU_SPMI_H_
#define _SYS_VAYU_SPMI_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

/*
 * `id' = slave << 8 | peripheral (0x224: PM8150B's temperature alarm). Read only: no PMIC register is ever written;
 * the one write is the observer channel's command word that asks the arbiter for the read. false: not the phone, the
 * arbiter is not version 5, no channel is that peripheral's, or the read failed. From a thread, interrupts on (it maps
 * the arbiter on the first call).
 */
bool hakios_spmi_peek(uint16_t id, uint8_t reg, uint8_t *value);

__END_DECLS

#endif /* _SYS_VAYU_SPMI_H_ */
