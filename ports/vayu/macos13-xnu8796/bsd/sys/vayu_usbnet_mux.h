/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * Native Apple USBMux v2 composite USB gadget + in-kernel loopback TCP
 * multiplexer for POCO X3 Pro (vayu), supporting both iOS 16.5 (XNU 8796)
 * and iOS 27 (XNU 12377) alongside CDC-ECM/NCM (en2, 10.11.0.2).
 *
 * Opt-in boot-args (both default 0):
 *   vayu_usb_mux=1        Expose Interface 2 (Apple USBMux ff/fe/02) on EP3
 *                         OUT/IN (phys 6 & 7, TX FIFO 3) alongside CDC-ECM.
 *   vayu_usb_apple_vid=1  Use per-interface device class (0x00), Apple VID
 *                         0x05ac / PID 0x12a8, and a deterministic 40-char
 *                         hex UDID serial string so Linux usbmuxd & macOS
 *                         Finder/iTunes bind Interface 2 while cdc_ether
 *                         keeps Interface 0+1 (en2 / 5141 / 5143) alive.
 */
#ifndef _SYS_VAYU_USBNET_MUX_H_
#define _SYS_VAYU_USBNET_MUX_H_

#include <stdbool.h>
#include <stdint.h>

/* Boot-arg queries (cached once on first call; strictly false when absent/0). */
bool vayu_usbnet_mux_wanted(void);
bool vayu_usbnet_apple_vid_wanted(void);

/* Device descriptor override (returns 18 if vayu_usb_apple_vid=1, else 0). */
uint32_t vayu_usbnet_mux_device_desc(uint8_t *out, uint32_t cap);

/* String descriptor override for indices 1..3 when vayu_usb_apple_vid=1 (else 0). */
uint32_t vayu_usbnet_mux_string_desc(uint32_t index, const uint8_t *mac, uint8_t *out, uint32_t cap);

/* Optional verbatim 40-char hex UDID setter (to match lockdownd UniqueDeviceID). */
bool vayu_usbnet_mux_set_udid(const char *udid);

/* Apple vendor EP0 handler (bRequest=0x52): returns 1 (IN data), 0 (status-only), -1 (unhandled). */
int vayu_usbnet_mux_vendor_req(uint8_t type, uint8_t req, uint16_t value, uint16_t index,
    uint16_t wlength, uint8_t *out, uint32_t *out_len);

/* Append Interface 2 (ff/fe/02, EP3 IN/OUT) to config descriptor when vayu_usb_mux=1. */
uint32_t vayu_usbnet_mux_config(uint8_t *config, uint32_t length, uint32_t cap, uint32_t maxpacket);

/* SET_CONFIGURATION(1)/(0): enable or disable EP3 OUT/IN (phys 6 & 7, TX FIFO 3). */
bool vayu_usbnet_mux_configure(bool on, uint32_t maxpacket);

/* USB bus reset or disconnect: stop rings and close all active loopback streams. */
void vayu_usbnet_mux_reset(void);

/* DWC3 endpoint event dispatcher for EP3 OUT (phys 6) and EP3 IN (phys 7). */
void vayu_usbnet_mux_ep_event(unsigned int phys, uint32_t event, uint32_t status);

/* Non-blocking per-pass event-loop poll: drains loopback sockets and pumps EP3 IN. */
void vayu_usbnet_mux_tick(void);

/* Periodic counter summary (called from vayu_usbnet_ecm_counters()). */
void vayu_usbnet_mux_counters(void);

#endif /* _SYS_VAYU_USBNET_MUX_H_ */
