/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * loader_quiesce_register() here (bsd/dev/vayu_cpufreq.c), not calls by name.
 */
/*
 * The processor cores' clock on the POCO X3 Pro (vayu, SM8150-AC), bsd/dev/vayu_cpufreq.c. Nothing is done unless the
 * boot args say vayu27=1 cpufreq=1 cpufreq_vayu=1 (or vayu_thermal_monitor=1) and the loader's device tree is the
 * phone's: the addresses and the register layout are that SoC's.
 */
#ifndef _SYS_VAYU_CPUFREQ_H_
#define _SYS_VAYU_CPUFREQ_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

/* the row of each OSM group (0 small, 1 big, 2 prime core) and its MHz now; UINT32_MAX / 0: not managed */
void vayu_cpufreq_rows(uint32_t row[3], uint32_t mhz[3]);

__END_DECLS

#endif /* _SYS_VAYU_CPUFREQ_H_ */
