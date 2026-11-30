/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * VAYU: RPMh votes through TCS 0 of the application processors' RSC (0x18220d00), for the drivers that have to ask
 * the resource power manager for a regulator: bsd/dev/vayu_rpmh.c.
 *
 * vayu_rpmh_address()/vayu_rpmh_send() in its PAS driver and every other driver (cpufreq, QUP, Wi-Fi, BT) called them
 * there. This base has no PAS driver, so the two calls live in a file of their own, on this base's one TCS lock
 * (vayu_rsc_tcs_lock(), bsd/dev/vayu_locks.c) and the register sequence of bsd/dev/vayu_qup_spi.c that
 * bsd/dev/vayu_cpufreq.c:595-651 already votes with. First user: bsd/dev/vayu_bt.c's step 4 (ldoa7, ldoc2, ldoc11).
 *
 * Nothing here is on by itself: no caller votes without its own boot-argument, and a vote is the only write.
 */
#ifndef _SYS_VAYU_RPMH_H_
#define _SYS_VAYU_RPMH_H_

#ifdef KERNEL
#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

/* The RPMh address of that resource ("ldoa7", "ldoc11", a BCM name) in the boot loader's command database: 0, not
 * there. Read-only: it maps the database (0x85f20000 or boot-arg vayu_cmd_db) and walks it. From a thread. */
uint32_t vayu_rpmh_address(const char *name);

/* Those values written to those addresses through TCS 0, waited for. One to four commands at a time. false: RPMh has
 * not said done, the slot stayed busy, or the TCS lock was not taken -- then nothing of ours is left in the slot. The
 * caller holds no lock: this takes the apps RSC's one (vayu_rsc_tcs_lock()) and polls without sleeping. From a thread. */
bool vayu_rpmh_send(const uint32_t addresses[], const uint32_t values[], unsigned count, const char *who);

__END_DECLS
#endif /* KERNEL */

#endif /* _SYS_VAYU_RPMH_H_ */
