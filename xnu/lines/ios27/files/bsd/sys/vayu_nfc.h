/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * 8796 ones), and the probe starts from its own VAYU_HOOK after /dev is up (bsd/sys/vayu_12377_abi.h), where that
 * line called vayu_nfc_init() from bsd/dev/hakios.input.c.
 */
/*
 * NFC on the POCO X3 Pro (vayu, SM8150): the entry points of bsd/dev/vayu_nfc.c.
 *
 * That file looks at the phone's NFC controller, a NXP PN553 at I2C address 0x28 on
 * i2c@a84000 (QUP serial engine 9), and -- behind this port's TLMM exception -- talks NCI
 * to it over two bit-banged pins. Nothing here runs unless boot-arg vayu_nfc27=N asks for
 * it; step 1 is read-only, steps 2-4 need vayu_nfc_xnu_tlmm=1. The nfcd bridge
 * (vayu_nfc_ios >= 2) is a second user of the same bus.
 *
 * The facts, with their sources:
 *
 *   the chip    NXP PN553. Vendor HAL config libnfc-nxp.conf NXP_NFC_CHIP=0x07
 *               (TheMuppets/proprietary_vendor_xiaomi_vayu, lineage-22.2, :241); its clock
 *               NXP_SYS_CLK_SRC_SEL=0x02 (PLL) at 19.2 MHz (:39, :50).
 *   the node    live DT firmware/vayu/dt/recovery-live.dtb, decompiled live.dts:23428-23440:
 *               nq@28 with qcom,nq-irq GPIO 47, qcom,nq-ven GPIO 102, qcom,nq-firm GPIO 48,
 *               qcom,nq-clkreq GPIO 113. Its bus pins: GPIO 39 SDA and 40 SCL, function
 *               qup9 (qupv3_se9_i2c_active, live.dts:12617-12631).
 *   TLMM        pinctrl-sm8150.c: NORTH tile 0x03900000 (39, 40, 102), EAST tile
 *               0x03500000 (47, 48); cfg = tile + 0x1000 * pin, io = cfg + 4.
 *               cfg [1:0] pull, [5:2] function, [8:6] drive ((n + 1) * 2 mA), [9] output
 *               enable; io bit 0 is the input level, bit 1 the output value.
 *   the vendor  MiCode vayu-r-oss drivers/nfc/nq-nci.c (0c9888aa): IRQ rising edge, read
 *               only while it is high (:219-245, :1479); 1 ms after every write (:331);
 *               power on = FIRM 0, VEN 1, 10 ms each (:637-646).
 *
 * Boot-args: vayu_nfc27=N runs steps 1..N and stops at the first that fails; N is 1..4 (vayu27=1 as well).
 * vayu_nfc_xnu_tlmm=1 allows the pin writes of steps >= 2 (pins 39/40 only, cfg bit 9
 * and io bit 1, given back after every transaction); vayu_nfc_secs=S is step 3's polling
 * time (default 120, max 3600); vayu_nfc_tech=MASK selects NFC-A/B/F/V (default 0x7,
 * bit 3 is ISO15693); vayu_nfc_pause=MS sleeps before step 1 (default 2000).
 *
 * This port's rule still stands: XNU does not write TLMM outside that exception, and the
 * PN553's FIRM pin is never raised (no firmware download, no write to the chip's flash).
 */

#ifndef _SYS_VAYU_NFC_H_
#define _SYS_VAYU_NFC_H_

#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

/*
 * The NFC probe and, with vayu_nfc_xnu_tlmm=1, steps 2-4: one kernel thread that prints
 * what it finds and returns. It leaves every pin as it found it.
 */
extern void vayu_nfc_init(void);

/*
 * The nfcd bridge (boot-arg vayu_nfc_ios >= 2): the PN553's raw NCI packets go to the
 * callback, and nfcd's packets are written to the chip. start returns 0 or EBUSY, ENODEV,
 * EPERM, EIO (dead bus); send returns 0 or EIO. RX failures back off; a dead bus stops the bridge.
 * stop is safe when no bridge runs.
 */
typedef void (*vayu_nfc_rx_fn)(const uint8_t *packet, unsigned length);

extern int vayu_nfc_bridge_start(vayu_nfc_rx_fn rx);
extern int vayu_nfc_bridge_send(const uint8_t *packet, unsigned length);
extern void vayu_nfc_bridge_stop(void);

__END_DECLS

#endif /* _SYS_VAYU_NFC_H_ */
