/*
 * vayu's USB controller (POCO X3 Pro, SM8150), bsd/dev/vayu_usbnet.c and bsd/dev/vayu_usbnet_ecm.c.
 *
 * Boot-arg vayu_usbnet=1: a look at the controller as the loader's UEFI left it, reading only.
 * vayu_usbnet=2: take it from the loader (usb_handover=1) and enumerate as CDC-ECM; no interface.
 * vayu_usbnet=3: and carry frames, between the host's usb0 and this kernel's en2: configd configures en2
 *   (DHCP from the host) through its IOKit object; usbnet_static=1 sets 10.11.0.2/24 and the default
 *   route through 10.11.0.1 from the kernel instead.
 * usb_handover=1 without vayu_usbnet= means level 3.
 *
 * vayu_usbnet.c owns the controller: the registers, the DMA area, the endpoint commands, the event
 * buffer and the thread that polls it. Everything above DWC3 -- descriptors, the control endpoint's
 * state machine, the two bulk rings, the notification endpoint, the ifnet -- is vayu_usbnet_ecm.c's.
 * What the two share is in this file: the register offsets, the TRB and endpoint-command bits, the
 * DMA layout, and the calls between them.
 * vayu_usb_ncm=1 (default 0): the function is CDC-NCM instead of CDC-ECM -- the same two interfaces,
 * the same three endpoints and the same en2, with the NCM descriptors, the NCM class requests and the
 * NTB-16 blocks on the bulk endpoints instead of bare frames. Linux's cdc_ncm, macOS and Windows'
 * usbncm.sys drive it; nothing above the interface changes, so the NBD and the command ports on en2
 * do not notice which of the two is running.
 * vayu_usb_recover=1 (default 0): the rings and ep0 are brought back after the cable was pulled and
 * put back and after the host slept on the bus (a suspend the host does not follow with a
 * SET_CONFIGURATION), and what should be running and is not is started from the event loop.
 */
#ifndef _SYS_VAYU_USBNET_H_
#define _SYS_VAYU_USBNET_H_

#include <mach/mach_types.h>
#include <stdbool.h>
#include <stdint.h>

void vayu_usbnet_init(void);
/* loader_return.c, on the way back to the loader: the controller, if this kernel took it. */
void vayu_usbnet_quiesce(void);

/* ---- the controller's side, for the ECM side ------------------------------------------------- */

uint32_t vayu_usbnet_level(void);       /* 1, 2 or 3: the boot-arg's level */
uint32_t vayu_usbnet_ip(void);          /* usbnet_ip: 10.11.0.2, one uint32 */
uint64_t vayu_usbnet_events(void);      /* events processed, for the half-minute line */

uint32_t vayu_usbnet_rd(vm_offset_t offset);
void vayu_usbnet_wr(vm_offset_t offset, uint32_t value);

/* One endpoint command, polled to completion (gadget.c:397 dwc3_send_gadget_ep_cmd).
 * Returns 0, or the command's status (bits 12-15) / 0x10 for "no completion in 10 ms". */
int vayu_usbnet_ep_cmd(unsigned int phys, uint32_t cmd, uint32_t param0, uint32_t param1, uint32_t param2);
/* ... and with the transfer resource index a STARTTRANSFER is answered with (core.h:477). */
int vayu_usbnet_ep_cmd_rsc(unsigned int phys, uint32_t cmd, uint32_t param0, uint32_t param1, uint32_t param2,
    uint32_t *rsc);
/* SETEPCONFIG (gadget.c:670). action: 0 = INIT, 2 = MODIFY (core.h's DEPCFG_ACTION, bits 30-31). */
int vayu_usbnet_ep_config(unsigned int phys, uint32_t type, uint32_t maxpacket, uint32_t fifo, uint32_t binterval,
    bool xfer_in_progress, uint32_t action);

vm_offset_t vayu_usbnet_dma_va(vm_offset_t offset);
uint64_t vayu_usbnet_dma_pa(vm_offset_t offset);
void vayu_usbnet_clean(vm_offset_t va, vm_size_t len);  /* dc cvac: ours written before the device reads */
void vayu_usbnet_inval(vm_offset_t va, vm_size_t len);  /* dc civac: the device's written before we read */

/* One TRB: address, size, control (HWO last, as gadget.c:1173 requires), then cleaned. */
void vayu_usbnet_trb(vm_offset_t trb, uint64_t buffer_pa, uint32_t size, uint32_t ctrl);
/* The SETUP TRB on ep0 OUT, armed again (ep0.c: dwc3_ep0_out_start) -- no state of the ECM side's. */
void vayu_usbnet_setup_arm(void);
void vayu_usbnet_setup_done(void);

/* ---- the ECM side, for the event loop -------------------------------------------------------- */

void vayu_usbnet_ecm_init(void);        /* level 3: en2 and its address, once the controller runs */
void vayu_usbnet_ecm_ep_event(unsigned int phys, uint32_t event, uint32_t status, uint32_t param);
void vayu_usbnet_ecm_disconnect(void);
void vayu_usbnet_ecm_reset(void);
void vayu_usbnet_ecm_connect(void);
void vayu_usbnet_ecm_counters(void);
/* vayu_usb_recover=1 only: ULSTCNG's link state, and one look per pass of the event loop at what
 * should be running and is not. Both do nothing when the boot-arg is absent. */
void vayu_usbnet_ecm_link(uint32_t state);
void vayu_usbnet_ecm_tick(void);

/* ---- the MTP function, for the descriptors and the event loop (bsd/dev/vayu_usbnet_mtp.c) -------- */

/* vayu_usb_mtp=1: the argument, and whether the function is part of this configuration. */
bool vayu_usbnet_mtp_wanted(void);
/* SET_CONFIGURATION(1)/(0): the three endpoints of the function on or off. False when nothing runs. */
bool vayu_usbnet_mtp_configure(bool on);
/* A bus reset, a disconnect: the rings are the controller's no more. */
void vayu_usbnet_mtp_reset(void);
/* The interface and its three endpoints, appended to the configuration descriptor at CONFIG (LENGTH bytes of it
 * already there, CAP bytes in the buffer), which also fixes wTotalLength and bNumInterfaces: the descriptor's new
 * length, LENGTH itself when the argument is not given or the buffer is too small. */
uint32_t vayu_usbnet_mtp_config(uint8_t *config, uint32_t length, uint32_t cap);
/* One endpoint event of EP3 OUT/IN or EP4 IN. */
void vayu_usbnet_mtp_ep_event(unsigned int phys, uint32_t event, uint32_t status);
/* The event loop, once a pass: vayu_usb_mtp_events=1 only, the store re-walked for ObjectAdded. */
void vayu_usbnet_mtp_tick(void);

/* ---- registers the ECM side touches (the rest is vayu_usbnet.c's) ----------------------------- */

#define USB_DCFG                0xc700  /* DCFG: SET_ADDRESS writes DEVADDR here (ep0.c:649) */
#define USB_DALEPENA            0xc720  /* DALEPENA: one bit per physical endpoint */
#define USB_DCFG_DEVADDR        (0x7fu << 3)

/* ---- TRB control, core.h:730-747 ------------------------------------------------------------- */

#define USB_TRB_HWO             (1u << 0)
#define USB_TRB_LST             (1u << 1)
#define USB_TRB_CHN             (1u << 2)
#define USB_TRB_CSP             (1u << 3)
#define USB_TRB_TYPE(n)         (((n) & 0x3f) << 4)
#define USB_TRB_ISP_IMI         (1u << 10)
#define USB_TRB_IOC             (1u << 11)

#define USB_TRBCTL_NORMAL       1
#define USB_TRBCTL_CONTROL_SETUP 2
#define USB_TRBCTL_CONTROL_STATUS2 3
#define USB_TRBCTL_CONTROL_STATUS3 4
#define USB_TRBCTL_CONTROL_DATA 5
#define USB_TRBCTL_LINK         8

struct vayu_usbnet_trb {
	uint32_t bpl;
	uint32_t bph;
	uint32_t size;
	uint32_t ctrl;
};

/* ---- endpoint commands and their parameters, core.h:475-505, gadget.h:31-54 ------------------- */

#define USB_DEPCMD_DEPSTARTCFG      0x09
#define USB_DEPCMD_ENDTRANSFER      0x08
#define USB_DEPCMD_UPDATETRANSFER   0x07
#define USB_DEPCMD_STARTTRANSFER    0x06
#define USB_DEPCMD_CLEARSTALL       0x05
#define USB_DEPCMD_SETSTALL         0x04
#define USB_DEPCMD_SETTRANSFRESOURCE 0x02
#define USB_DEPCMD_SETEPCONFIG      0x01

#define USB_DEPCMD_CMDIOC       (1u << 8)
#define USB_DEPCMD_CMDACT       (1u << 10)
#define USB_DEPCMD_FORCERM      (1u << 11)      /* HIPRI_FORCERM, for ENDTRANSFER */
#define USB_DEPCMD_PARAM(n)     ((uint32_t)(n) << 16)
#define USB_DEPCMD_GET_RSC(n)   (((n) >> 16) & 0x7f)

#define USB_DEPCFG_TYPE_CONTROL 0
#define USB_DEPCFG_TYPE_BULK    2
#define USB_DEPCFG_TYPE_INTR    3

#define USB_DEPCFG_XFER_COMPLETE_EN     (1u << 8)
#define USB_DEPCFG_XFER_IN_PROGRESS_EN  (1u << 9)
#define USB_DEPCFG_XFER_NOT_READY_EN    (1u << 10)

/* Endpoint events, core.h:1257-1264. */
#define USB_DEPEVT_XFERCOMPLETE     1
#define USB_DEPEVT_XFERINPROGRESS   2
#define USB_DEPEVT_XFERNOTREADY     3
#define USB_DEPEVT_EPCMDCMPLT       7

/* ---- the DMA area (vayu_usbnet.c allocates it; the arithmetic is there) ----------------------- */

#define USB_EVENT_SIZE          4096
#define USB_TRB_SLOTS           32      /* TRBs per bulk ring: 0-30 data, 31 the link TRB back to 0 */
#define USB_TRB_DATA            31      /* the data slots of each ring */
#define USB_FRAME_MAX           2048
#define USB_MAXPACKET           512

/*
 * TRBs 16 bytes apart, as the controller walks them (a ring or a chain is contiguous memory). The
 * whole area is made uncacheable for the CPU once (vayu_usbnet.c dma_area(): pmap_set_cache_attributes,
 * VM_WIMG_WCOMB), so the CPU and the controller never disagree about a line holding several TRBs;
 * vayu_usbnet_clean/inval are only barriers then.
 */
#define USB_TRB_STRIDE          16

/* ---- the descriptor types and the transfer types the two functions' tables use (USB 2.0, 9.3-9.6) ---------- */

#define USB_DT_INTERFACE        4
#define USB_DT_ENDPOINT         5
#define USB_ENDPOINT_XFER_BULK  2
#define USB_ENDPOINT_XFER_INT   3

#define USB_DMA_EVENTS          0x0000
#define USB_DMA_EP0_TRB         0x1000
#define USB_DMA_EP0_SETUP       0x1040
#define USB_DMA_EP0_DATA        0x1080
#define USB_EP0_DATA_MAX        0x200       /* USB_DMA_EP0_DATA up to USB_DMA_OUT_TRB: ep0's own buffer */
#define USB_DMA_OUT_TRB         0x1280      /* 32 TRBs */
#define USB_DMA_IN_TRB          0x1480      /* 32 TRBs */
#define USB_DMA_NOTIFY_TRB      0x1680
#define USB_DMA_NOTIFY_DATA     0x16c0
#define USB_DMA_OUT_DATA        0x2000      /* 32 x 2048 */
#define USB_DMA_IN_DATA         0x12000     /* 32 x 2048 */
/* vayu_usb_mtp=1 only (bsd/dev/vayu_usbnet_mtp.c): the MTP function's own blocks, appended after
 * everything above so that the ECM/NCM layout is untouched when the argument is not given. */
#define USB_DMA_MTP_OUT_TRB     0x22000     /* 8 TRBs */
#define USB_DMA_MTP_IN_TRB      0x22080     /* 8 TRBs */
#define USB_DMA_MTP_EVT_TRB     0x22100
#define USB_DMA_MTP_EVT_DATA    0x22140     /* 28 bytes: one event */
#define USB_DMA_MTP_OUT_DATA    0x24000     /* 8 x 2048 */
#define USB_DMA_MTP_IN_DATA     0x28000     /* 8 x 2048 */
#define USB_DMA_SIZE            0x2c000

/* ---- the physical endpoints: phys = 2 * epnum + direction (IN = 1), gadget.c:700 --------------- */

#define USB_EP_EP0OUT           0
#define USB_EP_EP0IN            1
#define USB_EP_NOTIFY           3       /* EP1 IN: the CDC notifications, 16 bytes */
#define USB_EP_OUT              4       /* EP2 OUT: the host's frames */
#define USB_EP_IN               5       /* EP2 IN: ours */
/*
 * vayu_usb_mtp=1 (default 0: not one of these is used, configured or in a descriptor): the MTP function's
 * three endpoints. EP3 is the container pair (the host's on OUT, ours on IN) and EP4 IN is PTP's event
 * endpoint, which the class requires even though nothing here queues an event on it yet: a host that finds
 * no event endpoint does not treat the interface as MTP.
 */
#define USB_EP_MTP_OUT          6       /* EP3 OUT */
#define USB_EP_MTP_IN           7       /* EP3 IN */
#define USB_EP_MTP_EVT          9       /* EP4 IN */
#define USB_MTP_MAXPACKET       512
#define USB_MTP_EVT_MAXPACKET   28
#define USB_MTP_EVT_INTERVAL    9       /* 2^9 x 125 us = 32 ms, PTP's bInterval in high speed */

/* DSTS.USBLNKST, bits 18-21 (vayu_usbnet.c reads it at the ULSTCNG event): 3 is U3, which in high
 * speed is the bus suspended (gadget.c: dwc3_gadget_linksts, DWC3_LINK_STATE_U3). */
#define USB_LINK_SUSPEND        3

#endif /* _SYS_VAYU_USBNET_H_ */
