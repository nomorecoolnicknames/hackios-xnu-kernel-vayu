/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * hakios_spmi_lock/unlock in bsd/dev/hakios.buttons.c:129-147, hakios_smmu_lock in bsd/dev/hakios.wifi.c:196-198,
 * vayu_rsc_tcs_lock/unlock in bsd/dev/vayu_pas.c:990-1068 (+ bsd/sys/vayu_pas.h:106-114), hakios_tl in
 * bsd/dev/hakios.input.c:40-59. Same authors; rewritten for xnu-12377 in one file with one owner .
 */
/*
 * VAYU: the locks and the trace line that several vayu drivers share (bsd/dev/vayu_locks.c). On the 8796 line each
 * lived in the first driver that needed it and the others declared it extern; here they have one owner, so a driver
 * port (A-K5 WLED, A-K6, A-K7 buttons/haptics/QUP, A-K8 GPU, the radio and audio later) brings no copy of its own:
 *
 *   hakios_spmi_lock/unlock     the SPMI arbiter of the PMICs: one transfer at a time (two at once and it drops one).
 *                               A spin lock (preemption off): hold it only for one transfer, never sleep inside.
 *                               The prototype is the one sys/hakios.input.h (Scion's, S9 drivers) declares too.
 *   vayu_spmi_fast()            0 (the boot argument absent or 0): one poll of the arbiter's status word of up to
 *                               VAYU_SPMI_WAIT_US keeps the lock, and with it preemption, off. 1: the same wait cut in
 *                               slices of VAYU_SPMI_FAST_POLL_US, the lock given back between them and the pause spent
 *                               outside it, where the other processors run (s08: a 2 ms hold, three tries deep, is
 *                               what the preemption watchdog in PANIC mode is for). Read by vayu_spmi.c and
 *                               vayu_wled.c, which do the polling.
 *   hakios_smmu_lock/unlock     the apps SMMU's stream match registers and context banks: finding a free one and taking
 *                               it. A mutex. 8796 callers wrote lck_mtx_lock(&hakios_smmu_lock) on a global object;
 *                               here it is a call (the object is private).
 *   vayu_rsc_tcs_lock/unlock    TCS 0 of the apps RSC (0x18220000): the one RPMh command slot every vayu driver writes
 *                               (PAS, cpufreq's bandwidth vote, QUP, Wi-Fi, BT rails, ADSP, MPSS). Waits up to 60 s,
 *                               saying who holds it after 1 s and every 5 s, then fails the request; with interrupts off,
 *                               during a panic or after vayu_rsc_tcs_quiescing() it is not taken (SHUTDOWN): the caller
 *                               goes on unlocked, as on the 8796 line at the end of a run. Only HELD needs an unlock.
 *                               A port of vayu_pas.h drops its copy of the enum and includes this header.
 *   hakios_tl(fmt, ...)         a driver's trace line straight into the loader's log (sys/vayu_loader.h), so a live
 *                               look at that log misses none: formatted on the stack (191 characters at most, longer is
 *                               cut), no lock but the loader log's bounded one, no allocation -- usable with interrupts
 *                               off and from a quiesce. The format's text carries its own "\n".
 *
 * None of this does anything by itself: no hardware is touched here. vayu27=1 vayu_locks_test=1 runs a self-test of
 * the locks before the root (no SMC, no SPMI, no RPMh).
 */
#ifndef _SYS_VAYU_LOCKS_H_
#define _SYS_VAYU_LOCKS_H_

#ifdef KERNEL
#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

void hakios_spmi_lock(void);
void hakios_spmi_unlock(void);

/*
 * The waits of the SPMI arbiter, one transfer at a time under hakios_spmi_lock() (bsd/dev/vayu_spmi.c, bsd/dev/vayu_wled.c).
 * VAYU_SPMI_WAIT_US is the whole wait of one transfer, as the 8796 line and A-K5 had it; VAYU_SPMI_FAST_POLL_US is the
 * longest one poll of the status word may hold the lock with vayu_spmi_fast=1 (default 0).
 */
#define VAYU_SPMI_WAIT_US       2000
#define VAYU_SPMI_FAST_POLL_US  200
int vayu_spmi_fast(void);               /* vayu_spmi_fast=1, read once: 0 as it always was, 1 with the lock in slices */

void hakios_smmu_lock(void);
bool hakios_smmu_try_lock(void);
void hakios_smmu_unlock(void);

enum vayu_rsc_tcs_result {
	VAYU_RSC_TCS_FAILED,     /* the wait ran out: leave the slot alone */
	VAYU_RSC_TCS_HELD,
	VAYU_RSC_TCS_SHUTDOWN,   /* not taken, and the caller goes on without it: the end of a run (or interrupts off) */
};
enum vayu_rsc_tcs_result vayu_rsc_tcs_lock(const char *who);
void vayu_rsc_tcs_unlock(void);
/* from here on vayu_rsc_tcs_lock() answers SHUTDOWN (a driver's stop/quiesce on the way back to the loader) */
void vayu_rsc_tcs_quiescing(void);

void hakios_tl(const char *format, ...) __printflike(1, 2);

__END_DECLS
#endif /* KERNEL */

#endif /* _SYS_VAYU_LOCKS_H_ */
