/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * bsd/dev/vayu_gov_target.h: the frequency the proportional governor (bsd/dev/vayu_cpufreq.c, cpufreq_gov_prop=1)
 * asks of a group for one sample -- a pure function, so that tools/vayu/tests/b-i27b/test_gov_target.c checks the very
 * code the kernel runs.
 *
 * `share` is the busiest core's busy share of the interval in per cent, measured at the frequency the group ran at
 * (`now_khz`); `head` the headroom in per cent (cpufreq_gov_head, 125).
 *
 * Without cpufreq_gov_util (util false) the target is the work scaled to the clock it ran at: now x share x head. That
 * keeps a group on its slowest row for any load under 100/head (80 %): 60 % busy at 300 MHz asks for 225 MHz, and the
 * row never rises -- B-I27b's P34s (7 CPUs): the clusters sat at 300/710/825 MHz with their busiest cores 40-75 % busy,
 * and SpringBoard's first frame never came. Only a saturated core (>= 90 %) doubles the clock.
 *
 * With cpufreq_gov_util=1 the share is taken of the group's top frequency, as Linux's ondemand does
 * (drivers/cpufreq/cpufreq_ondemand.c od_update(): freq_next = load * policy->cpuinfo.max_freq / 100, and the maximum
 * itself above up_threshold): top x share x head, and a saturated core goes to the top at once. A light load still asks
 * for a slow row (10 % -> 12.5 % of the top); a busy one gets the clock its latency needs, not only its throughput.
 */
#ifndef _VAYU_GOV_TARGET_H_
#define _VAYU_GOV_TARGET_H_

#include <stdbool.h>
#include <stdint.h>

#define VAYU_GOV_SATURATED      90      /* per cent: the busiest core had no idle time to speak of */

static inline uint64_t
vayu_gov_target_khz(uint32_t now_khz, uint32_t top_khz, uint32_t share, uint32_t head, bool util)
{
	if (util) {
		return share >= VAYU_GOV_SATURATED ? (uint64_t)top_khz : (uint64_t)top_khz * share / 100 * head / 100;
	}
	return share >= VAYU_GOV_SATURATED ? 2ULL * now_khz : (uint64_t)now_khz * share / 100 * head / 100;
}

#endif /* _VAYU_GOV_TARGET_H_ */
