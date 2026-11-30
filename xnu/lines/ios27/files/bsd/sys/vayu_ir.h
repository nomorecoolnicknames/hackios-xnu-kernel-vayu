/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * (bsd/sys/vayu_12377_abi.h) and registers vayu_ir_quiesce() itself (bsd/sys/vayu_loader.h), where the 8796 line
 * called vayu_ir_init() from bsd/dev/hakios.input.c and vayu_ir_quiesce() by name from osfmk/arm64/loader_return.c.
 */
/*
 * The IR blaster of the POCO X3 Pro (vayu, SM8150-AC): QUP wrapper 0 SE1, spi@884000
 * (registers at physical 0x00884000, 0x4000 bytes, vayu.dtb), driven as a raw MOSI bit
 * stream at 1.92 MHz with 32-bit words, bsd/dev/vayu_ir.c.
 *
 *   vayu_ir27=1    map the SE, a read-only probe, then /dev/vayu-ir (0666); also needs vayu27=1
 *
 * The loader owns the pins (GPIO 114-117, qup1, TLMM exception 7) and the SE clock
 * (GCC exception 7a, vayu_ir_clk=1, 19.2 MHz TCXO); XNU writes neither TLMM nor GCC.
 * A write() to /dev/vayu-ir is one SPI TX-only transfer: the bytes ARE the waveform.
 */
#ifndef _SYS_VAYU_IR_H_
#define _SYS_VAYU_IR_H_

void vayu_ir_init(void);                /* boot-arg vayu_ir27=1; nothing at all without it */
void vayu_ir_quiesce(void);             /* at the run's end and on a panic: cancel/abort a transfer in flight */

#endif /* _SYS_VAYU_IR_H_ */
