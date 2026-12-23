/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * CDC-ECM on vayu's USB controller: the upper half of bsd/dev/vayu_usbnet.c (levels 2 and 3).
 *
 * vayu_usbnet=2: the descriptors and the control endpoint, so that the host enumerates the phone
 * as an Ethernet device (Linux's cdc_ether says "new high-speed USB device"); nothing is carried.
 * vayu_usbnet=3: also the two bulk endpoints, the notification endpoint and en2 -- the host's usb0
 * at the other end of the cable, 10.11.0.2/24 on this side.
 *
 * The shape is Linux's drivers/usb/gadget/function/{f_ecm.c,u_ether.c}: a control interface with
 * the CDC functional descriptors (header, union, Ethernet networking) and an interrupt IN endpoint
 * for the notifications, then a data interface whose alternate setting 1 has the two bulk
 * endpoints. High speed only; string 4 carries the host's MAC address, ours is 02:a0:b0:c0:d0:02.
 *
 * The control endpoint is one TRB rewritten for each stage, ep0.c's three-stage flow polled from
 * the event thread: SETUP -> DATA (IN only: nothing here expects the host to send us data) ->
 * STATUS -> SETUP. The bulk rings are Linux's in what the controller sees (gadget.c: TRBs and link TRBs
 * back to the first, no LST, so the transfer never ends and UPDATETRANSFER tells the controller about
 * new TRBs), but with one data TRB per cache line, a link TRB beside it (sys/vayu_usbnet.h): the memory
 * is write-back on 12377 and each line is written by one side at a time.
 *
 * Origin: rb-k33 nbd d0e149d bsd/dev/vayu_usbnet_ecm.c (the 8796 line). Ported to xnu-12377 (A-K6): the ring
 * layout above; a frame whose length is a multiple of 512 gets one byte of padding instead of a chained
 * zero-length TRB (as Linux's u_ether.c does for a gadget without ZLP: the Ethernet receiver goes by the IP
 * length), so a frame is always one TRB; en2's publication to configd is a hook (vayu_usbnet_set_publisher),
 * the 8796 line's HakiosEthernetStart is not in this tree; the command port's misc (BCB) commands go to the UFS
 * port's calls (sys/vayu_storage.h) and the ones that write only with usbnet_cmd_write=1.
 *
 * usbnet_cmd=1: a command port on en2 alone, TCP 5141 (below, "the command port"). It follows another HakiOS
 * port: telegdyd/ios-vayu, branch vayu-dev, commit 66d2e6bcb3c0 (its command port, from ios-jasmine).
 *
 * usbnet_log=1: the kernel's log, live, on en2 alone, TCP 5140 (below, "the live log"; the same commit's log port).
 * vayu_fbstream=1: the screen, live, as binary frames on en2 alone, TCP 5144 (below, "the frame stream"), for
 * a host that wants video rather than a log: the codec is sys/vayu_fbstream.h, nothing on the port prints, and
 * the three buffers are allocated while a client is connected and freed the moment it goes.
 *
 * vayu_usb_recover=1 (default 0, as the i16 tree's own header puts it; its code took the absence of the argument for
 * on): the rings and ep0 brought back after the cable was pulled out and put back, and after the host slept on the
 * bus (below, "recovery"), and the SETUP TRB watched over while it waits. Off: the base's paths, and nothing else.
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/route.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/vayu_loader.h>
#include <sys/vayu_i27_f46_13_logic.h> /* F46_13_EN2_HDR_INC */
#include <sys/vayu_storage.h>
#include <sys/vayu_fbstream.h>
#include <sys/vayu_usbnet.h>
#include <sys/vayu_usbnet_mux.h> /* M01_USB_MUX */

extern int rtrequest(int req, struct sockaddr *dst, struct sockaddr *gateway, struct sockaddr *netmask, int flags,
    struct rtentry **ret_nrt);                                                      /* bsd/net/route.c */

/* What the event loop of vayu_usbnet.c calls (sys/vayu_usbnet.h's prototypes, spelled here as well). */
void vayu_usbnet_ecm_link(uint32_t state);
void vayu_usbnet_ecm_tick(void);


/* ---- the descriptors: high speed, CDC-ECM, as Linux's f_ecm.c builds them --------------------- */

#define USB_DT_DEVICE           1
#define USB_DT_CONFIG           2
#define USB_DT_STRING           3
#define USB_DT_INTERFACE        4
#define USB_DT_ENDPOINT         5
#define USB_DT_CS_INTERFACE     0x24

#define USB_CLASS_CDC           2
#define USB_CLASS_CDC_DATA      0x0a
#define USB_CDC_SUBCLASS_ECM    6

#define USB_ENDPOINT_XFER_BULK  2
#define USB_ENDPOINT_XFER_INT   3

/*
 * bLength 18, DEVICE; bcdUSB 2.00; class 2 (CDC) subclass 0 protocol 0; 64-byte packets; the
 * loader's vendor 0x18d1 with a product of our own (0xd00e, not its 0xd00d); 1.00; three strings,
 * one configuration.
 */
static const uint8_t usbnet_device[] = {
	18, USB_DT_DEVICE,
	0x00, 0x02,
	USB_CLASS_CDC, 0, 0,
	64,
	0xd1, 0x18,
	0x0e, 0xd0,
	0x00, 0x01,
	1, 2, 3,
	1,
};

/*
 * One configuration, two interfaces: 0 is the CDC control interface (header, union, Ethernet
 * networking, one interrupt IN endpoint), 1 has alternate 0 with no endpoints and alternate 1 with
 * the two bulk ones. wTotalLength (bytes 2-3) is filled in from sizeof at the copy below.
 */
static const uint8_t usbnet_config[] = {
	/* configuration: 80 bytes, 2 interfaces, value 1, 0xc0 (self-powered), 250 = 500 mA */
	9, USB_DT_CONFIG, 0, 0, 2, 1, 0, 0xc0, 250,
	/* interface 0: CDC ECM, one endpoint */
	9, USB_DT_INTERFACE, 0, 0, 1, USB_CLASS_CDC, USB_CDC_SUBCLASS_ECM, 0, 0,
	/* CDC header: bcdCDC 1.10 */
	5, USB_DT_CS_INTERFACE, 0x00, 0x10, 0x01,
	/* CDC union: interface 0 controls interface 1 */
	5, USB_DT_CS_INTERFACE, 0x06, 0, 1,
	/* Ethernet networking: MAC at string 4, no statistics, 1514-byte frames, no filters */
	13, USB_DT_CS_INTERFACE, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0,
	/* EP 1 IN: the notifications, interrupt, 16 bytes, every 32 ms in high speed */
	7, USB_DT_ENDPOINT, 0x81, USB_ENDPOINT_XFER_INT, 16, 0, 9,
	/* interface 1 alternate 0: no endpoints */
	9, USB_DT_INTERFACE, 1, 0, 0, USB_CLASS_CDC_DATA, 0, 0, 0,
	/* interface 1 alternate 1: the frames, 512-byte packets both ways */
	9, USB_DT_INTERFACE, 1, 1, 2, USB_CLASS_CDC_DATA, 0, 0, 0,
	7, USB_DT_ENDPOINT, 0x82, USB_ENDPOINT_XFER_BULK, 0, 2, 0,
	7, USB_DT_ENDPOINT, 0x02, USB_ENDPOINT_XFER_BULK, 0, 2, 0,
};

/* Strings 1..4, and 0 the language: UTF-16LE in the wire format, built into the caller's buffer. */
static uint32_t
usbnet_string(uint32_t index, uint8_t *out)
{
	static const char *const strings[] = { "XNU", "vayu usbnet", "vayu0", "02A0B0C0D001" };
	const char *text;
	uint32_t length;

	if (index == 0) {
		out[0] = 4;
		out[1] = USB_DT_STRING;
		out[2] = 0x09;                  /* LANGID 0x0409: English, United States */
		out[3] = 0x04;
		return 4;
	}
	{ /* M01_USB_MUX */
		uint32_t mlen = vayu_usbnet_mux_string_desc(index, NULL, out, USB_EP0_DATA_MAX);
		if (mlen != 0) {
			return mlen;
		}
	}
	text = strings[index - 1];
	length = (uint32_t)strlen(text);
	out[0] = (uint8_t)(2 + 2 * length);
	out[1] = USB_DT_STRING;
	for (uint32_t i = 0; i < length; i++) {
		out[2 + 2 * i] = (uint8_t)text[i];
		out[3 + 2 * i] = 0;
	}
	return 2 + 2 * length;
}

/* ---- the control endpoint -------------------------------------------------------------------- */

struct usbnet_setup {
	uint8_t  bmRequestType;
	uint8_t  bRequest;
	uint16_t wValue;
	uint16_t wIndex;
	uint16_t wLength;
} __attribute__((packed));

/* EP0_ARMED first: a zeroed state is "the SETUP TRB is waiting", which is where a reset leaves it. */
enum {
	EP0_ARMED,
	EP0_DATA_IN,            /* the answer is in the buffer, waiting for XferNotReady(DATA) */
	EP0_DATA_SENT,          /* the data stage is the controller's, waiting for its completion */
	EP0_STATUS_IN,          /* a request with no data: waiting for XferNotReady(STATUS) on ep0 IN */
	EP0_STATUS_IN_SENT,
	EP0_STATUS_OUT,         /* after a data stage: waiting for XferNotReady(STATUS) on ep0 OUT */
	EP0_STATUS_OUT_SENT,
};

static uint32_t ep0_state;
static uint32_t ep0_length;             /* bytes the data stage carries */
static uint32_t ep0_wlength;            /* the request's wLength */
static uint32_t ep0_alt;                /* interface 1's alternate setting */
static bool ep0_configured;
static int ep0_active = -1;             /* the ep0 direction with a transfer under way (phys), or -1 */
static uint32_t ep0_rsc;
static bool ep0_status_pending;         /* vayu_usb_stable=1: XferNotReady(STATUS) arrived before XferComplete(DATA) */
static bool usbnet_recover;             /* vayu_usb_recover=1: recovery on (the section below usbnet_alt()) */
static bool usbnet_config_pending;      /* the endpoints refused at SET_CONFIGURATION: retried from the loop */

/* STARTTRANSFER of the one ep0 TRB on phys, noted so that a reset can end it (gadget.c:3360). */
static int
ep0_start(unsigned int phys)
{
	uint64_t trb = vayu_usbnet_dma_pa(USB_DMA_EP0_TRB);
	int error;

	error = vayu_usbnet_ep_cmd_rsc(phys, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb, 0, &ep0_rsc);
	ep0_active = error == 0 ? (int)phys : -1;
	return error;
}

/* A control transfer cut short by a reset or a disconnect: end it before ep0 is used again. */
static void
ep0_end(void)
{
	if (ep0_active < 0) {
		return;
	}
	if (!vayu_usbnet_stable() || ep0_rsc != 0) {
		vayu_usbnet_ep_cmd((unsigned int)ep0_active, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(ep0_rsc), 0, 0, 0);
		delay(vayu_usbnet_stable() ? 1000 : 100);
	}
	ep0_rsc = 0;
	ep0_active = -1;
}

static void
ep0_restart(void)
{
	ep0_state = EP0_ARMED;
	ep0_active = -1;                /* (the SETUP TRB: a reset leaves it armed, ep0.c) */
	ep0_status_pending = false;
	vayu_usbnet_setup_arm();
}

static void ep0_data_stage(void);

/* No data stage: the status stage is an IN on ep0 (ep0.c: dwc3_ep0_start_control_status). */
static void
ep0_status_only(void)
{
	ep0_state = EP0_STATUS_IN;
}

/* The IN data stage: length bytes from src (or, with src == NULL, what is already in the buffer). */
static void
ep0_data(const void *src, uint32_t length)
{
	uint32_t len = length < ep0_wlength ? length : ep0_wlength;

	if (len == 0) {
		ep0_status_only();      /* (wLength 0: the host wants no data, only the status) */
		return;
	}
	if (src != NULL) {
		memcpy((void *)vayu_usbnet_dma_va(USB_DMA_EP0_DATA), src, len);
	}
	vayu_usbnet_for_device(USB_DMA_EP0_DATA, len);
	ep0_length = len;
	ep0_state = EP0_DATA_IN;
	/* started at once: the core starts on demand only the status stage (ep0.c __dwc3_gadget_ep0_queue) */
	ep0_data_stage();
}

static void
ep0_data_stage(void)
{
	vayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_DATA), ep0_length,
	    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_DATA));
	if (ep0_start(USB_EP_EP0IN) != 0) {
		printf("vayu-usbnet: ep0: the data stage cannot be started\n");
		ep0_restart();
		return;
	}
	ep0_state = EP0_DATA_SENT;
}

static void
ep0_status_in(void)                     /* two-stage: the status is an IN on ep0 */
{
	vayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 0,
	    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_STATUS2));
	if (ep0_start(USB_EP_EP0IN) != 0) {
		printf("vayu-usbnet: ep0: the status stage cannot be started\n");
		ep0_restart();
		return;
	}
	ep0_state = EP0_STATUS_IN_SENT;
}

static void
ep0_status_out(void)                    /* three-stage after the data: an OUT on ep0 */
{
	vayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 0,
	    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_STATUS3));
	if (ep0_start(USB_EP_EP0OUT) != 0) {
		printf("vayu-usbnet: ep0: the status stage cannot be started\n");
		ep0_restart();
		return;
	}
	ep0_state = EP0_STATUS_OUT_SENT;
}

static void
ep0_stall(void)
{
	/* (ep0.c: dwc3_ep0_stall_and_restart: halt ep0, then a SETUP TRB again) */
	printf("vayu-usbnet: stall\n");
	vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_SETSTALL, 0, 0, 0);
	ep0_restart();
}

static void
usbnet_data_stop(void);
static bool usbnet_alt(uint32_t alt);
static bool usbnet_configured(void);
static void usbnet_link(bool up);
static void usbnet_ep_halt(unsigned int phys, bool halt);

/* One SETUP has arrived and its eight bytes are in the buffer: answer it (ep0.c: dwc3_ep0_inspect_setup). */
static void
ep0_setup(void)
{
	struct usbnet_setup *setup = (struct usbnet_setup *)vayu_usbnet_dma_va(USB_DMA_EP0_SETUP);
	uint8_t type, request, answer[8];
	uint16_t value, index;
	uint32_t kind, number;

	vayu_usbnet_for_cpu(USB_DMA_EP0_SETUP, sizeof(*setup));
	ep0_status_pending = false;
	type = setup->bmRequestType;
	request = setup->bRequest;
	value = setup->wValue;
	index = setup->wIndex;
	ep0_wlength = setup->wLength;
	printf("vayu-usbnet: setup %02x %02x %04x %04x %04x\n", type, request, value, index, ep0_wlength);

	if (type == 0x80 && request == 6) {                     /* GET_DESCRIPTOR */
		kind = (uint32_t)value >> 8;
		number = value & 0xff;

		if (kind == USB_DT_DEVICE) {
			uint8_t dev_buf[18]; /* M01_USB_MUX */
			uint32_t dlen = vayu_usbnet_mux_device_desc(dev_buf, sizeof(dev_buf));
			if (dlen != 0) {
				ep0_data(dev_buf, dlen);
				return;
			}
			ep0_data(usbnet_device, sizeof(usbnet_device));
			return;
		}
		if (kind == USB_DT_CONFIG) {
			uint8_t *config = (uint8_t *)vayu_usbnet_dma_va(USB_DMA_EP0_DATA); /* M01_USB_MUX */
			uint32_t size = (uint32_t)sizeof(usbnet_config);
			memcpy(config, usbnet_config, size);
			config[2] = (uint8_t)size;
			config[3] = (uint8_t)(size >> 8);
			size = vayu_usbnet_mux_config(config, size, USB_EP0_DATA_MAX, USB_MAXPACKET);
			ep0_data(NULL, size);
			return;
		}
		if (kind == USB_DT_STRING && number <= 4) {
			ep0_data(NULL, usbnet_string(number, (uint8_t *)vayu_usbnet_dma_va(USB_DMA_EP0_DATA)));
			return;
		}
		/* (the device qualifier and the other-speed configuration are for a two-speed device) */
		printf("vayu-usbnet: descriptor %u index %u: not for a high-speed-only device\n", kind, number);
		ep0_stall();
		return;
	}

	if (type == 0x00 && request == 5) {                     /* SET_ADDRESS */
		if (value > 127 || (ep0_configured && !vayu_usbnet_stable())) {
			ep0_stall();
			return;
		}
		if (ep0_configured && vayu_usbnet_stable()) {
			usbnet_data_stop();
			usbnet_config_pending = false;
			ep0_configured = false;
			ep0_alt = 0;
		}
		/* (at setup time, before the status stage: ep0.c:649 dwc3_ep0_set_address) */
		vayu_usbnet_wr(USB_DCFG, (vayu_usbnet_rd(USB_DCFG) & ~USB_DCFG_DEVADDR) | ((uint32_t)value << 3));
		printf("vayu-usbnet: address %u\n", value);
		ep0_status_only();
		return;
	}

	if (type == 0x00 && request == 9) {                     /* SET_CONFIGURATION */
		if (value == 1) {
			usbnet_data_stop();     /* (a second SET_CONFIGURATION: nothing may still run) */
			ep0_alt = 0;
			if (usbnet_recover || vayu_usbnet_stable()) {
				/* (f15x: a refusal here is accepted and retried from the event loop, not stalled) */
				ep0_configured = true;
				usbnet_config_pending = !usbnet_configured();
				if (!usbnet_config_pending) {
					(void)vayu_usbnet_mux_configure(true, USB_MAXPACKET); /* M01_USB_MUX_STABLE */
				}
				printf("vayu-usbnet: configuration 1: the endpoints %s\n",
				    usbnet_config_pending ? "pending retry from event loop" : "are on");
			} else {
				ep0_configured = usbnet_configured();
				if (!ep0_configured) {
					ep0_stall();    /* (the host sees the failure: no configured link over dead endpoints) */
					return;
				}
				(void)vayu_usbnet_mux_configure(true, USB_MAXPACKET); /* M01_USB_MUX */
			printf("vayu-usbnet: configured: the endpoints are on\n");
			}
		} else if (value == 0) {
			usbnet_data_stop();
			(void)vayu_usbnet_mux_configure(false, USB_MAXPACKET); /* M01_USB_MUX */
			ep0_configured = false;
			printf("vayu-usbnet: unconfigured\n");
		} else {
			printf("vayu-usbnet: configuration %u: not here\n", value);
			ep0_stall();
			return;
		}
		ep0_status_only();
		return;
	}

	if (type == 0x80 && request == 8) {                     /* GET_CONFIGURATION */
		answer[0] = ep0_configured ? 1 : 0;
		ep0_data(answer, 1);
		return;
	}

	if ((type == 0x80 || type == 0x81 || type == 0x82) && request == 0) {   /* GET_STATUS */
		answer[0] = 0;
		answer[1] = 0;
		ep0_data(answer, 2);
		return;
	}

	if (type == 0x01 && request == 11) {                    /* SET_INTERFACE */
		if (index == 0 && value == 0) {
			/* (the control interface has one setting) */
		} else if (index == 1 && value <= 1) {
			if (!usbnet_alt(value)) {
				ep0_stall();
				return;
			}
		} else if (index == 2 && value == 0 && vayu_usbnet_mux_wanted()) { /* M01_USB_MUX */
			/* Apple USBMux interface 2 has single alternate setting 0 */
		} else {
			printf("vayu-usbnet: interface %u setting %u: not here\n", index, value);
			ep0_stall();
			return;
		}
		ep0_status_only();
		return;
	}

	if (type == 0x81 && request == 10) {                    /* GET_INTERFACE */
		answer[0] = index == 1 ? (uint8_t)ep0_alt : 0;
		ep0_data(answer, 1);
		return;
	}

	{ /* M01_USB_MUX: Apple vendor EP0 bRequest=0x52 (kVendorRequestSelectExtendedFunction) */
		uint32_t vlen = 0;
		int vrc = vayu_usbnet_mux_vendor_req(type, request, value, index, ep0_wlength, answer, &vlen);
		if (vrc > 0) {
			ep0_data(answer, vlen);
			return;
		}
		if (vrc == 0) {
			ep0_status_only();
			return;
		}
	}
	if (type == 0x21 && request == 0x43) {                  /* CDC SET_ETHERNET_PACKET_FILTER */
		printf("vayu-usbnet: packet filter %04x\n", value);
		ep0_status_only();
		return;
	}

	if (type == 0x02 && (request == 1 || request == 3)) {   /* CLEAR_FEATURE / SET_FEATURE */
		uint32_t epnum = index & 0x0f;

		/* (ENDPOINT_HALT; anything else is accepted and does nothing) */
		if (value == 0 && epnum != 0) {
			unsigned int phys = 2 * epnum + ((index & 0x80) != 0 ? 1 : 0);

			usbnet_ep_halt(phys, request == 3);
		}
		ep0_status_only();
		return;
	}

	/* (a data stage out of the host is not expected: ECM only sends on the bulk endpoints) */
	printf("vayu-usbnet: request %02x %02x %04x %04x %04x: not here\n", type, request, value, index, ep0_wlength);
	ep0_stall();
}

/* XferComplete on ep0: the previous stage is done (ep0.c: dwc3_ep0_xfer_complete). */
static void
ep0_complete(unsigned int phys)
{
	if (ep0_active == (int)phys) {
		ep0_active = -1;
	}
	if (phys == USB_EP_EP0OUT) {
		if (ep0_state == EP0_STATUS_OUT_SENT) {
			ep0_restart();
			return;
		}
		vayu_usbnet_setup_done();
		if (ep0_state != EP0_ARMED) {
			/* (the host gave up on the request and sent a new SETUP: start over) */
			printf("vayu-usbnet: ep0: a SETUP while state %u was pending\n", ep0_state);
		}
		ep0_setup();
		return;
	}
	if (ep0_state == EP0_DATA_SENT) {
		ep0_state = EP0_STATUS_OUT;     /* (the status of a control-IN is an OUT) */
		if (vayu_usbnet_stable() && ep0_status_pending) {
			ep0_status_pending = false;
			ep0_status_out();
		}
		return;
	}
	if (ep0_state == EP0_STATUS_IN_SENT) {
		ep0_restart();
		return;
	}
	printf("vayu-usbnet: ep0: a completion in state %u\n", ep0_state);
}

/* XferNotReady on ep0: the stage the controller is waiting for can be started now. */
static void
ep0_notready(unsigned int phys, uint32_t status)
{
	if ((status & 3) == 1) {
		return;                 /* DATA: already started with the request (ep0_data) */
	}
	if (phys == USB_EP_EP0IN && (status & 3) == 2 && ep0_state == EP0_STATUS_IN) {   /* STATUS */
		ep0_status_in();
		return;
	}
	if (phys == USB_EP_EP0OUT && (status & 3) == 2 && ep0_state == EP0_STATUS_OUT) {
		ep0_status_out();
		return;
	}
	if (vayu_usbnet_stable() && phys == USB_EP_EP0OUT && (status & 3) == 2 &&
	    (ep0_state == EP0_DATA_SENT || ep0_state == EP0_DATA_IN)) {
		/* Core raised STATUS XferNotReady before DATA XferComplete was processed: latch it */
		ep0_status_pending = true;
		return;
	}
	printf("vayu-usbnet: ep0: not ready %u in state %u\n", status, ep0_state);
}

/* ---- the data endpoints ---------------------------------------------------------------------- */

#define USB_EP_NUMBER_IN        2       /* EP2 IN: ours, phys 5 (EP2 OUT is 4, USB_EP_OUT) */
#define USB_MAXPACKET_NOTIFY    16

static LCK_GRP_DECLARE(usbnet_lck_grp, "vayu-usbnet");
static LCK_MTX_DECLARE(usbnet_lock, &usbnet_lck_grp);

/*
 * The OUT ring: 31 data TRBs and a link TRB at 31 pointing back at 0 with HWO held forever
 * (gadget.c:818) -- Linux's scheme, so the controller circles on its own and a frame is put back
 * where it was taken from. out_next is the oldest TRB the controller has not finished with, which
 * is also the next one to refill and the one to start at again after the ring ran dry.
 */
static uint32_t out_next;
static uint32_t out_rsc;
static bool out_running;            /* a transfer runs on the OUT ring */

/*
 * The IN ring: the same shape as the OUT ring, one TRB per frame (two for a frame whose length is a
 * multiple of 512: a zero-length packet must follow it, chained). in_head is the oldest TRB still the
 * controller's; a TRB is ours again once its HWO is clear (in_reclaim). One transfer, started with the
 * first frame and kept going with UPDATETRANSFER (gadget.c:1415).
 */
static uint32_t in_head;                /* the oldest TRB not yet given back */
static uint32_t in_tail;                /* where the next frame goes */
static uint32_t in_used;                /* data TRBs the controller has */
static uint32_t in_rsc;
static bool in_running;

/* The notification endpoint: NETWORK_CONNECTION first, then CONNECTION_SPEED_CHANGE (f_ecm.c). */
static uint32_t notify_phase;           /* 0 idle, 1 the first, 2 the second (a transfer runs) */
static uint32_t notify_rsc;

static bool link_up;
static bool data_up;

static ifnet_t usbnet_ifp;
static vayu_usbnet_publish_fn usbnet_publisher;
static const uint8_t usbnet_address[ETHER_ADDR_LEN] = { 0x02, 0xa0, 0xb0, 0xc0, 0xd0, 0x02 };

static struct {
	uint64_t rx_frames, rx_bytes, tx_frames, tx_bytes, drops;
} usbnet_count;

static void
out_refill(uint32_t slot)
{
	vayu_usbnet_trb(USB_OUT_SLOT(slot),
	    vayu_usbnet_dma_pa(USB_DMA_OUT_DATA + USB_FRAME_MAX * slot), USB_FRAME_MAX,
	    USB_TRB_HWO | USB_TRB_IOC | USB_TRB_CSP | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
}

static void
usbnet_input(const uint8_t *frame, size_t length);

/* The frames the controller has finished with, oldest first: hand them up and refill their TRBs. */
static void
out_drain(void)
{
	uint32_t refilled = 0;

	if (!out_running) {
		return;                         /* (an event queued before the ring was stopped) */
	}
	for (uint32_t n = 0; n < USB_TRB_SLOTS; n++) {
		uint32_t ctrl, size, length;

		vayu_usbnet_trb_read(USB_OUT_SLOT(out_next), &ctrl, &size);
		if ((ctrl & USB_TRB_HWO) != 0) {
			break;                          /* (and everything after it: in order) */
		}
		size &= 0xffffff;
		length = size > USB_FRAME_MAX ? 0 : USB_FRAME_MAX - size;
		if (length != 0) {
			vayu_usbnet_for_cpu(USB_DMA_OUT_DATA + USB_FRAME_MAX * out_next, length);
			usbnet_input((const uint8_t *)vayu_usbnet_dma_va(USB_DMA_OUT_DATA + USB_FRAME_MAX * out_next), length);
		}
		out_refill(out_next);
		refilled++;
		if (++out_next == USB_TRB_SLOTS) {
			out_next = 0;
		}
	}
	/* (a controller that found no HWO TRB waits for this before it looks again, gadget.c:1415) */
	if (refilled != 0 && out_running) {
		vayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_UPDATETRANSFER | USB_DEPCMD_PARAM(out_rsc), 0, 0, 0);
	}
}

static void
usbnet_out_kick(void)
{
	uint64_t trb = vayu_usbnet_dma_pa(USB_OUT_SLOT(out_next));

	out_rsc = 0;
	out_running = vayu_usbnet_ep_cmd_rsc(USB_EP_OUT, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb,
	    0, &out_rsc) == 0;
	if (!out_running) {
		printf("vayu-usbnet: ep2 OUT: the ring cannot be started\n");
	}
}

static void
usbnet_out_fill(void)
{
	for (uint32_t slot = 0; slot < USB_TRB_SLOTS; slot++) {
		/* each slot's link TRB to the next one first, whose HWO is never cleared (gadget.c:818); then its data TRB */
		vayu_usbnet_trb(USB_OUT_SLOT(slot) + USB_RING_LINK, vayu_usbnet_dma_pa(USB_OUT_SLOT((slot + 1) % USB_TRB_SLOTS)),
		    0, USB_TRB_HWO | USB_TRB_TYPE(USB_TRBCTL_LINK));
		out_refill(slot);
	}
	out_next = 0;
	usbnet_out_kick();
}

/* Start at the oldest armed TRB: the controller walks on from there by itself (gadget.c:1415). */
static void
usbnet_in_kick(void)
{
	uint64_t trb = vayu_usbnet_dma_pa(USB_IN_SLOT(in_head));

	in_rsc = 0;
	if (vayu_usbnet_ep_cmd_rsc(USB_EP_IN, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb, 0,
	    &in_rsc) != 0) {
		printf("vayu-usbnet: ep2 IN: the transfer cannot be started\n");
		in_running = false;
		return;
	}
	in_running = true;
}

static void
notify_send(uint32_t phase)
{
	uint8_t *data = (uint8_t *)vayu_usbnet_dma_va(USB_DMA_NOTIFY_DATA);
	uint64_t trb = vayu_usbnet_dma_pa(USB_DMA_NOTIFY_TRB);
	uint32_t length;

	if (notify_phase != 0) {
		return;                         /* (one at a time: the first one is still the controller's) */
	}
	if (phase == 1) {
		/* NETWORK_CONNECTION (CDC 1.2 6.3.1): connected */
		data[0] = 0xa1;
		data[1] = 0x00;
		data[2] = 0x01;                 /* wValue: 1 = connected */
		data[3] = 0x00;
		data[4] = 0x00;
		data[5] = 0x00;
		data[6] = 0x00;                 /* wLength */
		data[7] = 0x00;
		length = 8;
	} else {
		/* CONNECTION_SPEED_CHANGE (6.3.2): the 8-byte header, then 480 Mbit/s each way (the rates were two
		 * bytes early, over wIndex/wLength, and the last two bytes never set: R4.7) */
		data[0] = 0xa1;
		data[1] = 0x2a;
		data[2] = 0x00;                 /* wValue */
		data[3] = 0x00;
		data[4] = 0x00;                 /* wIndex: the control interface */
		data[5] = 0x00;
		data[6] = 0x08;                 /* wLength: two 32-bit rates */
		data[7] = 0x00;
		for (unsigned i = 0; i < 2; i++) {
			data[8 + 4 * i] = 0x00;         /* 480000000 = 0x1c9c3800, little endian */
			data[9 + 4 * i] = 0x38;
			data[10 + 4 * i] = 0x9c;
			data[11 + 4 * i] = 0x1c;
		}
		length = 16;
	}
	vayu_usbnet_for_device(USB_DMA_NOTIFY_DATA, length);
	vayu_usbnet_trb(USB_DMA_NOTIFY_TRB, vayu_usbnet_dma_pa(USB_DMA_NOTIFY_DATA), length,
	    USB_TRB_HWO | USB_TRB_LST | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
	notify_phase = phase;
	if (vayu_usbnet_ep_cmd_rsc(USB_EP_NOTIFY, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb, 0,
	    &notify_rsc) != 0) {
		printf("vayu-usbnet: ep1 IN: the notification cannot be sent\n");
		notify_phase = 0;
	}
}

/* SET_CONFIGURATION(1): the three endpoints of the ECM function (gadget.c:670, f_ecm.c). False: not configured. */
static bool
usbnet_configured(void)
{
	uint32_t bits = (1u << USB_EP_NOTIFY) | (1u << USB_EP_OUT) | (1u << USB_EP_IN);

	/*
	 * INIT every time (gadget.c:701 on each enable): the data toggles start again as the host's do.
	 * The endpoints are off while that happens; their transfer resources were assigned once, at the
	 * start (vayu_usbnet.c dwc3_endpoints()). FIFO 1 for the interrupt endpoint, 2 for bulk IN.
	 */
	vayu_usbnet_wr(USB_DALEPENA, vayu_usbnet_rd(USB_DALEPENA) & ~bits);
	if (vayu_usbnet_ep_config(USB_EP_NOTIFY, USB_DEPCFG_TYPE_INTR, USB_MAXPACKET_NOTIFY, 1, 9, false, 0) != 0 ||
	    vayu_usbnet_ep_config(USB_EP_OUT, USB_DEPCFG_TYPE_BULK, USB_MAXPACKET, 0, 0, true, 0) != 0 ||
	    vayu_usbnet_ep_config(USB_EP_IN, USB_DEPCFG_TYPE_BULK, USB_MAXPACKET, USB_EP_NUMBER_IN, 0, true, 0) != 0) {
		printf("vayu-usbnet: the endpoints cannot be configured\n");
		return false;
	}
	vayu_usbnet_wr(USB_DALEPENA, vayu_usbnet_rd(USB_DALEPENA) | bits);
	printf("vayu-usbnet: endpoints: ep1 IN notify %u bytes, ep2 OUT and IN %u\n", USB_MAXPACKET_NOTIFY, USB_MAXPACKET);
	return true;
}

/* The IN ring empty: no data TRB armed, the link TRB back to the first. */
static void
in_fill(void)
{
	for (uint32_t slot = 0; slot < USB_TRB_SLOTS; slot++) {
		vayu_usbnet_trb(USB_IN_SLOT(slot) + USB_RING_LINK, vayu_usbnet_dma_pa(USB_IN_SLOT((slot + 1) % USB_TRB_SLOTS)),
		    0, USB_TRB_HWO | USB_TRB_TYPE(USB_TRBCTL_LINK));
		vayu_usbnet_trb(USB_IN_SLOT(slot), 0, 0, 0);
	}
	in_head = in_tail = in_used = 0;
}

/* The TRBs the controller has given back, oldest first (called with usbnet_lock held). */
static void
in_reclaim(void)
{
	while (in_used != 0) {
		uint32_t ctrl, size;

		vayu_usbnet_trb_read(USB_IN_SLOT(in_head), &ctrl, &size);
		if ((ctrl & USB_TRB_HWO) != 0) {
			break;
		}
		in_used--;
		in_head = (in_head + 1) % USB_TRB_SLOTS;
	}
}

static void
usbnet_data_stop(void)
{
	bool was_up;

	/* (data_up first, under the lock: no frame is queued behind our back from here on) */
	lck_mtx_lock(&usbnet_lock);
	was_up = data_up;
	data_up = false;
	if (in_running && (!vayu_usbnet_stable() || in_rsc != 0)) {
		/* (gadget.c:3240: ENDTRANSFER with FORCERM, then the core's moment, gadget.c:3247) */
		vayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(in_rsc), 0, 0, 0);
		delay(vayu_usbnet_stable() ? 1000 : 100);
	}
	in_rsc = 0;
	in_fill();
	in_running = false;
	lck_mtx_unlock(&usbnet_lock);
	if (out_running && (!vayu_usbnet_stable() || out_rsc != 0)) {
		vayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(out_rsc), 0, 0, 0);
		delay(vayu_usbnet_stable() ? 1000 : 100);
	}
	out_rsc = 0;
	out_running = false;
	out_next = 0;
	if (notify_phase != 0 && (!vayu_usbnet_stable() || notify_rsc != 0)) {
		/* (a notification the host never read keeps its transfer: end it, or the next cannot start) */
		vayu_usbnet_ep_cmd(USB_EP_NOTIFY, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(notify_rsc), 0, 0, 0);
		delay(vayu_usbnet_stable() ? 1000 : 100);
	}
	notify_rsc = 0;
	notify_phase = 0;
	if (was_up) {
		usbnet_link(false);
	}
}

/* Both rings and the notification: the last three steps of alternate setting 1, and the resume's. */
static bool
usbnet_data_rings(void)
{
	usbnet_out_fill();
	lck_mtx_lock(&usbnet_lock);
	in_fill();
	in_running = false;
	in_rsc = 0;
	data_up = true;
	lck_mtx_unlock(&usbnet_lock);
	usbnet_link(true);
	notify_send(1);
	return true;
}

/* One endpoint anew (gadget.c:701): its data toggle from DATA0, as after a halt the host cleared. */
static int
usbnet_ep_reinit(unsigned int phys)
{
	switch (phys) {
	case USB_EP_NOTIFY:
		return vayu_usbnet_ep_config(USB_EP_NOTIFY, USB_DEPCFG_TYPE_INTR, USB_MAXPACKET_NOTIFY, 1, 9, false, 0);
	case USB_EP_OUT:
		return vayu_usbnet_ep_config(USB_EP_OUT, USB_DEPCFG_TYPE_BULK, USB_MAXPACKET, 0, 0, true, 0);
	case USB_EP_IN:
		return vayu_usbnet_ep_config(USB_EP_IN, USB_DEPCFG_TYPE_BULK, USB_MAXPACKET, USB_EP_NUMBER_IN, 0, true, 0);
	default:
		return -1;
	}
}

/*
 * ENDPOINT_HALT and its clearing (ep0.c dwc3_gadget_ep_set_halt): the transfer that runs is ended, the
 * halt is set or cleared, and a cleared halt leaves the endpoint configured again and its ring going.
 * vayu_usb_recover=0: the base's one command, and nothing else.
 */
static void
usbnet_ep_halt(unsigned int phys, bool halt)
{
	bool handled = false;

	if (!usbnet_recover && !vayu_usbnet_stable()) {
		vayu_usbnet_ep_cmd(phys, halt ? USB_DEPCMD_SETSTALL : USB_DEPCMD_CLEARSTALL, 0, 0, 0);
		return;
	}
	if (phys == USB_EP_IN) {
		if (in_running && (!vayu_usbnet_stable() || in_rsc != 0)) {
			vayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
			    USB_DEPCMD_PARAM(in_rsc), 0, 0, 0);
			delay(vayu_usbnet_stable() ? 1000 : 100);
		}
		lck_mtx_lock(&usbnet_lock);
		in_running = false;
		in_rsc = 0;
		if (!halt) {
			in_fill();
		}
		lck_mtx_unlock(&usbnet_lock);
		handled = true;
	} else if (phys == USB_EP_OUT) {
		if (out_running && (!vayu_usbnet_stable() || out_rsc != 0)) {
			vayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
			    USB_DEPCMD_PARAM(out_rsc), 0, 0, 0);
			delay(vayu_usbnet_stable() ? 1000 : 100);
		}
		out_running = false;
		out_rsc = 0;
		out_next = 0;
		handled = true;
	} else if (phys == USB_EP_NOTIFY) {
		if (notify_phase != 0 && (!vayu_usbnet_stable() || notify_rsc != 0)) {
			vayu_usbnet_ep_cmd(USB_EP_NOTIFY, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
			    USB_DEPCMD_PARAM(notify_rsc), 0, 0, 0);
			delay(vayu_usbnet_stable() ? 1000 : 100);
		}
		notify_rsc = 0;
		notify_phase = 0;
		handled = true;
	}
	if (!handled) {
		return;                 /* (an endpoint of another function: nothing is asked of the core) */
	}
	vayu_usbnet_ep_cmd(phys, halt ? USB_DEPCMD_SETSTALL : USB_DEPCMD_CLEARSTALL, 0, 0, 0);
	if (halt) {
		return;
	}
	(void)usbnet_ep_reinit(phys);
	if (phys == USB_EP_OUT && data_up) {
		usbnet_out_fill();
	} else if (phys == USB_EP_IN && data_up) {
		lck_mtx_lock(&usbnet_lock);
		if (in_used != 0) {
			usbnet_in_kick();
		}
		lck_mtx_unlock(&usbnet_lock);
	}
}

/* False only when the endpoints cannot be set up again (an OUT ring that does not start is retried at XFERNOTREADY). */
static bool
usbnet_data_start(void)
{
	if (usbnet_ifp == NULL || !ep0_configured) {
		printf("vayu-usbnet: interface 1 alternate 1: no data path\n");
		return ep0_configured;          /* (level 2 enumerates without a network interface) */
	}
	/* the bulk endpoints anew (data toggles from DATA0, as after f_ecm's set_alt) */
	if (!usbnet_configured()) {
		if (!usbnet_recover && !vayu_usbnet_stable()) {
			ep0_configured = false;
			return false;
		}
		/* (f15x3: the alternate setting is taken and the endpoints retried from the event loop) */
		usbnet_config_pending = true;
		return true;
	}
	return usbnet_data_rings();
}

static bool
usbnet_alt(uint32_t alt)
{
	/* (f_ecm's set_alt: whatever ran stops first, then alternate 1 starts afresh) */
	usbnet_data_stop();
	ep0_alt = 0;
	if (alt == 1 && !usbnet_data_start()) {
		return false;
	}
	ep0_alt = alt;
	return true;
}

/* ---- recovery: vayu_usb_recover=1 ------------------------------------------------------------ */

/*
 * What the rings and ep0 need after the cable was pulled out and put back, and after the host slept
 * on the bus. Off, every path below is the one it was: usbnet_data_abandon() is usbnet_data_stop(),
 * and vayu_usbnet_ecm_link() and vayu_usbnet_ecm_tick() return without touching anything.
 *
 * A disconnect and a suspend drop the rings' local state instead of ending their transfers with
 * commands: the endpoints' contexts went with the connection (the next SET_CONFIGURATION INITs them
 * again), so an ENDTRANSFER there spends time on an answer the core does not give. A resume -- which
 * the host does not follow with a SET_CONFIGURATION, its configuration standing -- starts both rings
 * and the notifications again through usbnet_data_rings(), the last three steps of alternate setting
 * 1; the endpoints themselves are left alone (usbnet_data_rewind).
 *
 * Every pass of the event loop also starts what should be running and is not: a transfer the core
 * dropped at a suspend it did not report, or one whose STARTTRANSFER failed. At most once a second
 * (usbnet_backoff): what failed fails again, and a command against a suspended core costs the loop
 * 10 ms of its own time.
 */
static bool usbnet_suspended;           /* the bus is suspended: no transfer, no kick */
static uint32_t usbnet_backoff;         /* event-loop passes until the next attempt */
static uint32_t usbnet_ep0_lost;        /* passes the SETUP TRB has been the host's with no event */

static struct {
	uint64_t rewinds, suspends;
} usbnet_recovery;

/* (DSTS.USBLNKST 3, U3: the bus is suspended -- i16's USB_LINK_SUSPEND, which this tree does not name) */
#define USBNET_LINK_SUSPEND     3u

/* The rings' local state dropped, no endpoint command (see above). */
static void
usbnet_data_abandon(void)
{
	bool was_up;

	if (!usbnet_recover) {
		usbnet_data_stop();
		return;
	}
	lck_mtx_lock(&usbnet_lock);
	was_up = data_up;
	data_up = false;
	in_rsc = 0;
	in_fill();
	in_running = false;
	lck_mtx_unlock(&usbnet_lock);
	out_rsc = 0;
	out_running = false;
	out_next = 0;
	notify_rsc = 0;
	notify_phase = 0;
	if (was_up) {
		usbnet_link(false);
	}
}

/*
 * The resume: the endpoints are left as they are -- a suspend is not a reset, the core keeps their
 * data toggles and the host's carry on from where they were, so an INIT here would start ours from
 * DATA0 and every packet after it would go as a toggle error -- and only the transfers are started
 * again: the core ended them when the bus went quiet, and both rings are rewritten.
 */
static bool
usbnet_data_rewind(void)
{
	if ((!usbnet_recover && !vayu_usbnet_stable()) || usbnet_suspended || usbnet_ifp == NULL || !ep0_configured ||
	    ep0_alt != 1) {
		return false;                   /* (no data setting to restart: the next SET_CONFIGURATION has one) */
	}
	usbnet_recovery.rewinds++;
	return usbnet_data_rings();
}

/* The endpoints a configuration asked for and did not get, once more; and the rings that follow them. */
static void
usbnet_config_retry(void)
{
	if (!usbnet_config_pending || usbnet_suspended || vayu_usbnet_level() < 2) {
		return;
	}
	if (!usbnet_configured()) {
		return;
	}
	usbnet_config_pending = false;
	(void)vayu_usbnet_mux_configure(true, USB_MAXPACKET); /* M01_USB_MUX_RETRY */
	printf("vayu-usbnet: the endpoints are on (retried)\n");
	if (ep0_configured && ep0_alt == 1 && usbnet_ifp != NULL && !data_up) {
		usbnet_data_rings();
	}
}

/* The SETUP TRB still the controller's (HWO set): ep0.c's one armed TRB, waited on by the host. */
static bool
usbnet_setup_armed(void)
{
	uint32_t ctrl, size;

	vayu_usbnet_trb_read(USB_DMA_EP0_TRB, &ctrl, &size);
	return (ctrl & USB_TRB_HWO) != 0;
}

#define EP0_REARM_PASSES        8u
#define EP0_STUCK_PASSES        2000u

static uint32_t usbnet_ep0_stuck;       /* passes ep0 has been in a stage that should have finished */

static void
usbnet_ep0_watch(void)
{
	if (ep0_state == EP0_ARMED) {
		usbnet_ep0_stuck = 0;
		if (usbnet_setup_armed()) {
			usbnet_ep0_lost = 0;
			return;
		}
		if (++usbnet_ep0_lost >= EP0_REARM_PASSES) {
			usbnet_ep0_lost = 0;
			printf("vayu-usbnet: ep0: SETUP TRB taken with no event: re-armed\n");
			vayu_usbnet_setup_arm();
		}
		return;
	}
	usbnet_ep0_lost = 0;
	if (++usbnet_ep0_stuck >= EP0_STUCK_PASSES) {
		usbnet_ep0_stuck = 0;
		printf("vayu-usbnet: ep0: state %u stuck: ended and re-armed\n", ep0_state);
		ep0_end();
		ep0_restart();
	}
}

/*
 * One frame into the IN ring (called with usbnet_lock held): its bytes out to memory, then its TRB with HWO
 * last, then STARTTRANSFER if no transfer runs yet, else the no-response UPDATETRANSFER (gadget.c:1415). A
 * frame that is a whole number of 512-byte packets would need a zero-length packet after it; it is sent one
 * byte longer instead (a zero byte past the frame: u_ether.c's way for a gadget without ZLP), so that a frame
 * is always one TRB and no chain runs across a link TRB.
 */
static bool
usbnet_tx(mbuf_t packet, uint32_t length)
{
	uint32_t slot = in_tail, wire = length;
	uint8_t *buffer;

	if (!data_up) {
		return false;                   /* (stopped between the caller's look and the lock) */
	}
	in_reclaim();
	if (in_used + 1 > USB_TRB_SLOTS - 1) {
		return false;                   /* (the ring is full: the frame is dropped) */
	}
	buffer = (uint8_t *)vayu_usbnet_dma_va(USB_DMA_IN_DATA + USB_FRAME_MAX * slot);
	if (mbuf_copydata(packet, 0, length, buffer) != 0) {
		return false;
	}
	if ((wire % USB_MAXPACKET) == 0) {
		buffer[wire++] = 0;
	}
	vayu_usbnet_for_device(USB_DMA_IN_DATA + USB_FRAME_MAX * slot, wire);
	vayu_usbnet_trb(USB_IN_SLOT(slot), vayu_usbnet_dma_pa(USB_DMA_IN_DATA + USB_FRAME_MAX * slot), wire,
	    USB_TRB_HWO | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
	in_tail = (slot + 1) % USB_TRB_SLOTS;
	in_used += 1;
	if (!in_running) {
		usbnet_in_kick();
	} else {
		vayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_UPDATETRANSFER | USB_DEPCMD_PARAM(in_rsc), 0, 0, 0);
	}
	return true;
}

/* The frame the stack wants out: into a free IN slot, under the lock the thread takes too. */
static errno_t
usbnet_output(ifnet_t ifp, mbuf_t packet)
{
	size_t length = mbuf_pkthdr_len(packet);
	bool queued = false;

	if (link_up && data_up && length != 0 && length < USB_FRAME_MAX) {
		lck_mtx_lock(&usbnet_lock);
		queued = usbnet_tx(packet, (uint32_t)length);
		lck_mtx_unlock(&usbnet_lock);
	}
	if (queued) {
		usbnet_count.tx_frames++;
		usbnet_count.tx_bytes += length;
		ifnet_stat_increment_out(ifp, 1, (uint32_t)length, 0);
	} else {
		usbnet_count.drops++;
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	mbuf_freem(packet);
	return 0;
}

/* ---- the interface --------------------------------------------------------------------------- */

/* A frame has arrived from the host: the same path hakios.net.c's HAKIOS_NET_INPUT takes. */
static void
usbnet_input(const uint8_t *frame, size_t length)
{
	struct ifnet_stat_increment_param stats = { .packets_in = 1, .bytes_in = (uint32_t)length };
	unsigned int chunks = 1;
	mbuf_t packet = NULL;
	char *header;

	usbnet_count.rx_frames++;
	usbnet_count.rx_bytes += length;
	if (usbnet_ifp == NULL || length < ETHER_HDR_LEN || length > USB_FRAME_MAX ||
	    mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &packet) != 0) {
		usbnet_count.drops++;
		return;
	}
	if (mbuf_copyback(packet, 0, length, frame, MBUF_DONTWAIT) != 0) {
		mbuf_freem(packet);
		usbnet_count.drops++;
		return;
	}
	header = mbuf_data(packet);
	mbuf_pkthdr_setrcvif(packet, usbnet_ifp);
	mbuf_pkthdr_setheader(packet, header);
	mbuf_pkthdr_adjustlen(packet, -ETHER_HDR_LEN);
	mbuf_setdata(packet, header + ETHER_HDR_LEN, length - ETHER_HDR_LEN);
	bpf_tap_in(usbnet_ifp, DLT_EN10MB, packet, header, ETHER_HDR_LEN);
	ifnet_input(usbnet_ifp, packet, &stats);
}

/* Tell whoever listens for kernel events (configd does) that the link is up, or down. */
static void
usbnet_link_event(ifnet_t ifp, uint32_t code)
{
	_Alignas(struct kern_event_msg) char message[sizeof(struct kern_event_msg) + sizeof(struct net_event_data)] = { 0 };
	struct kern_event_msg *header = (struct kern_event_msg *)message;
	struct net_event_data *about = (struct net_event_data *)(header + 1);

	header->total_size = sizeof(message);
	header->vendor_code = KEV_VENDOR_APPLE;
	header->kev_class = KEV_NETWORK_CLASS;
	header->kev_subclass = KEV_DL_SUBCLASS;
	header->event_code = code;
	about->if_family = ifnet_family(ifp);
	about->if_unit = ifnet_unit(ifp);
	strlcpy(about->if_name, ifnet_name(ifp), IFNAMSIZ);
	ifnet_event(ifp, header);
}

static void
usbnet_link(bool up)
{
	if (usbnet_ifp == NULL || link_up == up) {
		return;
	}
	link_up = up;
	printf("vayu-usbnet: en2: the link is %s\n", up ? "up" : "down");
	usbnet_link_event(usbnet_ifp, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF);
}

/* As hakios.net.c's net_ioctl, without a radio's cases. */
static errno_t
usbnet_ioctl(ifnet_t ifp, u_long command, void *data)
{
	static const int media[] = { IFM_ETHER | IFM_AUTO };
	struct ifreq *request = data;
	struct ifmediareq *media_request = data;
	user_addr_t list;
	errno_t error = 0;

	switch (command) {
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64:
		/*
		 * What configd asks to learn whether the cable is in (hakios.net.c net_ioctl). Without an
		 * answer it took en2 for active from boot, ran DHCP into nothing and settled for a link-local
		 * address before the host had even selected alternate 1 (run 070520, 14.4 s).
		 */
		list = command == SIOCGIFMEDIA64 ? ((struct ifmediareq64 *)media_request)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)media_request)->ifmu_ulist);
		media_request->ifm_active = media_request->ifm_current = media[0];
		media_request->ifm_mask = 0;
		media_request->ifm_status = IFM_AVALID | (link_up ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && media_request->ifm_count > 0) {
			error = copyout(media, list, sizeof(media));
		}
		media_request->ifm_count = 1;
		break;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		break;                          /* (the host's frames all come in anyway) */
	case SIOCSIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		break;
	case SIOCSIFFLAGS:
		/* (running whenever it is up: whether the cable carries anything is the link's answer) */
		ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
		break;
	case SIOCSIFMTU:
		error = request->ifr_mtu > ETHERMTU || request->ifr_mtu < IF_MINMTU ? EINVAL :
		    ifnet_set_mtu(ifp, request->ifr_mtu);
		break;
	default:
		error = EOPNOTSUPP;
		break;
	}
	return error;
}

static bool
usbnet_attach(void)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "vayu-usbnet",
		.uniqueid_len = 11,
		.name = "en",
		.unit = 2,
		.family = IFNET_FAMILY_ETHERNET,
		.subfamily = IFNET_SUBFAMILY_ANY,
		.type = IFT_ETHER,
		.output = usbnet_output,
		.demux = ether_demux,
		.add_proto = ether_add_proto,
		.del_proto = ether_del_proto,
		.check_multi = ether_check_multi,
		.framer_extended = ether_frameout_extended,
		.ioctl = usbnet_ioctl,
		.broadcast_addr = etherbroadcastaddr,
		.broadcast_len = ETHER_ADDR_LEN,
	};
	errno_t error;

	error = ifnet_allocate_extended(&init, &usbnet_ifp);
	if (error != 0) {
		printf("vayu-usbnet: en2 cannot be made: error %d\n", error);
		return false;
	}
	ifnet_set_capabilities_enabled(usbnet_ifp, 0, -1);
	ifnet_set_addrlen(usbnet_ifp, ETHER_ADDR_LEN);
	ifnet_set_baudrate(usbnet_ifp, 480 * 1000 * 1000);
	ifnet_set_mtu(usbnet_ifp, ETHERMTU);
	ifnet_set_flags(usbnet_ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
	ifnet_set_hdrlen(usbnet_ifp, ETHER_HDR_LEN);
	ifnet_set_offload(usbnet_ifp, 0);
	error = ifnet_attach(usbnet_ifp, NULL);
	if (error != 0) {
		printf("vayu-usbnet: en2 cannot be attached: error %d\n", error);
		ifnet_release(usbnet_ifp);
		usbnet_ifp = NULL;
		return false;
	}
	ifnet_set_lladdr(usbnet_ifp, usbnet_address, ETHER_ADDR_LEN);
	bpfattach(usbnet_ifp, DLT_EN10MB, ETHER_HDR_LEN);
	printf("vayu-usbnet: en2 attached, %02x:%02x:%02x:%02x:%02x:%02x, link down\n", usbnet_address[0],
	    usbnet_address[1], usbnet_address[2], usbnet_address[3], usbnet_address[4], usbnet_address[5]);
	return true;
}

/* ---- the address: 10.11.0.2/24, once (bsd/netinet/in.c:1272 for the attach) ------------------- */

/*
 * struct in_aliasreq, laid out here rather than including netinet/in_var.h from bsd/dev: the same
 * bytes as net/if.h's ifaliasreq, whose size the SIOCAIFADDR number carries, and which in_control()
 * (bsd/netinet/in.c:656) casts to this. Three sockaddr_in, 16 bytes each, after IFNAMSIZ.
 */
struct in_aliasreq {
	char ifra_name[IFNAMSIZ];
	struct sockaddr_in ifra_addr;
	struct sockaddr_in ifra_broadaddr;
	struct sockaddr_in ifra_mask;
};

static void
usbnet_ipv4(void)
{
	struct in_aliasreq ifra;
	struct ifreq ifr;
	struct sockaddr_in *sin;
	socket_t so = NULL;
	uint32_t ip = vayu_usbnet_ip();
	errno_t error;

	error = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	if (error != 0) {
		printf("vayu-usbnet: no socket to give en2 its address: %d\n", error);
		return;
	}
	bzero(&ifr, sizeof(ifr));
	strlcpy(ifr.ifr_name, "en2", sizeof(ifr.ifr_name));
	error = sock_ioctl(so, SIOCPROTOATTACH, &ifr);
	printf("vayu-usbnet: SIOCPROTOATTACH en2: %d%s\n", error, error == EEXIST ? " (already attached)" : "");

	bzero(&ifra, sizeof(ifra));
	strlcpy(ifra.ifra_name, "en2", sizeof(ifra.ifra_name));
	sin = &ifra.ifra_addr;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(ip);
	sin = &ifra.ifra_mask;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(0xffffff00);
	sin = &ifra.ifra_broadaddr;
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl((ip & 0xffffff00) | 0xff);
	error = sock_ioctl(so, SIOCAIFADDR, &ifra);
	printf("vayu-usbnet: SIOCAIFADDR en2 %u.%u.%u.%u/24: %d\n", (ip >> 24) & 0xff, (ip >> 16) & 0xff,
	    (ip >> 8) & 0xff, ip & 0xff, error);

	bzero(&ifr, sizeof(ifr));
	strlcpy(ifr.ifr_name, "en2", sizeof(ifr.ifr_name));
	error = sock_ioctl(so, SIOCGIFFLAGS, &ifr);
	if (error == 0) {
		ifr.ifr_flags |= IFF_UP;
		error = sock_ioctl(so, SIOCSIFFLAGS, &ifr);
	}
	printf("vayu-usbnet: en2 up: %d\n", error);
	sock_close(so);

	/* F46_13_EN2_ROUTE_GUARD: opt-in vayu_en2_isolate=1 skips default route via 10.11.0.1 (default 0 -> legacy) */
	{
		uint32_t en2_iso = 0;

		(void)PE_parse_boot_argn("vayu_en2_isolate", &en2_iso, sizeof(en2_iso));
		if (vayu_f46_13_en2_should_add_default_route(en2_iso)) {
			struct sockaddr_in dst = { .sin_len = sizeof(dst), .sin_family = AF_INET };
			struct sockaddr_in mask = { .sin_len = sizeof(mask), .sin_family = AF_INET };
			struct sockaddr_in gateway = { .sin_len = sizeof(gateway), .sin_family = AF_INET };

			gateway.sin_addr.s_addr = htonl((ip & 0xffffff00) | 1);
			error = rtrequest(RTM_ADD, (struct sockaddr *)&dst, (struct sockaddr *)&gateway, (struct sockaddr *)&mask,
			    RTF_UP | RTF_GATEWAY | RTF_STATIC, NULL);
			printf("vayu-usbnet: default route via %u.%u.%u.1: %d\n", (ip >> 24) & 0xff, (ip >> 16) & 0xff,
			    (ip >> 8) & 0xff, error);
		} else {
			printf("vayu-usbnet: vayu_en2_isolate=1: no default route via en2 (10.11.0.0/24 stays local)\n");
		}
	}
}

/* ---- the command port ----------------------------------------------------------------------- */

/*
 * usbnet_cmd=1: TCP 5141 on en2 alone (IP_BOUND_IF: nothing from Wi-Fi or the cell reaches it), one line per
 * connection, one line back (devices/poco-x3-pro/tools/phone-mode.sh is the host's end):
 *
 *   ping       "pong"
 *   bcb        misc's command as the flash holds it (the UFS port, sys/vayu_storage.h), and what is past it: the
 *              status and recovery fields (RescueParty's "--prompt_and_wipe_data" would be in the latter) and how
 *              many bytes of the block past the command are not zero -- read only
 *   ufs        the UFS port's ledger of its requests (vayu_ufs_diag=1): counters, the worst time the loader took and
 *              the newest of them; read only, and nothing of the storage is asked to answer it
 * The four below write misc, and are refused without usbnet_cmd_write=1 (and the UFS port's own window: bcb_reboot=1
 * with a loader that offers misc, or vayu_bcb_reboot27=1, which serves the two commands recovery and android alone):
 *   bcb set    misc's command set to "boot-recovery", nothing else done: the next start of the phone is the
 *   bcb clear  recovery's / misc's command cleared, nothing else done: the next start is boot's
 *   recovery   misc's command set to "boot-recovery" (bcb_reboot=1: hakios.ufs.c, the loader 2.6 writes it and
 *              reads it back; vayu_bcb_reboot27=1: misc is the kernel's own, by its name in the loader's table), then
 *              the orderly end of the run; the loader restarts the phone and ABL starts the recovery. Not written:
 *              nothing else is done.
 *   android    the other way (the multiboot: HakiOS in the recovery partition, Android in boot): misc's command
 *              cleared and read back, then the orderly end of the run; ABL starts boot. Not written: nothing done.
 *   reboot     the orderly end of the run alone: the phone starts again as it would
 *
 * The end of the run is the loader's way, "xl stop" (loader_return.c loader_live_stop_set): the filesystems
 * synced first, then var_store's save, the GPU, Wi-Fi and the DSP stopped. iOS's own shutdown (reboot_kernel) is
 * not taken: from a kernel thread it hung after unmounting /dev on vayu-dev (its run 020558).
 */
#define USBNET_CMD_PORT         5141

extern int sync_internal(void);
extern void IOSleep(unsigned int milliseconds);

static bool usbnet_cmd_write;           /* usbnet_cmd_write=1: the commands that write misc */
static bool usbnet_cmd_bcb27;           /* vayu_bcb_reboot27=1: allow recovery/android commands */
static bool usbnet_cmd_hid;             /* vayu_usb_hid=1: allow key/tap/swipe via SweetHID */
extern void sweet_hid_key(int key, int down);
extern void sweet_hid_touch(int finger, int down, int x, int y);

static int
usbnet_parse_ints(const char *p, int *vals, int maxn)
{
	int n = 0;
	while (*p != 0 && n < maxn) {
		while (*p == ' ' || *p == '\t') p++;
		if (*p == 0) break;
		int neg = 0, v = 0, any = 0;
		if (*p == '-') { neg = 1; p++; }
		while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; any = 1; }
		if (!any) break;
		vals[n++] = neg ? -v : v;
	}
	return n;
}

/* length bytes to the peer; false when it is gone (or did not take them in SO_SNDTIMEO) */
static bool
usbnet_cmd_send_bytes(socket_t cs, const char *data, size_t length)
{
	while (length > 0) {
		struct iovec iov = { .iov_base = (void *)(uintptr_t)data, .iov_len = length };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		size_t sent = 0;

		if (sock_send(cs, &msg, 0, &sent) != 0 || sent == 0) {
			return false;
		}
		data += sent;
		length -= sent;
	}
	return true;
}

static bool
usbnet_cmd_send(socket_t cs, const char *text)
{
	size_t length = strlen(text);

	while (length > 0) {
		struct iovec iov = { .iov_base = (void *)(uintptr_t)text, .iov_len = length };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		size_t sent = 0;

		if (sock_send(cs, &msg, 0, &sent) != 0 || sent == 0) {
			return false;
		}
		text += sent;
		length -= sent;
	}
	return true;
}

/* text has word somewhere in it (RescueParty's "--prompt_and_wipe_data" in misc's recovery field) */
static bool
usbnet_cmd_has(const char *text, const char *word)
{
	size_t n = strlen(word);

	for (; *text != 0; text++) {
		if (strncmp(text, word, n) == 0) {
			return true;
		}
	}
	return false;
}

static void
usbnet_cmd_thread(__unused void *arg, __unused wait_result_t wr)
{
	struct sockaddr_in me = { .sin_len = sizeof(me), .sin_family = AF_INET, .sin_port = htons(USBNET_CMD_PORT) };
	socket_t ls = NULL;
	int on = 1, index;

	/* en2 is there once usbnet_attach() has been (the thread starts after it); the listener is bound to it */
	for (;;) {
		index = usbnet_ifp != NULL ? (int)ifnet_index(usbnet_ifp) : 0;
		if (index != 0 && sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, NULL, &ls) == 0) {
			(void)sock_setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
			if (sock_setsockopt(ls, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index)) == 0 &&
			    sock_bind(ls, (struct sockaddr *)&me) == 0 && sock_listen(ls, 2) == 0) {
				break;
			}
			sock_close(ls);
			ls = NULL;
		}
		IOSleep(1000);
	}
	printf("vayu-usbnet: the command port is TCP %u on en2 (ping, bcb, ufs, bcb set, bcb clear, recovery, android, "
	    "reboot)\n", USBNET_CMD_PORT);
	for (;;) {
		struct timeval patience = { .tv_sec = 10, .tv_usec = 0 };
		char line[64], reply[256];
		socket_t cs = NULL;
		size_t got = 0;
		bool end = false;

		if (sock_accept(ls, NULL, 0, 0, NULL, NULL, &cs) != 0 || cs == NULL) {
			IOSleep(500);
			continue;
		}
		/* (a host that says nothing, or went away with the cable, frees this thread in 10 s) */
		(void)sock_setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
		(void)sock_setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
		while (got < sizeof(line) - 1) {
			struct iovec iov = { .iov_base = line + got, .iov_len = sizeof(line) - 1 - got };
			struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
			size_t n = 0;

			if (sock_receive(cs, &msg, 0, &n) != 0 || n == 0) {
				break;
			}
			got += n;
			line[got] = 0;
			if (strchr(line, '\n') != NULL) {
				break;
			}
		}
		line[got] = 0;
		for (char *c = line; *c != 0; c++) {
			if (*c == '\r' || *c == '\n') {
				*c = 0;
				break;
			}
		}
		if (strcmp(line, "ping") == 0) {
			strlcpy(reply, "pong\n", sizeof(reply));
		} else if (strcmp(line, "bcb") == 0) {
			char now[40], status[33], recovery[97];
			uint32_t dirty = 0;
			int error = vayu_ufs_bcb_get(now, sizeof(now));

			if (error == 0) {
				error = vayu_ufs_bcb_fields(status, sizeof(status), recovery, sizeof(recovery), &dirty);
			}
			if (error == 0) {
				snprintf(reply, sizeof(reply), "bcb: \"%s\" status \"%s\" recovery \"%s\" past-command %u%s\n", now,
				    status, recovery, dirty, usbnet_cmd_has(recovery, "wipe_data") ? " WIPE-ASKED" : "");
			} else {
				snprintf(reply, sizeof(reply), "bcb: not read (%d; bcb_reboot=1?)\n", error);
			}
		} else if (strcmp(line, "ufs") == 0) {
			char ledger[224];
			int error = vayu_ufs_diag(ledger, sizeof(ledger));

			if (error == 0) {
				snprintf(reply, sizeof(reply), "%s\n", ledger);
			} else if (error == ENODEV) {
				strlcpy(reply, "ufs: no ledger this run (vayu_ufs_diag=1?)\n", sizeof(reply));
			} else {
				snprintf(reply, sizeof(reply), "ufs: the ledger is not read (%d)\n", error);
			}
		} else if ((!usbnet_cmd_write && (strcmp(line, "bcb set") == 0 || strcmp(line, "bcb clear") == 0)) ||
		    (!usbnet_cmd_write && !usbnet_cmd_bcb27 &&
		    (strcmp(line, "android") == 0 || strcmp(line, "recovery") == 0))) {
			strlcpy(reply, "refused: that writes misc (usbnet_cmd_write=1 or vayu_bcb_reboot27=1 is not set): nothing done\n", sizeof(reply));
		} else if (strcmp(line, "bcb set") == 0 || strcmp(line, "bcb clear") == 0) {
			bool set = strcmp(line, "bcb set") == 0;
			int error = vayu_ufs_bcb_set(set, true);

			if (error == 0) {
				snprintf(reply, sizeof(reply), "bcb: misc's command %s (read back); nothing else done\n",
				    set ? "says boot-recovery" : "is clear");
			} else {
				snprintf(reply, sizeof(reply), "bcb: misc NOT written (%d; bcb_reboot=1 or vayu_bcb_reboot27=1?)\n",
				    error);
			}
		} else if (strcmp(line, "android") == 0) {
			int error = vayu_ufs_bcb_set(false, true);

			if (error == 0) {
				strlcpy(reply, "android: misc's command is clear (read back); the run ends, the phone restarts\n",
				    sizeof(reply));
				end = true;
			} else {
				snprintf(reply, sizeof(reply), "android: misc NOT written (%d; bcb_reboot=1 or "
				    "vayu_bcb_reboot27=1?): nothing done\n", error);
			}
		} else if (strcmp(line, "recovery") == 0) {
			int error = vayu_ufs_bcb_set(true, true);

			if (error == 0) {
				strlcpy(reply, "recovery: misc says boot-recovery (read back); the run ends, the phone restarts\n",
				    sizeof(reply));
				end = true;
			} else {
				snprintf(reply, sizeof(reply), "recovery: misc NOT written (%d; bcb_reboot=1 or "
				    "vayu_bcb_reboot27=1?): nothing done\n", error);
			}
		} else if (usbnet_cmd_hid && strncmp(line, "key ", 4) == 0) {
			int v[2] = {0, 80};
			int n = usbnet_parse_ints(line + 4, v, 2);
			if (n >= 1) {
				int ms = (n >= 2 && v[1] > 0 && v[1] <= 2000) ? v[1] : 80;
				sweet_hid_key(v[0], 1);
				IOSleep((unsigned int)ms);
				sweet_hid_key(v[0], 0);
				snprintf(reply, sizeof(reply), "key: %d (%d ms) ok\n", v[0], ms);
			} else {
				strlcpy(reply, "key: need KEY [MS]\n", sizeof(reply));
			}
		} else if (usbnet_cmd_hid && strncmp(line, "tap ", 4) == 0) {
			int v[3] = {0, 0, 50};
			int n = usbnet_parse_ints(line + 4, v, 3);
			if (n >= 2) {
				int ms = (n >= 3 && v[2] > 0 && v[2] <= 2000) ? v[2] : 50;
				sweet_hid_touch(0, 1, v[0], v[1]);
				IOSleep((unsigned int)ms);
				sweet_hid_touch(0, 0, v[0], v[1]);
				snprintf(reply, sizeof(reply), "tap: %d,%d (%d ms) ok\n", v[0], v[1], ms);
			} else {
				strlcpy(reply, "tap: need X Y [MS]\n", sizeof(reply));
			}
		} else if (usbnet_cmd_hid && strncmp(line, "swipe ", 6) == 0) {
			int v[6] = {0, 0, 0, 0, 16, 16};
			int n = usbnet_parse_ints(line + 6, v, 6);
			if (n >= 4) {
				int steps = (n >= 5 && v[4] >= 2 && v[4] <= 60) ? v[4] : 16;
				int ms = (n >= 6 && v[5] >= 5 && v[5] <= 200) ? v[5] : 16;
				for (int i = 0; i <= steps; i++) {
					int x = v[0] + ((v[2] - v[0]) * i) / steps;
					int y = v[1] + ((v[3] - v[1]) * i) / steps;
					sweet_hid_touch(0, 1, x, y);
					IOSleep((unsigned int)ms);
				}
				sweet_hid_touch(0, 0, v[2], v[3]);
				snprintf(reply, sizeof(reply), "swipe: %d,%d->%d,%d (%d x %dms) ok\n", v[0], v[1], v[2], v[3], steps, ms);
			} else {
				strlcpy(reply, "swipe: need X0 Y0 X1 Y1 [STEPS MS]\n", sizeof(reply));
			}
		} else if (strcmp(line, "reboot") == 0) {
			strlcpy(reply, "reboot: the run ends, the phone restarts\n", sizeof(reply));
			end = true;
		} else {
			strlcpy(reply, "? (ping, bcb, ufs, bcb set, bcb clear, recovery, android, reboot)\n", sizeof(reply));
		}
		(void)usbnet_cmd_send(cs, reply);
		sock_close(cs);
		printf("vayu-usbnet: command port: \"%s\": %s", line, reply);
		if (end) {
			(void)sync_internal();
			IOSleep(1000);          /* (the reply on its way out, the flash's last writes done) */
			loader_live_stop_set();
		}
	}
}

static void
usbnet_cmd_start(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("usbnet_cmd", &on, sizeof(on)) || on != 1) {
		return;
	}
	on = 0;
	usbnet_cmd_write = PE_parse_boot_argn("usbnet_cmd_write", &on, sizeof(on)) && on == 1;
	on = 0;
	usbnet_cmd_bcb27 = PE_parse_boot_argn("vayu_bcb_reboot27", &on, sizeof(on)) && on == 1;
	on = 0;
	usbnet_cmd_hid = PE_parse_boot_argn("vayu_usb_hid", &on, sizeof(on)) && on == 1;
	if (kernel_thread_start(usbnet_cmd_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* ---- the live log --------------------------------------------------------------------------- */

/*
 * usbnet_log=1: TCP 5140 on en2 alone (IP_BOUND_IF, as the command port), to one reader at a time: the kernel's log
 * as the loader gets it back after a run (osfmk/arm64/loader_return.c loader_log_copy: the first 512 KB of the
 * boot, then the ring of the newest), the whole of it so far and then as it grows. The host's end is
 * devices/poco-x3-pro/tools/phone-mode.sh log. The log goes on into loader_return.c's buffer as ever: a run
 * that ends hands the loader the same text.
 *
 * Nothing this thread does may print: every line of its own would come back to it as more log to send.
 * After telegdyd/ios-vayu, branch vayu-dev, commit 66d2e6bcb3c0 (its log_port_thread, from ios-jasmine).
 */
#define USBNET_LOG_PORT         5140


static void
usbnet_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	static char chunk[16384];
	struct sockaddr_in me = { .sin_len = sizeof(me), .sin_family = AF_INET, .sin_port = htons(USBNET_LOG_PORT) };
	socket_t ls = NULL;
	int on = 1, index;

	for (;;) {
		index = usbnet_ifp != NULL ? (int)ifnet_index(usbnet_ifp) : 0;
		if (index != 0 && sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, NULL, &ls) == 0) {
			(void)sock_setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
			if (sock_setsockopt(ls, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index)) == 0 &&
			    sock_bind(ls, (struct sockaddr *)&me) == 0 && sock_listen(ls, 1) == 0) {
				break;
			}
			sock_close(ls);
			ls = NULL;
		}
		IOSleep(1000);
	}
	/* (said once, before the first reader: from here on the thread is silent) */
	printf("vayu-usbnet: the live log is TCP %u on en2\n", USBNET_LOG_PORT);
	for (;;) {
		struct timeval patience = { .tv_sec = 20, .tv_usec = 0 };
		socket_t cs = NULL;
		uint64_t pos = 0;

		if (sock_accept(ls, NULL, 0, 0, NULL, NULL, &cs) != 0 || cs == NULL) {
			IOSleep(500);
			continue;
		}
		/* (a reader that went away without a word -- the cable pulled -- frees this thread in 20 s) */
		(void)sock_setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
		for (;;) {
			uint32_t n = loader_log_copy(&pos, chunk, sizeof(chunk));

			if (n == 0) {
				char c;
				struct iovec iov = { .iov_base = &c, .iov_len = 1 };
				struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
				size_t got = 0;

				IOSleep(100);
				/* (a reader that closed its end is let go while the log is quiet: the next one is waiting) */
				if (!link_up || (sock_receive(cs, &msg, MSG_DONTWAIT | MSG_PEEK, &got) == 0 && got == 0)) {
					break;
				}
				continue;
			}
			if (!usbnet_cmd_send_bytes(cs, chunk, n)) {
				break;
			}
		}
		sock_close(cs);
	}
}

static void
usbnet_log_start(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("usbnet_log", &on, sizeof(on)) || on != 1) {
		return;
	}
	if (kernel_thread_start(usbnet_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* ---- the frame stream ----------------------------------------------------------------------- */

#if defined(__clang__)
/* (the tree's rule for new code: both of these are errors, as vayu_fbthumb.c makes them -- scoped to this block) */
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wuninitialized"
#pragma clang diagnostic error "-Wsometimes-uninitialized"
#endif

/*
 * vayu_fbstream=1 (default 0): the screen, live, as binary frames on en2 alone, TCP 5144.
 *
 * The log's port (5140, usbnet_log=1) is the kernel's log and has to stay the log: a frame written into it would
 * interleave with log lines, and printing one as base64 would cost a third more bytes and all of the CPU. So this
 * is a port of its own, and nothing on it prints and nothing base64s: the frames are binary, and the codec is
 * sys/vayu_fbstream.h's -- a row that did not change is one 0x00 byte, a row that did is RLE'd RGB565, and every
 * frame carries mach_absolute_time() in ms so the host can put it where it belongs in time. The only text either
 * way is the one line the client may send first, "div=3 fps=30".
 *
 * What a client sees, at 30 fps by default and 360x800 (a 1080x2400 panel shrunk by 3):
 *
 *   a still screen                         24 bytes a frame (flags UNCHANGED, no payload)
 *   a row of text changed, a cursor        tens of bytes
 *   a scroll or an animation               1-60 KB a frame
 *   every 60th frame, and the first        a keyframe: the whole screen, RLE'd, a few hundred KB at worst
 *
 * Nothing runs and nothing is allocated while no client is connected: the thread is asleep in sock_accept(), and
 * the three buffers are allocated on the way in and freed the moment the client goes -- the cable pulled, nc
 * killed, the host's reader closed. Reading the panel is one sample a div x div block (vayu_fbs_downsample_rgb565),
 * so a frame costs a line of reads, not a full-size copy of the screen.
 *
 * Nothing here may print: every line of its own would come back as more log on 5140, and this stream is meant to
 * cost the log nothing at all. The one line before the first client, as the log port says its own.
 */
#define USBNET_FB_PORT          5144
#define USBNET_FB_CFG_MS        200             /* (the patience for the client's line: nc sends none) */
#define USBNET_FB_FRAME_MAX     (4 * 1024 * 1024) /* (w * h * 2 of the shrunk screen, at most) */
#define USBNET_FB_SND_SEC       20              /* (a host that stops reading is let go in this long) */

#ifndef NSEC_PER_MSEC
#define NSEC_PER_MSEC           1000000ull
#endif
#ifndef NSEC_PER_SEC
#define NSEC_PER_SEC            1000000000ull
#endif

extern uint64_t mach_absolute_time(void);
extern void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
/* iokit/Kernel/arm/SweetFramebuffer.cpp: the buffer on scanout, and its geometry; 0 before the framebuffer starts */
extern int hakios_fb_scanned(uintptr_t *base, uint32_t *width, uint32_t *height, uint32_t *rowbytes,
    unsigned *index);
extern uint64_t hakios_fb_scan_gen(void);
extern int hakios_fb_scanned_acquire(uintptr_t *base, uint32_t *width, uint32_t *height, uint32_t *rowbytes,
    unsigned *index, uint64_t *gen, void **token);
extern void hakios_fb_scanned_release(void *token);

static uint64_t
usbnet_fb_now_ns(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

/* the client is gone: it closed its end, or the cable went (the peek finds EOF and nothing to read) */
static bool
usbnet_fb_gone(socket_t cs)
{
	char c;
	struct iovec iov = { .iov_base = &c, .iov_len = 1 };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
	size_t got = 0;

	return sock_receive(cs, &msg, MSG_DONTWAIT | MSG_PEEK, &got) == 0 && got == 0;
}

/*
 * The header and the payload in one send: one call a frame, so that a frame never starts in the middle of another,
 * and nothing for Nagle to hold back between the two (TCP_NODELAY is set on the connection as well).
 */
static bool
usbnet_fb_send(socket_t cs, const uint8_t *hdr, const uint8_t *payload, size_t payload_len)
{
	struct iovec iov[2];
	int iov_count = 1;
	size_t iov_index = 0;

	iov[0].iov_base = (void *)(uintptr_t)hdr;
	iov[0].iov_len = VAYU_FBS_HDR_SIZE;
	if (payload != NULL && payload_len != 0) {
		iov[1].iov_base = (void *)(uintptr_t)payload;
		iov[1].iov_len = payload_len;
		iov_count = 2;
	}
	while (iov_index < (size_t)iov_count) {
		struct msghdr msg = { .msg_iov = &iov[iov_index], .msg_iovlen = iov_count - (int)iov_index };
		size_t sent = 0;

		if (sock_send(cs, &msg, 0, &sent) != 0 || sent == 0) {
			return false;
		}
		while (sent != 0 && iov_index < (size_t)iov_count) {
			if (sent >= iov[iov_index].iov_len) {
				sent -= iov[iov_index].iov_len;
				iov_index++;
			} else {
				iov[iov_index].iov_base = (void *)((uintptr_t)iov[iov_index].iov_base + sent);
				iov[iov_index].iov_len -= sent;
				sent = 0;
			}
		}
	}
	return true;
}

/*
 * One client, from its line to its last frame: the buffers are allocated here and freed here, so that a phone with
 * nobody watching it has nothing allocated for this at all.
 */
static void
usbnet_fbstream_serve(socket_t cs)
{
	struct timeval brief = { .tv_sec = 0, .tv_usec = USBNET_FB_CFG_MS * 1000 };
	struct timeval patience = { .tv_sec = USBNET_FB_SND_SEC, .tv_usec = 0 };
	char line[VAYU_FBS_CFG_MAX];
	size_t got = 0;
	uint32_t div = VAYU_FBS_DIV_DEFAULT, fps = VAYU_FBS_FPS_DEFAULT;
	uint32_t w = 0, h = 0, sw = 0, sh = 0, rowbytes = 0;
	uintptr_t base = 0;
	unsigned index = 0;
	uint8_t *prev = NULL, *cur = NULL, *enc = NULL;
	size_t frame_bytes = 0, enc_cap = 0;
	uint64_t period_ns = NSEC_PER_SEC, next_ns = 0;
	uint32_t seq = 0;
	int on = 1;

	line[0] = 0;
	(void)sock_setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
	(void)sock_setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof(patience));
	/* (the client's line, if it sends one: 200 ms is enough for nc to show that it has none) */
	(void)sock_setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &brief, sizeof(brief));
	while (got < sizeof(line) - 1) {
		struct iovec iov = { .iov_base = line + got, .iov_len = sizeof(line) - 1 - got };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		size_t n = 0;

		if (sock_receive(cs, &msg, 0, &n) != 0 || n == 0) {
			break;
		}
		got += n;
		line[got] = 0;
		if (strchr(line, '\n') != NULL) {
			break;
		}
	}
	line[got] = 0;
	(void)vayu_fbs_parse_req(line, &div, &fps);

	/* the panel's buffer: the frame is its size / div (360x800 of a 1080x2400 phone at the default 3) */
	for (;;) {
		if (hakios_fb_scanned(&base, &sw, &sh, &rowbytes, &index) != 0 && base != 0 && sw >= div && sh >= div) {
			break;
		}
		if (!link_up || usbnet_fb_gone(cs)) {
			return;                 /* (nothing has been allocated yet) */
		}
		IOSleep(250);
	}
	w = sw / div;
	h = sh / div;
	frame_bytes = (size_t)w * h * 2;
	if (w == 0 || h == 0 || frame_bytes > USBNET_FB_FRAME_MAX) {
		return;
	}
	/* (a row at its worst: 0x01, a control byte every 128 pixels, and two bytes a pixel) */
	enc_cap = frame_bytes + (size_t)h + (size_t)h * ((w + VAYU_FBS_RUN_MAX - 1) / VAYU_FBS_RUN_MAX) + 16;
	prev = kalloc_data(frame_bytes, Z_WAITOK);
	cur = kalloc_data(frame_bytes, Z_WAITOK);
	enc = kalloc_data(enc_cap, Z_WAITOK);
	if (prev == NULL || cur == NULL || enc == NULL) {
		goto done;
	}
	period_ns = NSEC_PER_SEC / (uint64_t)fps;
	next_ns = usbnet_fb_now_ns();
	uint64_t last_gen = 0;
	unsigned last_index = 0xffffffffu;
	while (link_up) {
		struct vayu_fbs_hdr hdr;
		uint8_t wire[VAYU_FBS_HDR_SIZE];
		uint8_t flags = 0;
		uint32_t ow = 0, oh = 0;
		uint64_t gen = 0;
		void *tok = NULL;
		size_t len;
		int force_kf = (seq % VAYU_FBS_KEYFRAME_EVERY) == 0;
		int updated = 0;

		/*
		 * f35: acquire retained scanout buffer + monotonic generation so we never UAF a recycled SweetSurface,
		 * skip uncached DDR reads entirely when no frame was presented, and retry once if a flip raced mid-read.
		 */
		if (hakios_fb_scanned_acquire(&base, &sw, &sh, &rowbytes, &index, &gen, &tok) == 0 || base == 0 ||
		    sw / div != w || sh / div != h) {
			hakios_fb_scanned_release(tok);
			break;
		}
		if (seq > 0 && gen != 0 && gen == last_gen && index == last_index) {
			hakios_fb_scanned_release(tok);
			if (!force_kf) {
				flags = (uint8_t)VAYU_FBS_FLAG_UNCHANGED;
				len = 0;
			} else {
				/* Keyframe of unchanged screen: encode cached prev directly in RAM, 0 framebuffer reads */
				len = vayu_fbs_encode_frame((const uint16_t *)(const void *)prev, NULL, w, h, 1,
				    enc, enc_cap, &flags);
				if (len == (size_t)-1) {
					break;
				}
			}
		} else {
			int ds_ok = (vayu_fbs_downsample_rgb565((const uint8_t *)(uintptr_t)base, sw, sh, rowbytes, div,
			    (uint16_t *)(void *)cur, &ow, &oh) == 0 && ow == w && oh == h);
			uint64_t gen_after = hakios_fb_scan_gen();
			hakios_fb_scanned_release(tok);
			tok = NULL;
			if (!ds_ok) {
				break;
			}
			/* If a flip landed mid-downsample on a double-buffered swapchain, grab one clean post-flip frame */
			if (gen != 0 && gen_after != gen) {
				if (hakios_fb_scanned_acquire(&base, &sw, &sh, &rowbytes, &index, &gen, &tok) != 0 &&
				    base != 0 && sw / div == w && sh / div == h) {
					ds_ok = (vayu_fbs_downsample_rgb565((const uint8_t *)(uintptr_t)base, sw, sh,
					    rowbytes, div, (uint16_t *)(void *)cur, &ow, &oh) == 0 && ow == w && oh == h);
					hakios_fb_scanned_release(tok);
					tok = NULL;
					if (!ds_ok) {
						break;
					}
				} else {
					hakios_fb_scanned_release(tok);
					break;
				}
			}
			len = vayu_fbs_encode_frame((const uint16_t *)(const void *)cur,
			    seq == 0 ? NULL : (const uint16_t *)(const void *)prev, w, h,
			    force_kf, enc, enc_cap, &flags);
			if (len == (size_t)-1) {
				break;                  /* (cannot happen with a buffer sized as above; not a crash if it does) */
			}
			last_gen = gen;
			last_index = index;
			updated = 1;
		}
		hdr.magic = VAYU_FBS_MAGIC;
		hdr.seq = seq;
		hdr.ts_ms = (uint32_t)(usbnet_fb_now_ns() / NSEC_PER_MSEC);
		hdr.width = (uint16_t)w;
		hdr.height = (uint16_t)h;
		hdr.fmt = (uint8_t)VAYU_FBS_FMT_RGB565_ROWRLE;
		hdr.flags = flags;
		hdr.reserved = 0;
		hdr.payload_len = (uint32_t)len;
		vayu_fbs_hdr_write(wire, &hdr);
		if (!usbnet_fb_send(cs, wire, enc, len)) {
			break;
		}
		seq++;
		if (updated) {
			uint8_t *swap = prev;           /* (what the client has is what was just sent: cur) */
			prev = cur;
			cur = swap;
		}
		/* (the pace: an absolute schedule, so that a slow frame does not push every frame after it late) */
		next_ns += period_ns;
		{
			uint64_t now = usbnet_fb_now_ns();

			if (now < next_ns) {
				uint64_t rem_ms = (next_ns - now) / NSEC_PER_MSEC;

				if (rem_ms != 0) {
					IOSleep((unsigned int)(rem_ms > 1000 ? 1000 : rem_ms));
				}
			} else if (now - next_ns > period_ns * 4) {
				next_ns = now;  /* (a keyframe over a slow link: the schedule starts again from here) */
			}
		}
		if (usbnet_fb_gone(cs)) {
			break;
		}
	}
done:
	if (prev != NULL) {
		kfree_data(prev, frame_bytes);
	}
	if (cur != NULL) {
		kfree_data(cur, frame_bytes);
	}
	if (enc != NULL) {
		kfree_data(enc, enc_cap);
	}
}

static void
usbnet_fbstream_thread(__unused void *arg, __unused wait_result_t wr)
{
	struct sockaddr_in me = { .sin_len = sizeof(me), .sin_family = AF_INET, .sin_port = htons(USBNET_FB_PORT) };
	socket_t ls = NULL;
	int on = 1, index;

	for (;;) {
		index = usbnet_ifp != NULL ? (int)ifnet_index(usbnet_ifp) : 0;
		if (index != 0 && sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, NULL, &ls) == 0) {
			(void)sock_setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
			if (sock_setsockopt(ls, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index)) == 0 &&
			    sock_bind(ls, (struct sockaddr *)&me) == 0 && sock_listen(ls, 1) == 0) {
				break;
			}
			sock_close(ls);
			ls = NULL;
		}
		IOSleep(1000);
	}
	/* (said once, before the first client: from here on the thread is silent -- see the top of this section) */
	printf("vayu-usbnet: the frame stream is TCP %u on en2 (vayu_fbstream=1)\n", USBNET_FB_PORT);
	for (;;) {
		socket_t cs = NULL;

		/*
		 * Nothing allocated, nothing read, no CPU: this is where the thread lives when nobody is watching, asleep
		 * in the accept until a host connects.
		 */
		if (sock_accept(ls, NULL, 0, 0, NULL, NULL, &cs) != 0 || cs == NULL) {
			IOSleep(500);
			continue;
		}
		usbnet_fbstream_serve(cs);
		sock_close(cs);
	}
}

static void
usbnet_fbstream_start(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("vayu_fbstream", &on, sizeof(on)) || on != 1) {
		return;                         /* (default 0: nothing started, nothing listening, nothing allocated) */
	}
	if (kernel_thread_start(usbnet_fbstream_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

/* ---- what the controller's side calls -------------------------------------------------------- */

void
vayu_usbnet_set_publisher(vayu_usbnet_publish_fn fn)
{
	usbnet_publisher = fn;
}

void
vayu_usbnet_ecm_init(void)
{
	uint32_t manual = 0, recover = 0;

	/*
	 * vayu_usb_recover=1 (default 0: i16's own header says "default 0", its code took the absence of the
	 * argument for 1). Read before the level, so that level 2's enumeration, which has ep0 and the SETUP
	 * TRB to look after but no interface, has it too.
	 */
	usbnet_recover = PE_parse_boot_argn("vayu_usb_recover", &recover, sizeof(recover)) && recover != 0;
	printf("vayu-usbnet: recovery %s\n",
	    usbnet_recover ? "on (vayu_usb_recover=1)" : "off (vayu_usb_recover=0)");
	if (vayu_usbnet_level() < 3) {
		return;
	}
	if (!usbnet_attach()) {
		return;
	}
	/*
	 * configd makes a network service only of an interface it finds in IOKit (hakios.wlan.cpp's top
	 * comment); with one, en2 is configured like any Ethernet port: DHCP from the host (its dnsmasq
	 * hands out 10.11.0.2, the router and DNS), and the routing, DNS and reachability that apps see.
	 * usbnet_static=1 instead: the address and default route from here, enough for ssh and ping (no
	 * DNS: that is configd's to give mDNSResponder).
	 */
	PE_parse_boot_argn("usbnet_static", &manual, sizeof(manual));
	if (manual != 0) {
		usbnet_ipv4();
	} else if (usbnet_publisher != NULL) {
		usbnet_publisher("en2", usbnet_address);
		printf("vayu-usbnet: en2 left to configd (DHCP); usbnet_static=1 would set it here\n");
	} else {
		printf("vayu-usbnet: en2 has no address: nothing publishes it to configd on this kernel (usbnet_static=1)\n");
	}
	usbnet_cmd_start();
	usbnet_log_start();
	usbnet_fbstream_start();
}

void
vayu_usbnet_ecm_connect(void)
{
	/* (gadget.c:3392 dwc3_gadget_conndone_interrupt: the speed is known, ep0 is 64 by now) */
	if (vayu_usbnet_ep_config(USB_EP_EP0OUT, USB_DEPCFG_TYPE_CONTROL, 64, 0, 0, false, 2) != 0 ||
	    vayu_usbnet_ep_config(USB_EP_EP0IN, USB_DEPCFG_TYPE_CONTROL, 64, 0, 0, false, 2) != 0) {
		printf("vayu-usbnet: ep0 cannot be told the speed\n");
	}
}

void
vayu_usbnet_ecm_quiesce_soft(void)
{
	usbnet_data_stop();
	ep0_end();
	ep0_configured = false;
	usbnet_config_pending = false;
	ep0_alt = 0;
	usbnet_suspended = false;
	usbnet_backoff = 0;
	ep0_status_pending = false;
	ep0_length = 0;
	ep0_wlength = 0;
	ep0_state = EP0_ARMED;
	ep0_active = -1;
}

void
vayu_usbnet_ecm_reset(void)
{
	usbnet_data_stop();
	vayu_usbnet_mux_reset(); /* M01_USB_MUX: reset */
	ep0_configured = false;
	usbnet_config_pending = false;
	ep0_alt = 0;
	usbnet_suspended = false;
	usbnet_backoff = 0;
	ep0_status_pending = false;
	/* (a halt the host set does not outlive the reset: gadget.c dwc3_clear_stall_all_ep) */
	vayu_usbnet_ep_cmd(USB_EP_NOTIFY, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
	vayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
	vayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
	/*
	 * (an armed SETUP TRB lives through a bus reset, which is what ep0.c assumes; a request that was
	 * under way is ended first, gadget.c:3360 dwc3_ep0_end_control_data. f15x, with recovery on: ep0 is
	 * ended and re-armed whatever its state, and no SETSTALL is sent to race the host's next SETUP)
	 */
	if (usbnet_recover || vayu_usbnet_stable()) {
		ep0_end();
		ep0_length = 0;
		ep0_wlength = 0;
		ep0_restart();
	} else if (ep0_state != EP0_ARMED) {
		ep0_end();
		vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_SETSTALL, 0, 0, 0);
		ep0_restart();
	}
}

void
vayu_usbnet_ecm_disconnect(void)
{
	if (vayu_usbnet_stable()) {
	vayu_usbnet_mux_reset(); /* M01_USB_MUX: disconnect */
		usbnet_data_stop();
	} else {
		usbnet_data_abandon();
	}
	ep0_configured = false;
	usbnet_config_pending = false;
	ep0_alt = 0;
	usbnet_suspended = false;
	usbnet_backoff = 0;
	ep0_status_pending = false;
	if (usbnet_recover || vayu_usbnet_stable()) {
		/* (f15x: ended and re-armed whatever the state: the connection's stages went with it) */
		ep0_end();
		ep0_length = 0;
		ep0_wlength = 0;
		ep0_restart();
	} else if (ep0_state != EP0_ARMED) {
		ep0_end();
		ep0_restart();
	}
}

/*
 * ULSTCNG (vayu_usbnet.c event_one, case 3): the link state DSTS.USBLNKST reports. vayu_usb_recover=1
 * only -- 3 is U3, the bus suspended; anything else after it is the resume, which the host does not
 * follow with a SET_CONFIGURATION: the rings and the notifications come back from here.
 */
void
vayu_usbnet_ecm_link(uint32_t state)
{
	if (!usbnet_recover && !vayu_usbnet_stable()) {
		return;
	}
	if (state == USBNET_LINK_SUSPEND) {
		if (vayu_usbnet_stable() && !ep0_configured) {
			return;         /* Ignore pre-enumeration link state 3 right after RUN_STOP */
		}
		if (usbnet_suspended) {
			return;
		}
		usbnet_suspended = true;
		usbnet_recovery.suspends++;
		if (vayu_usbnet_stable()) {
			usbnet_data_stop();
		} else {
			usbnet_data_abandon();  /* (no endpoint command: the core's clocks are gone with the bus) */
		}
		printf("vayu-usbnet: the host sleeps: the rings stopped\n");
		return;
	}
	if (!usbnet_suspended) {
		return;
	}
	usbnet_suspended = false;
	usbnet_backoff = 0;
	printf("vayu-usbnet: the bus is awake: the endpoints and the rings again\n");
	usbnet_data_rewind();
}

/*
 * One look per pass of the event loop (vayu_usbnet.c event_loop), vayu_usb_recover=1 only: what should
 * be running and is not, and ep0's SETUP TRB. Same thread as the events, so no lock is needed for the
 * OUT ring; the IN ring is the stack's thread too and is taken under usbnet_lock, as usbnet_tx does.
 */
void
vayu_usbnet_ecm_tick(void)
{
	bool failed = false;

	if (!usbnet_recover && !vayu_usbnet_stable()) {
		return;                         /* (vayu_usb_recover=0: the loop is the base's, to the millisecond) */
	}
	usbnet_ep0_watch();
	usbnet_config_retry();
	if (usbnet_suspended) {
		return;
	}
	if (usbnet_backoff != 0) {
		usbnet_backoff--;
		return;
	}
	if (data_up) {
		lck_mtx_lock(&usbnet_lock);
		if (!in_running && in_used != 0) {
			usbnet_in_kick();
			failed = !in_running;
		}
		lck_mtx_unlock(&usbnet_lock);
		if (!out_running) {
			usbnet_out_kick();
			failed = failed || !out_running;
		}
	}
	if (failed) {
		usbnet_backoff = 1000;
	}
}

void
vayu_usbnet_ecm_ep_event(unsigned int phys, uint32_t event, uint32_t status, uint32_t param)
{
	(void)param;

	switch (phys) {
	case USB_EP_EP0OUT:
	case USB_EP_EP0IN:
		if (event == USB_DEPEVT_XFERCOMPLETE || event == USB_DEPEVT_XFERINPROGRESS) {
			ep0_complete(phys);
		} else if (event == USB_DEPEVT_XFERNOTREADY) {
			ep0_notready(phys, status);
		}
		break;
	case USB_EP_NOTIFY:
		if (event == USB_DEPEVT_XFERCOMPLETE) {
			uint32_t phase = notify_phase;

			notify_phase = 0;
			if (phase == 1) {
				notify_send(2);
			}
		}
		break;
	case USB_EP_OUT:
		out_drain();
		if (event == USB_DEPEVT_XFERNOTREADY && data_up) {
			if (vayu_usbnet_stable() && (status & USB_DEPEVT_STATUS_XFER_ACTIVE) == 0) {
				out_running = false;
				out_rsc = 0;
			}
			if (!out_running) {
				usbnet_out_kick();      /* (no transfer runs: start one at the oldest TRB, gadget.c:3098) */
			}
		}
		break;
	case USB_EP_IN:
		lck_mtx_lock(&usbnet_lock);
		in_reclaim();
		if (event == USB_DEPEVT_XFERCOMPLETE) {
			/* (only after an ENDTRANSFER, as no TRB carries LST: the transfer is over) */
			in_running = false;
			in_rsc = 0;
		} else if (vayu_usbnet_stable() && event == USB_DEPEVT_XFERNOTREADY &&
		    (status & USB_DEPEVT_STATUS_XFER_ACTIVE) == 0) {
			in_running = false;
			in_rsc = 0;
		}
		if (!in_running && in_used != 0 && data_up) {
			usbnet_in_kick();
		}
		lck_mtx_unlock(&usbnet_lock);
		break;
	case USB_EP_MUX_OUT: /* M01_USB_MUX */
	case USB_EP_MUX_IN:
		vayu_usbnet_mux_ep_event(phys, event, status);
		break;
	default:
		printf("vayu-usbnet: endpoint %u: event %u\n", phys, event);
		break;
	}
}

void
vayu_usbnet_ecm_counters(void)
{
	if (!ep0_configured) {
		return;
	}
	vayu_usbnet_mux_counters(); /* M01_USB_MUX */
	printf("vayu-usbnet: %llu frames in (%llu bytes), %llu out (%llu bytes), %llu dropped; %llu events\n",
	    usbnet_count.rx_frames, usbnet_count.rx_bytes, usbnet_count.tx_frames, usbnet_count.tx_bytes,
	    usbnet_count.drops, vayu_usbnet_events());
	if (usbnet_recover) {
		printf("vayu-usbnet: recovery: %llu rewinds, %llu suspends; %s\n", usbnet_recovery.rewinds,
		    usbnet_recovery.suspends, usbnet_suspended ? "the bus is suspended" : "the bus is on");
	}
}
