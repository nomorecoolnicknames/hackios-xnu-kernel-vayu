/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * Kernel glue interface for Apple CarPlay EP0 role-switch signaling and
 * sysctl telemetry (`kern.vayu_carplay_state`) on POCO X3 Pro (vayu / SM8150).
 *
 * Opt-in boot-args (both default 0):
 *   vayu_carplay=1           Accept Apple Vendor EP0 bRequest=0x51 (USB role
 *                            switch request) with a 0-byte status ACK and set
 *                            role_switch_pending=1 + role_switch_count++.
 *   vayu_carplay_otg_swap=1  Explicit second opt-in allowing deferred OTG swap
 *                            readiness signaling (otg_swap_ready=1). NEVER
 *                            flips DWC3 GCTL.PRTCAPDIR inside EP0 and NEVER
 *                            writes PMIC VBUS registers.
 */
#ifndef _SYS_VAYU_USBNET_CARPLAY_H_
#define _SYS_VAYU_USBNET_CARPLAY_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/vayu_carplay_proto.h>

/* Boot-arg queries (cached once on first call; strictly false when absent/0). */
bool vayu_usbnet_carplay_wanted(void);
bool vayu_usbnet_carplay_otg_swap_wanted(void);

/*
 * Apple CarPlay Vendor EP0 handler (bRequest=0x51):
 *   Returns  0 if handled (0-byte status stage ACK, role_switch_pending=1),
 *   Returns -1 if vayu_carplay=0 (zero side effects) or request does not match.
 */
int vayu_usbnet_carplay_vendor_req(uint8_t type, uint8_t req, uint16_t value,
    uint16_t index, uint16_t wlength, uint8_t *out, uint32_t *out_len);

/* USB bus reset / disconnect hook: clears transient pending flag, keeps counters. */
void vayu_usbnet_carplay_reset(void);

/* Populate a snapshot of kern.vayu_carplay_state. */
void vayu_usbnet_carplay_get_state(vayu_cp_sysctl_state_t *out);

#endif /* _SYS_VAYU_USBNET_CARPLAY_H_ */
