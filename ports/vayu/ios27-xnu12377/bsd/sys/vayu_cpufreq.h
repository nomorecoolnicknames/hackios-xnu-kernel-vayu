/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * Origin: rb-k33 daily5-tree b192a29 bsd/sys/vayu_cpufreq.h (B-CPUF): the start and the way back are a VAYU_HOOK and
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

/*
 * B-f33: the floor cpufreq_busy_floor / cpufreq_compile_boost / cpufreq_wake_boost holds under that group now, in MHz
 * (0: none -- nothing asked for it, or the temperature/SDP row refused it).  For the display driver's scroll line, as
 * vayu_cpufreq_rows() is: it says whether a slow frame was the governor or the throttle.  bsd/dev/vayu_cpufreq_f33_logic.h.
 */
uint32_t vayu_cpufreq_floor_mhz(uint32_t domain);

__END_DECLS

#endif /* _SYS_VAYU_CPUFREQ_H_ */
