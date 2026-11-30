/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * The sensors DSP (SLPI) of the POCO X3 Pro (vayu, SM8150-AC): bsd/dev/vayu_slpi.c.
 *
 * vayu_slpi_init() from where vayu_audio_init() was, and vayu_slpi_quiesce() by name from loader_return(); here the
 * driver is a VAYU_HOOK of its own (sys/vayu_12377_abi.h, VAYU_PHASE_AFTER_DEVFS) and registers its two quiet paths
 * itself (sys/vayu_loader.h). Everything it needs of the SoC -- the shared memory, RPMh, GLINK, QRTR, PAS -- is the
 */
#ifndef _SYS_VAYU_SLPI_H_
#define _SYS_VAYU_SLPI_H_

#ifdef KERNEL
void vayu_slpi_init(void);      /* the VAYU_HOOK: reads vayu_sensors27, starts the SLPI's thread */
void vayu_slpi_stop(void);      /* the orderly end of a run: the streams end and the SLPI is stopped */
void vayu_slpi_quiesce(void);   /* a panic's way back: no locks, no printf, no sleeping */
#endif

#endif /* _SYS_VAYU_SLPI_H_ */
