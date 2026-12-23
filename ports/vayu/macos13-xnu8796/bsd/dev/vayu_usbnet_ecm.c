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
 * STATUS -> SETUP. The bulk rings are Linux's (gadget.c: 31 TRBs and a link TRB back to the first,
 * no LST, so the transfer never ends and UPDATETRANSFER tells the controller about new TRBs). The
 * memory is uncached (vayu_usbnet.c dma_area()); vayu_usbnet_clean/inval are barriers.
 *
 * usbnet_cmd=1: a command port on en2 alone, TCP 5141 (below, "the command port"). It follows another HakiOS
 * port: telegdyd/ios-vayu, branch vayu-dev, commit 66d2e6bcb3c0 (its command port, from ios-jasmine).
 *
 * usbnet_log=1: the kernel's log, live, on en2 alone, TCP 5140 (below, "the live log"; the same commit's log port).
 * vayu_usb_ncm=1 (default 0): CDC-NCM instead of CDC-ECM -- Windows has usbncm.sys in the box and no
 * ECM driver, Linux's cdc_ncm and macOS drive both. The descriptors (an interface association, device
 * class 0xef/2/1, subclass 0x0d, the NCM functional descriptor, data protocol 1), NCM 1.0's class
 * requests (two of them with an OUT data stage), and on the bulk endpoints NTB-16 blocks -- a header ("NCMH"),
 * a table ("NCM0") of the frames in the block, then the frames -- instead of bare frames. One frame
 * per block going out, as ios-jasmine's sweet_usb sends them; any number coming in. A block is at most
 * 2 KiB both ways (GET_NTB_PARAMETERS), so a block is one TRB of the rings below, as a frame is with
 * ECM. The origin of this port is the same file in the vayu-dev fork (wt-vayu-dev's xnu tree).
 * vayu_usb_recover=1 (default 0): the rings and ep0 brought back after the cable was pulled out and
 * put back, and after the host slept on the bus (below, "recovery").
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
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
#include <netinet/in.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/vayu_usbnet.h>
#include <sys/vayu_usbnet_mux.h> /* N08_MAC13_USB_MUX */

extern void loader_log_putc(char c);
extern void HakiosEthernetStart(const char *interface, const uint8_t *address);   /* iokit/Kernel/hakios.wlan.cpp */
extern int rtrequest(int req, struct sockaddr *dst, struct sockaddr *gateway, struct sockaddr *netmask, int flags,
    struct rtentry **ret_nrt);                                                      /* bsd/net/route.c */

static int tee_printf(const char *format, ...) __printflike(1, 2);

static int
tee_printf(const char *format, ...)
{
	char line[320];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {        /* (not on the way out: loader_return runs with interrupts off) */
		(printf)("%s", line);
	}
	return length;
}
#define printf(...) tee_printf(__VA_ARGS__)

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
#define USB_CDC_SUBCLASS_NCM    0x0d
#define USB_DT_IAD              0x0b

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

/*
 * NCM: the same function behind an interface association (device class 0xef/2/1, which Windows wants
 * before it gives a function of two interfaces to one driver), its own product number (0xd00f: so that
 * a host that met the ECM one does not reuse what it decided then), subclass 0x0d, the NCM functional
 * descriptor (1.00, no optional requests) and protocol 1 on the data interface. The layout of Linux's
 * f_ncm.c and of ios-jasmine's sweet_usb; the endpoints are the ECM ones, so the endpoints, the rings
 * and everything above them are the code below unchanged.
 */
static const uint8_t usbnet_device_ncm[] = {
	18, USB_DT_DEVICE,
	0x00, 0x02,
	0xef, 0x02, 0x01,
	64,
	0xd1, 0x18,
	0x0f, 0xd0,
	0x00, 0x01,
	1, 2, 3,
	1,
};

static const uint8_t usbnet_config_ncm[] = {
	/* configuration: 94 bytes, 2 interfaces, value 1, 0xc0 (self-powered), 250 = 500 mA */
	9, USB_DT_CONFIG, 0, 0, 2, 1, 0, 0xc0, 250,
	/* interface association: interfaces 0-1, CDC NCM */
	8, USB_DT_IAD, 0, 2, USB_CLASS_CDC, USB_CDC_SUBCLASS_NCM, 0, 0,
	/* interface 0: CDC NCM control, one endpoint */
	9, USB_DT_INTERFACE, 0, 0, 1, USB_CLASS_CDC, USB_CDC_SUBCLASS_NCM, 0, 0,
	/* CDC header: bcdCDC 1.10 */
	5, USB_DT_CS_INTERFACE, 0x00, 0x10, 0x01,
	/* CDC union: interface 0 controls interface 1 */
	5, USB_DT_CS_INTERFACE, 0x06, 0, 1,
	/* Ethernet networking: MAC at string 4, no statistics, 1514-byte frames, no filters */
	13, USB_DT_CS_INTERFACE, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0,
	/* NCM functional descriptor: bcdNcmVersion 1.00, bmNetworkCapabilities 0 */
	6, USB_DT_CS_INTERFACE, 0x1a, 0x00, 0x01, 0x00,
	/* EP 1 IN: the notifications, interrupt, 16 bytes, every 32 ms in high speed */
	7, USB_DT_ENDPOINT, 0x81, USB_ENDPOINT_XFER_INT, 16, 0, 9,
	/* interface 1 alternate 0: no endpoints; protocol 1 on both settings (NCM) */
	9, USB_DT_INTERFACE, 1, 0, 0, USB_CLASS_CDC_DATA, 0, 0x01, 0,
	/* interface 1 alternate 1: the blocks, 512-byte packets both ways */
	9, USB_DT_INTERFACE, 1, 1, 2, USB_CLASS_CDC_DATA, 0, 0x01, 0,
	7, USB_DT_ENDPOINT, 0x82, USB_ENDPOINT_XFER_BULK, 0, 2, 0,
	7, USB_DT_ENDPOINT, 0x02, USB_ENDPOINT_XFER_BULK, 0, 2, 0,
};

/* vayu_usb_ncm=1: NCM instead of ECM. It is the descriptors and the framing only: one interface
 * (en2), one set of endpoints. */
static bool usbnet_ncm;
/*
 * The bulk endpoints' maxpacket. High speed is 512 (USB_MAXPACKET); the core reports full or low speed
 * in DSTS after a connect, and a 512-byte maxpacket on a full-speed bus makes every OUT transfer a
 * babble. usbnet_resetfix=1 (E-12) sets it from DSTS in vayu_usbnet_ecm_connect(); with the flag off it
 * is USB_MAXPACKET for the whole run, as before.
 */
static uint32_t usbnet_maxpacket = USB_MAXPACKET;

/*
 * NTB-16 (CDC NCM 1.0, 3.2-3.3): little-endian fields. A block is the NTH (12 bytes), the NDP with
 * one entry and its terminator (16 bytes at wNdpIndex 12) and then the frame at NCM_TX_HDR, which the
 * entry points at -- what ios-jasmine's sweet_usb sends, tested against Windows' usbncm.sys.
 */
#define NCM_NTB_MAX             2048    /* = USB_FRAME_MAX: one block, one TRB */
#define NCM_NTH16_SIG           0x484d434eu     /* "NCMH" */
#define NCM_NDP16_SIG           0x304d434eu     /* "NCM0": no CRC */
#define NCM_NDP16_SIG_CRC       0x314d434eu     /* "NCM1": each frame followed by its CRC */
#define NCM_TX_HDR              28      /* NTH16 12 + NDP16 8 + one entry 4 + the terminating entry 4 */
#define NCM_NTB_MIN             (NCM_TX_HDR + ETHER_MAX_LEN - ETHER_CRC_LEN)
#define NCM_REQ_SET_PACKET_FILTER   0x43        /* SET_ETHERNET_PACKET_FILTER: ECM has it too */
#define NCM_REQ_GET_NTB_PARAMETERS  0x80
#define NCM_REQ_SET_MULTICAST_FILTERS 0x44
#define NCM_REQ_GET_NTB_FORMAT      0x83
#define NCM_REQ_SET_NTB_FORMAT      0x84
#define NCM_REQ_GET_NTB_INPUT_SIZE  0x85
#define NCM_REQ_SET_NTB_INPUT_SIZE  0x86
#define NCM_REQ_GET_MAX_DATAGRAM    0x87
#define NCM_REQ_SET_MAX_DATAGRAM    0x88
#define NCM_REQ_GET_CRC_MODE        0x89
#define NCM_REQ_SET_CRC_MODE        0x8a

static uint32_t ncm_in_max = NCM_NTB_MAX;  /* dwNtbInMaxSize: a block of ours, as the host allows it */
static uint32_t ncm_datagram_max = ETHER_MAX_LEN - ETHER_CRC_LEN;
static uint16_t ncm_sequence;              /* wSequence of the next block, one per block out */
static uint8_t ncm_out_request;            /* the class request whose OUT data stage is the host's */

static struct {
	uint64_t blocks_in, blocks_out, bad;
} ncm_count;

static inline uint32_t
ld16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static inline uint32_t
ld32(const uint8_t *p)
{
	return ld16(p) | ld16(p + 2) << 16;
}

static inline void
st16(uint8_t *p, uint32_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

static inline void
st32(uint8_t *p, uint32_t value)
{
	st16(p, value);
	st16(p + 2, value >> 16);
}

/* Strings 1..4, and 0 the language: UTF-16LE in the wire format, built into the caller's buffer. */
static uint32_t
usbnet_string(uint32_t index, uint8_t *out)
{
	static const char *const strings[] = { "XNU", "vayu usbnet", "vayu0", "02A0B0C0D001" };
	/*
	 * String 4 (iMACAddress) is the HOST interface's MAC address (CDC ECM/NCM 1.0: assigned to the
	 * host's usb0/enx... NIC). It MUST differ from our en2 MAC (usbnet_address = 02:a0:b0:c0:d0:02);
	 * using 02A0B0C0D002 gave both ends the same MAC and broke ARP/L2 framing completely.
	 */
	static const char *const strings_ncm[] = { "XNU", "vayu ncm", "vayu0", "02A0B0C0D001" };
	const char *text;
	uint32_t length;

	if (index == 0) {
		out[0] = 4;
		out[1] = USB_DT_STRING;
		out[2] = 0x09;                  /* LANGID 0x0409: English, United States */
		out[3] = 0x04;
		return 4;
	}
	{ /* N08_MAC13_USB_MUX: Apple VID string descriptors 1..3 */
		uint32_t mlen = vayu_usbnet_mux_string_desc(index, NULL, out, USB_EP0_DATA_MAX);
		if (mlen != 0) {
			return mlen;
		}
	}
	text = (usbnet_ncm ? strings_ncm : strings)[index - 1];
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
	EP0_DATA_OUT_SENT,      /* a control write (NCM's): the host's data is the controller's to receive */
	EP0_STATUS_IN3,         /* ... then the status, an IN, three-stage: waiting for XferNotReady(STATUS) */
};

static uint32_t ep0_state;
static uint32_t ep0_length;             /* bytes the data stage carries */
static uint32_t ep0_wlength;            /* the request's wLength */
static uint32_t ep0_alt;                /* interface 1's alternate setting */
/* f16: forward declarations for usbnet_resetfix=1 helpers */
static bool usbnet_resetfix;
static bool usbnet_suspended;           /* the bus is suspended: no transfer, no kick */
static uint32_t usbnet_ep0_lost;        /* passes the SETUP TRB has been the host's with no event */
static void usbnet_ep_halt(unsigned int phys, bool halt);
static void usbnet_data_abandon(void);
static bool usbnet_setup_armed(void);

static bool ep0_configured;
static int ep0_active = -1;             /* the ep0 direction with a transfer under way (phys), or -1 */
static uint32_t ep0_rsc;
static bool ep0_status_wanted;          /* the data stage ended before its status stage was armed */
static bool usbnet_configured_ok;       /* the last endpoint setup really brought the rings up */
static bool usbnet_config_pending;      /* ... and it did not: usbnet_config_retry() tries again */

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
	/* f38: never ENDTRANSFER(rsc=0) under vayu_usb_stable */
	if (!vayu_usbnet_stable() || ep0_rsc != 0) {
		vayu_usbnet_ep_cmd((unsigned int)ep0_active, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(ep0_rsc), 0, 0, 0);
		delay(vayu_usbnet_stable() ? 1000 : 100);
	}                     /* (gadget.c:3247: the core needs a moment after CMDACT clears) */
	ep0_active = -1;
}

static void
ep0_restart(void)
{
	ep0_state = EP0_ARMED;
	ep0_active = -1;                /* (the SETUP TRB: a reset leaves it armed, ep0.c) */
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
	vayu_usbnet_clean(vayu_usbnet_dma_va(USB_DMA_EP0_DATA), len);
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

/*
 * The OUT data stage of a control write (NCM's SET_NTB_INPUT_SIZE, SET_MAX_DATAGRAM_SIZE): one
 * 64-byte packet's room, a multiple of the packet size as DWC3 wants for ep0 OUT (ep0.c bounces what
 * is not). What arrives are the host's numbers; ncm_control_data takes them after the completion.
 */
static void
ep0_data_out(void)
{
	vayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_DATA), 64,
	    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_DATA));
	if (ep0_start(USB_EP_EP0OUT) != 0) {
		printf("vayu-usbnet: ep0: the OUT data stage cannot be started\n");
		ep0_restart();
		return;
	}
	ep0_state = EP0_DATA_OUT_SENT;
}

static void
ep0_status_in(void)                     /* the status is an IN on ep0: two-stage, or three after OUT data */
{
	uint32_t kind = ep0_state == EP0_STATUS_IN3 ? USB_TRBCTL_CONTROL_STATUS3 : USB_TRBCTL_CONTROL_STATUS2;

	vayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 0,
	    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(kind));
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

/*
 * The numbers a control write carried (NCM 1.0, 6.2): SET_NTB_INPUT_SIZE is the block the host takes
 * from us, SET_MAX_DATAGRAM_SIZE the largest datagram it takes. Both are ours to respect -- a block
 * larger than the host's is not sent (usbnet_tx drops the frame), and neither is a datagram larger
 * than its limit -- and both are logged, since a host that asks for less than a full frame is the one
 * thing that would make en2 look broken from the other end.
 */
static void
ncm_control_data(uint8_t request, const uint8_t *data, uint32_t length)
{
	if (request == NCM_REQ_SET_NTB_INPUT_SIZE) {
		uint32_t size = length >= 4 ? ld32(data) : 0;

		if (size >= NCM_NTB_MIN && size <= NCM_NTB_MAX) {
			ncm_in_max = size;
			printf("vayu-usbnet: NCM: the host takes blocks of %u bytes\n", ncm_in_max);
		} else {
			printf("vayu-usbnet: NCM: blocks of %u bytes: kept at %u (a frame needs %u)\n",
			    size, ncm_in_max, NCM_NTB_MIN);
		}
		return;
	}
	if (request == NCM_REQ_SET_MAX_DATAGRAM) {
		uint32_t size = length >= 2 ? ld16(data) : 0;

		if (size >= ETHER_HDR_LEN && size <= ETHER_MAX_LEN - ETHER_CRC_LEN) {
			ncm_datagram_max = size;
			printf("vayu-usbnet: NCM: the host takes datagrams of %u bytes\n", ncm_datagram_max);
		} else {
			printf("vayu-usbnet: NCM: datagrams of %u bytes: kept at %u\n", size, ncm_datagram_max);
		}
	}
}

static void
usbnet_data_stop(void);
static bool usbnet_alt(uint32_t alt);
static bool usbnet_configured(void);
static void usbnet_link(bool up);

/* One SETUP has arrived and its eight bytes are in the buffer: answer it (ep0.c: dwc3_ep0_inspect_setup). */
static void
ep0_setup(void)
{
	struct usbnet_setup *setup = (struct usbnet_setup *)vayu_usbnet_dma_va(USB_DMA_EP0_SETUP);
	uint8_t type, request, answer[8];
	uint16_t value, index;
	uint32_t kind, number;

	vayu_usbnet_inval((vm_offset_t)setup, sizeof(*setup));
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
			uint8_t dev_buf[18]; /* N08_MAC13_USB_MUX */
			uint32_t dlen = vayu_usbnet_mux_device_desc(dev_buf, sizeof(dev_buf));
			if (dlen != 0) {
				ep0_data(dev_buf, dlen);
				return;
			}
			ep0_data(usbnet_ncm ? usbnet_device_ncm : usbnet_device,
			    usbnet_ncm ? sizeof(usbnet_device_ncm) : sizeof(usbnet_device));
			return;
		}
		if (kind == USB_DT_CONFIG) {
			const uint8_t *table = usbnet_ncm ? usbnet_config_ncm : usbnet_config;
			uint32_t size = usbnet_ncm ? sizeof(usbnet_config_ncm) : sizeof(usbnet_config);
			uint8_t *config = (uint8_t *)vayu_usbnet_dma_va(USB_DMA_EP0_DATA); /* N08_MAC13_USB_MUX */

			/* (the one field the table cannot carry: its own length) */
			memcpy(config, table, size);
			config[2] = (uint8_t)size;
			config[3] = (uint8_t)(size >> 8);
			if (vayu_usbnet_mux_fifo_ok()) {
				size = vayu_usbnet_mux_config(config, size, USB_EP0_DATA_MAX, USB_MAXPACKET);
			}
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
		if (value > 127) {
			ep0_stall();
			return;
		}
		if (ep0_configured && usbnet_resetfix) {
			/*
			 * usbnet_resetfix=1: a SET_ADDRESS on a configured device is a reset the driver did
			 * not see (the host re-enumerated us). Stalling it leaves the device configured over
			 * rings the core has already dropped; instead the data path is abandoned, the state
			 * is put back to unconfigured, and this SET_ADDRESS is answered -- the enumeration
			 * that follows is a fresh one.
			 */
			usbnet_data_abandon();
			if (vayu_usbnet_mux_wanted()) { /* F41_08_MAC13_MUX_SETADDR_RESET */
				vayu_usbnet_mux_reset();
			}
			ep0_configured = false;
			usbnet_configured_ok = false;
			usbnet_config_pending = false;
			ep0_alt = 0;
			printf("vayu-usbnet: SET_ADDRESS while configured: unseen reset, restarting\n");
		} else if (ep0_configured) {
			ep0_stall();
			return;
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
			ep0_configured = true;
			if (!usbnet_resetfix) {
				usbnet_configured_ok = usbnet_configured();
				if (!usbnet_configured_ok) {
					ep0_configured = false;
					ep0_stall();    /* (the host sees the failure: no configured link over dead endpoints) */
					return;
				}
				if (vayu_usbnet_mux_fifo_ok()) { /* N08_MAC13_USB_MUX */
				(void)vayu_usbnet_mux_configure(true, USB_MAXPACKET);
			}
			printf("vayu-usbnet: configured: the endpoints are on\n");
			} else {
				/*
				 * usbnet_resetfix=1: the configuration is answered whatever the endpoints did.
				 * A stalled SET_CONFIGURATION costs the host the whole configuration and it
				 * re-enumerates; a configuration whose endpoints are not up yet costs one
				 * retry -- usbnet_config_retry(), from the event loop, brings the rings up as
				 * soon as the core takes the endpoint commands.
				 */
				usbnet_configured_ok = usbnet_configured();
				usbnet_config_pending = !usbnet_configured_ok;
				if (usbnet_configured_ok && vayu_usbnet_mux_fifo_ok()) { /* F41_08_MAC13_MUX_RESETFIX_CFG */
					(void)vayu_usbnet_mux_configure(true, USB_MAXPACKET);
				}
				printf("vayu-usbnet: configuration 1: the endpoints %s\n",
				    usbnet_configured_ok ? "are on" : "pending retry from event loop");
			}
		} else if (value == 0) {
			usbnet_data_stop();
			(void)vayu_usbnet_mux_configure(false, USB_MAXPACKET); /* N08_MAC13_USB_MUX */
			ep0_configured = false;
			usbnet_configured_ok = false;
			usbnet_config_pending = false;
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
		} else if (index == 2 && value == 0 && vayu_usbnet_mux_wanted() && vayu_usbnet_mux_fifo_ok()) { /* N08_MAC13_USB_MUX */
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

	if (usbnet_ncm && type == 0xa1) {                       /* NCM's class requests in (NCM 1.0, 6.2) */
		uint8_t *data = (uint8_t *)vayu_usbnet_dma_va(USB_DMA_EP0_DATA);

		switch (request) {
		case NCM_REQ_GET_NTB_PARAMETERS:                /* 28 bytes */
			bzero(data, 28);
			st16(data + 0, 28);             /* wLength */
			st16(data + 2, 1);              /* bmNtbFormatsSupported: NTB-16 only */
			st32(data + 4, NCM_NTB_MAX);    /* dwNtbInMaxSize: ours to the host */
			st16(data + 8, 4);              /* wNdpInDivisor */
			st16(data + 10, 0);             /* wNdpInPayloadRemainder */
			st16(data + 12, 4);             /* wNdpInAlignment */
			st32(data + 16, NCM_NTB_MAX);   /* dwNtbOutMaxSize: the host's to us */
			st16(data + 20, 4);             /* wNdpOutDivisor */
			st16(data + 22, 0);             /* wNdpOutPayloadRemainder */
			st16(data + 24, 4);             /* wNdpOutAlignment */
			st16(data + 26, 0);             /* wNtbOutMaxDatagrams: no limit */
			ep0_data(NULL, 28);
			return;
		case NCM_REQ_GET_NTB_FORMAT:                    /* 0, NTB-16 */
		case NCM_REQ_GET_CRC_MODE:                      /* 0, none */
			st16(data, 0);
			ep0_data(NULL, 2);
			return;
		case NCM_REQ_GET_NTB_INPUT_SIZE:
			st32(data, ncm_in_max);
			ep0_data(NULL, 4);
			return;
		case NCM_REQ_GET_MAX_DATAGRAM:
			st16(data, ncm_datagram_max);
			ep0_data(NULL, 2);
			return;
		default:
			break;
		}
	}

	if (usbnet_ncm && type == 0x21 && request != NCM_REQ_SET_PACKET_FILTER) {    /* NCM's class requests out */
		switch (request) {
		case NCM_REQ_SET_NTB_FORMAT:            /* only NTB-16 is offered (bmNtbFormatsSupported) */
			if (value != 0) {
				break;
			}
			/* FALLTHROUGH */
		case NCM_REQ_SET_CRC_MODE:              /* frames with a CRC are taken either way */
			if (ep0_wlength == 0) {
				ep0_status_only();
				return;
			}
			break;
		case NCM_REQ_SET_MULTICAST_FILTERS:     /* drain any filter list; every frame comes in anyway */
		case NCM_REQ_SET_NTB_INPUT_SIZE:        /* 4 bytes (or 8 with max datagrams) */
		case NCM_REQ_SET_MAX_DATAGRAM:          /* 2 bytes */
			if (ep0_wlength != 0 && ep0_wlength <= 64) {
				ncm_out_request = request;
				ep0_data_out();
				return;
			}
			if (ep0_wlength == 0) {
				ep0_status_only();
				return;
			}
			break;
		default:
			break;
		}
	}

	{ /* N08_MAC13_USB_MUX: Apple vendor EP0 bRequest=0x52 (kVendorRequestSelectExtendedFunction) */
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

			if (usbnet_resetfix) {
				/*
				 * usbnet_resetfix=1: a host's CLEAR_FEATURE(ENDPOINT_HALT) on a bulk endpoint is
				 * a recoverable stall. The endpoint is ended, its transfer resource kept, and the
				 * ring is started again from the oldest TRB -- a bare CLEARSTALL leaves the ring
				 * stopped and the host waiting for frames that never come.
				 */
				usbnet_ep_halt(phys, request == 3);
			} else {
				vayu_usbnet_ep_cmd(phys, request == 1 ? USB_DEPCMD_CLEARSTALL : USB_DEPCMD_SETSTALL, 0, 0, 0);
			}
		}
		ep0_status_only();
		return;
	}

	/* (a data stage out of the host: NCM's, the numbers below "the class requests out") */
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
		if (ep0_state == EP0_DATA_OUT_SENT) {
			/* (the data of a control write: the host's numbers, now in the buffer) */
			uint8_t *data = (uint8_t *)vayu_usbnet_dma_va(USB_DMA_EP0_DATA);
			uint32_t length = ep0_wlength > 64 ? 64 : ep0_wlength;

			vayu_usbnet_inval((vm_offset_t)data, length);
			ncm_control_data(ncm_out_request, data, length);
			ep0_state = EP0_STATUS_IN3;     /* (the status of a control write is an IN) */
			if (ep0_status_wanted) {
				ep0_status_wanted = false;
				ep0_status_in();
			}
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
		if (ep0_status_wanted) {
			ep0_status_wanted = false;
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
		return;                 /* DATA: already started with the request (ep0_data, ep0_data_out) */
	}
	if (!usbnet_resetfix) {
		if (phys == USB_EP_EP0IN && (status & 3) == 2 && (ep0_state == EP0_STATUS_IN || ep0_state == EP0_STATUS_IN3)) {
			ep0_status_in();
			return;
		}
		if (phys == USB_EP_EP0OUT && (status & 3) == 2 && ep0_state == EP0_STATUS_OUT) {
			ep0_status_out();
			return;
		}
		printf("vayu-usbnet: ep0: not ready %u in state %u\n", status, ep0_state);
		return;
	}
	/*
	 * usbnet_resetfix=1: the stage the core is waiting for can be started now, whichever stage that
	 * is -- and when the data stage has already ended, the status stage is deferred to
	 * ep0_status_wanted rather than armed under a transfer the core is still finishing.
	 */
	if ((status & 3) != 2) {
		printf("vayu-usbnet: ep0: not ready %u in state %u\n", status, ep0_state);
		return;
	}
	if (phys == USB_EP_EP0IN) {
		if (ep0_state == EP0_STATUS_IN || ep0_state == EP0_STATUS_IN3) {
			ep0_status_in();
			return;
		}
		if (ep0_state == EP0_DATA_OUT_SENT) {
			ep0_status_wanted = true;
			return;
		}
	} else if (phys == USB_EP_EP0OUT) {
		if (ep0_state == EP0_STATUS_OUT) {
			ep0_status_out();
			return;
		}
		if (ep0_state == EP0_DATA_SENT) {
			ep0_status_wanted = true;
			return;
		}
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
static const uint8_t usbnet_address[ETHER_ADDR_LEN] = { 0x02, 0xa0, 0xb0, 0xc0, 0xd0, 0x02 };

static struct {
	uint64_t rx_frames, rx_bytes, tx_frames, tx_bytes, drops;
} usbnet_count;

static void
out_refill(uint32_t slot)
{
	vayu_usbnet_trb(USB_DMA_OUT_TRB + USB_TRB_STRIDE * slot,
	    vayu_usbnet_dma_pa(USB_DMA_OUT_DATA + USB_FRAME_MAX * slot), USB_FRAME_MAX,
	    USB_TRB_HWO | USB_TRB_IOC | USB_TRB_CSP | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
}

static void
usbnet_input(const uint8_t *frame, size_t length);

/*
 * One NTB-16 from the host: every frame its tables list (NCM 1.0, 3.3). Whatever does not add up --
 * a signature, an index past the block -- ends the block there; the frames before it have gone up.
 * A table with a CRC (signature "NCM1") has its four bytes taken off each frame's length.
 */
static void
ncm_input(const uint8_t *block, uint32_t length)
{
	uint32_t ndp, guard, block_len;

	if (length < 12 || ld32(block) != NCM_NTH16_SIG || ld16(block + 4) != 12) {
		ncm_count.bad++;
		usbnet_count.drops++;
		return;
	}
	block_len = ld16(block + 8);            /* wBlockLength */
	if (block_len != 0) {
		if (block_len > length) {
			ncm_count.bad++;
			usbnet_count.drops++;
			return;
		}
		length = block_len;
	}
	ncm_count.blocks_in++;
	ndp = ld16(block + 10);
	for (guard = 0; ndp != 0 && guard < 16; guard++) {
		uint32_t signature, ndp_len, end, entry;

		if ((ndp & 3) != 0 || ndp + 16 > length) {
			break;
		}
		signature = ld32(block + ndp);
		if (signature != NCM_NDP16_SIG && signature != NCM_NDP16_SIG_CRC) {
			break;
		}
		ndp_len = ld16(block + ndp + 4);
		if (ndp_len < 16) {
			break;
		}
		end = ndp + ndp_len;
		if (end > length) {
			end = length;
		}
		for (entry = ndp + 8; entry + 4 <= end; entry += 4) {
			uint32_t index = ld16(block + entry), size = ld16(block + entry + 2);

			if (index == 0 || size == 0) {
				break;          /* (the table's terminator) */
			}
			if (signature == NCM_NDP16_SIG_CRC) {
				size = size > 4 ? size - 4 : 0;
			}
			if (size == 0 || index + size > length) {
				ncm_count.bad++;
				usbnet_count.drops++;
				break;
			}
			usbnet_input(block + index, size);
		}
		ndp = ld16(block + ndp + 6);    /* wNextNdpIndex */
	}
}

/* The frames the controller has finished with, oldest first: hand them up and refill their TRBs. */
static void
out_drain(void)
{
	uint32_t refilled = 0;

	if (!out_running) {
		return;                         /* (an event queued before the ring was stopped) */
	}
	for (uint32_t n = 0; n < USB_TRB_DATA; n++) {
		struct vayu_usbnet_trb *trb =
		    (struct vayu_usbnet_trb *)vayu_usbnet_dma_va(USB_DMA_OUT_TRB + USB_TRB_STRIDE * out_next);
		uint32_t size, length;

		vayu_usbnet_inval((vm_offset_t)trb, sizeof(*trb));
		if ((trb->ctrl & USB_TRB_HWO) != 0) {
			break;                          /* (and everything after it: in order) */
		}
		__asm__ volatile ("dmb oshld" ::: "memory");    /* (the size the controller wrote with HWO) */
		size = trb->size & 0xffffff;
		length = size > USB_FRAME_MAX ? 0 : USB_FRAME_MAX - size;
		if (length != 0) {
			vayu_usbnet_inval(vayu_usbnet_dma_va(USB_DMA_OUT_DATA + USB_FRAME_MAX * out_next), length);
			if (usbnet_ncm) {
				ncm_input((const uint8_t *)vayu_usbnet_dma_va(USB_DMA_OUT_DATA + USB_FRAME_MAX * out_next),
				    length);
			} else {
				usbnet_input((const uint8_t *)vayu_usbnet_dma_va(USB_DMA_OUT_DATA + USB_FRAME_MAX * out_next),
				    length);
			}
		}
		out_refill(out_next);
		refilled++;
		if (++out_next == USB_TRB_DATA) {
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
	uint64_t trb = vayu_usbnet_dma_pa(USB_DMA_OUT_TRB + USB_TRB_STRIDE * out_next);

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
	for (uint32_t slot = 0; slot < USB_TRB_DATA; slot++) {
		out_refill(slot);
	}
	/* the link TRB, whose HWO is never cleared (gadget.c:818) */
	vayu_usbnet_trb(USB_DMA_OUT_TRB + USB_TRB_STRIDE * USB_TRB_DATA, vayu_usbnet_dma_pa(USB_DMA_OUT_TRB), 0,
	    USB_TRB_HWO | USB_TRB_TYPE(USB_TRBCTL_LINK));
	out_next = 0;
	usbnet_out_kick();
}

/* Start at the oldest armed TRB: the controller walks on from there by itself (gadget.c:1415). */
static void
usbnet_in_kick(void)
{
	uint64_t trb = vayu_usbnet_dma_pa(USB_DMA_IN_TRB + USB_TRB_STRIDE * in_head);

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
	vayu_usbnet_clean((vm_offset_t)data, length);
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
	for (uint32_t slot = 0; slot < USB_TRB_DATA; slot++) {
		vayu_usbnet_trb(USB_DMA_IN_TRB + USB_TRB_STRIDE * slot, 0, 0, 0);
	}
	vayu_usbnet_trb(USB_DMA_IN_TRB + USB_TRB_STRIDE * USB_TRB_DATA, vayu_usbnet_dma_pa(USB_DMA_IN_TRB), 0,
	    USB_TRB_HWO | USB_TRB_TYPE(USB_TRBCTL_LINK));
	in_head = in_tail = in_used = 0;
}

/* The TRBs the controller has given back, oldest first (called with usbnet_lock held). */
static void
in_reclaim(void)
{
	while (in_used != 0) {
		struct vayu_usbnet_trb *trb =
		    (struct vayu_usbnet_trb *)vayu_usbnet_dma_va(USB_DMA_IN_TRB + USB_TRB_STRIDE * in_head);

		vayu_usbnet_inval((vm_offset_t)trb, sizeof(*trb));
		if ((trb->ctrl & USB_TRB_HWO) != 0) {
			break;
		}
		in_used--;
		in_head = (in_head + 1) % USB_TRB_DATA;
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
	if (in_running) {
		/* (gadget.c:3240: ENDTRANSFER with FORCERM, then the core's moment, gadget.c:3247) */
		vayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(in_rsc), 0, 0, 0);
		delay(100);
	}
	in_rsc = 0;
	in_fill();
	in_running = false;
	lck_mtx_unlock(&usbnet_lock);
	if (out_running) {
		vayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(out_rsc), 0, 0, 0);
		delay(100);
	}
	out_rsc = 0;
	out_running = false;
	out_next = 0;
	if (notify_phase != 0) {
		/* (a notification the host never read keeps its transfer: end it, or the next cannot start) */
		vayu_usbnet_ep_cmd(USB_EP_NOTIFY, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(notify_rsc), 0, 0, 0);
		delay(100);
	}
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
	if (usbnet_ncm) {
		ncm_sequence = 0;       /* CDC NCM 1.0 §3.2.1: reset wSequence on data alt-setting 1 */
	}
	in_fill();
	in_running = false;
	in_rsc = 0;
	data_up = true;
	lck_mtx_unlock(&usbnet_lock);
	usbnet_link(true);
	notify_send(1);
	return true;
}

/* ---- usbnet_resetfix=1: the endpoints and ep0 brought back without the host's help --------------- */

/*
 * Boot-arg usbnet_resetfix=1 (default 0: every path below is off and this driver is exactly as it
 * was): the recovery of an endpoint or of ep0 that the host's own traffic asks for, without a bus
 * reset. Four pieces, one mechanism (see the top of this file):
 *
 *   usbnet_ep_reinit()    the transfer resource of one bulk or notify endpoint, configured again
 *   usbnet_ep_halt()      CLEAR_FEATURE(ENDPOINT_HALT): the endpoint ended, kept, and its ring started
 *   usbnet_ep0_watch()    ep0's SETUP TRB re-armed when the core took it with no event, and a stuck
 *                         stage ended
 *   usbnet_config_retry() a SET_CONFIGURATION whose endpoint setup failed, tried again per pass
 *
 * The i16 branch ships this on by default (`static bool usbnet_resetfix = true`); on mac-f12 it is 0
 * until a run asks for it.
 */

static int
usbnet_ep_reinit(unsigned int phys)
{
	switch (phys) {
	case USB_EP_NOTIFY:
		return vayu_usbnet_ep_config(USB_EP_NOTIFY, USB_DEPCFG_TYPE_INTR, USB_MAXPACKET_NOTIFY, 1, 9, false, 0);
	case USB_EP_OUT:
		return vayu_usbnet_ep_config(USB_EP_OUT, USB_DEPCFG_TYPE_BULK, usbnet_maxpacket, 0, 0, true, 0);
	case USB_EP_IN:
		return vayu_usbnet_ep_config(USB_EP_IN, USB_DEPCFG_TYPE_BULK, usbnet_maxpacket, USB_EP_NUMBER_IN, 0, true, 0);
	default:
		return -1;
	}
}

/*
 * One bulk or notify endpoint back from a stall. The transfer that was running is ended with
 * FORCERM (its completion is then the core's, and the event that follows is drained), the ring's
 * bookkeeping is dropped, the stall is cleared, the transfer resource is configured again (a
 * CLEARSTALL alone does not give it back) and the ring is started from its oldest TRB.
 */
static void
usbnet_ep_halt(unsigned int phys, bool halt)
{
	bool handled = false;

	if (phys == USB_EP_IN) {
		if (in_running) {
			vayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
			    USB_DEPCMD_PARAM(in_rsc), 0, 0, 0);
			delay(100);
		}
		lck_mtx_lock(&usbnet_lock);
		in_running = false;
		in_rsc = 0;
		if (!halt) in_fill();
		lck_mtx_unlock(&usbnet_lock);
		handled = true;
	} else if (phys == USB_EP_OUT) {
		if (out_running) {
			vayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
			    USB_DEPCMD_PARAM(out_rsc), 0, 0, 0);
			delay(100);
		}
		out_running = false;
		out_rsc = 0;
		out_next = 0;
		handled = true;
	} else if (phys == USB_EP_NOTIFY) {
		if (notify_phase != 0) {
			vayu_usbnet_ep_cmd(USB_EP_NOTIFY, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
			    USB_DEPCMD_PARAM(notify_rsc), 0, 0, 0);
			delay(100);
		}
		notify_phase = 0;
		handled = true;
	}
	if (!handled) return;
	vayu_usbnet_ep_cmd(phys, halt ? USB_DEPCMD_SETSTALL : USB_DEPCMD_CLEARSTALL, 0, 0, 0);
	if (halt) return;
	(void)usbnet_ep_reinit(phys);
	if (phys == USB_EP_OUT && data_up) {
		usbnet_out_fill();
	} else if (phys == USB_EP_IN && data_up) {
		lck_mtx_lock(&usbnet_lock);
		if (in_used != 0) usbnet_in_kick();
		lck_mtx_unlock(&usbnet_lock);
	}
}

/*
 * A SET_CONFIGURATION whose endpoint setup did not take. The core refuses a bulk endpoint command
 * while it is still settling from the control transfer that asked for it, so the retry is per pass of
 * the event loop (vayu_usbnet.c, event_loop) and not a spin.
 */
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
	usbnet_configured_ok = true;
	if (vayu_usbnet_mux_fifo_ok()) { /* F41_08_MAC13_MUX_CONFIG_RETRY */
		(void)vayu_usbnet_mux_configure(true, USB_MAXPACKET);
	}
	printf("vayu-usbnet: the endpoints are on (retried)\n");
	if (ep0_configured && ep0_alt == 1 && usbnet_ifp != NULL && !data_up) {
		usbnet_data_rings();
	}
}

#define EP0_REARM_PASSES        8       /* passes of the event loop before an unclaimed SETUP TRB is re-armed */
#define EP0_STUCK_PASSES        2000    /* ... and before a control stage that never ends is torn down */
static uint32_t usbnet_ep0_stuck;

/*
 * ep0, once a pass. Two independent things:
 *   - the armed SETUP TRB is the host's cue to send a request; one the core took with no event after it
 *     leaves the control endpoint deaf until the next bus reset. Eight passes, not one: the core's
 *     event for a TRB it just took arrives well inside them, and an arm in that window would be a
 *     second STARTTRANSFER for a request already under way.
 *   - a stage that has not moved for 2000 passes (some 2 s at vayu_usb_idle_ms=5) is ended and
 *     re-armed, which is the only way out of a control transfer whose event was lost.
 */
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
		ep0_configured = false;
		return false;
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
 * on the bus. Off, every path below is the one it was: usbnet_data_abandon() is usbnet_data_stop().
 *
 * A disconnect and a suspend drop the rings' local state instead of ending their transfers with
 * commands: the endpoints' contexts went with the connection (the next SET_CONFIGURATION INITs them
 * again), so an ENDTRANSFER there spends 10 ms of the next enumeration on an answer the core does not
 * give. A resume -- which the host does not follow with a SET_CONFIGURATION, its configuration
 * standing -- starts both rings and the notifications again through usbnet_data_rings(), the last
 * three steps of alternate setting 1; the endpoints themselves are left alone (usbnet_data_rewind).
 *
 * Every pass of the event loop also starts what should be running and is not: a transfer the core
 * dropped at a suspend it did not report, or one whose STARTTRANSFER failed. At most once a second
 * (usbnet_backoff): what failed fails again, and a command against a suspended core costs the loop
 * 10 ms of its own time.
 */
static bool usbnet_recover;             /* vayu_usb_recover=1 */
static uint32_t usbnet_backoff;         /* event-loop passes until the next attempt */

static struct {
	uint64_t rewinds, suspends;
} usbnet_recovery;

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
	if (!usbnet_recover || usbnet_suspended || usbnet_ifp == NULL || !ep0_configured || ep0_alt != 1) {
		return false;                   /* (no data setting to restart: the next SET_CONFIGURATION has one) */
	}
	usbnet_recovery.rewinds++;
	return usbnet_data_rings();
}

/* The SETUP TRB still the controller's (HWO set): ep0.c's one armed TRB, waited on by the host. */
static bool
usbnet_setup_armed(void)
{
	struct vayu_usbnet_trb *trb = (struct vayu_usbnet_trb *)vayu_usbnet_dma_va(USB_DMA_EP0_TRB);

	vayu_usbnet_inval((vm_offset_t)trb, sizeof(*trb));
	return (trb->ctrl & USB_TRB_HWO) != 0;
}

/*
 * One frame into the IN ring (called with usbnet_lock held): the zero-length TRB first, then the
 * frame's with HWO last, so the controller never meets half of a chain; then STARTTRANSFER if no
 * transfer runs yet, else the no-response UPDATETRANSFER (gadget.c:1415).
 *
 * With NCM the TRB carries a whole block: the header and the table of its one frame in front of the
 * frame itself, which sits at NCM_TX_HDR (the order sweet_usb sends them). A block whose length
 * would be a multiple of 512 bytes wants a zero-length packet after it as a frame does; a pad byte
 * inside the block, which wBlockLength counts, ends it as well and keeps the block one TRB.
 */
static bool
usbnet_tx(mbuf_t packet, uint32_t length)
{
	uint32_t slot = in_tail, next = (in_tail + 1) % USB_TRB_DATA;
	uint32_t header = usbnet_ncm ? NCM_TX_HDR : 0;
	bool pad = usbnet_ncm && ((header + length) % usbnet_maxpacket) == 0;
	bool zlp = !usbnet_ncm && (length % usbnet_maxpacket) == 0;
	uint8_t *buffer;

	if (!data_up) {
		return false;                   /* (stopped between the caller's look and the lock) */
	}
	in_reclaim();
	if (in_used + (zlp ? 2 : 1) > USB_TRB_DATA - 1) {
		return false;                   /* (the ring is full: the frame is dropped) */
	}
	if (header + length > USB_FRAME_MAX || (pad && header + length >= USB_FRAME_MAX)) {
		return false;                   /* (more than the ring's slot, or the pad has no room) */
	}
	if (usbnet_ncm && (header + length + (pad ? 1 : 0) > ncm_in_max || length > ncm_datagram_max)) {
		return false;                   /* (more than the host takes: a block or a datagram) */
	}
	buffer = (uint8_t *)vayu_usbnet_dma_va(USB_DMA_IN_DATA + USB_FRAME_MAX * slot);
	if (mbuf_copydata(packet, 0, length, buffer + header) != 0) {
		return false;
	}
	if (usbnet_ncm) {
		uint32_t frame = length;

		if (pad) {
			buffer[header + frame] = 0;
		}
		length = header + frame + (pad ? 1 : 0);
		st32(buffer + 0, NCM_NTH16_SIG);
		st16(buffer + 4, 12);                   /* wHeaderLength */
		st16(buffer + 6, ncm_sequence++);       /* wSequence */
		st16(buffer + 8, length);               /* wBlockLength */
		st16(buffer + 10, 12);                  /* wNdpIndex */
		st32(buffer + 12, NCM_NDP16_SIG);
		st16(buffer + 16, 16);                  /* wLength: the header, one entry, the terminator */
		st16(buffer + 18, 0);                   /* wNextNdpIndex: this is the only table */
		st16(buffer + 20, NCM_TX_HDR);          /* the frame: index, length */
		st16(buffer + 22, frame);
		st16(buffer + 24, 0);                   /* the table's end */
		st16(buffer + 26, 0);
		ncm_count.blocks_out++;
	}
	if (zlp) {
		vayu_usbnet_trb(USB_DMA_IN_TRB + USB_TRB_STRIDE * next,
		    vayu_usbnet_dma_pa(USB_DMA_IN_DATA + USB_FRAME_MAX * next), 0,
		    USB_TRB_HWO | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
		vayu_usbnet_trb(USB_DMA_IN_TRB + USB_TRB_STRIDE * slot,
		    vayu_usbnet_dma_pa(USB_DMA_IN_DATA + USB_FRAME_MAX * slot), length,
		    USB_TRB_HWO | USB_TRB_CHN | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
		in_tail = (next + 1) % USB_TRB_DATA;
		in_used += 2;
	} else {
		vayu_usbnet_trb(USB_DMA_IN_TRB + USB_TRB_STRIDE * slot,
		    vayu_usbnet_dma_pa(USB_DMA_IN_DATA + USB_FRAME_MAX * slot), length,
		    USB_TRB_HWO | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
		in_tail = next;
		in_used += 1;
	}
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

	if (link_up && data_up && length != 0 && length <= USB_FRAME_MAX) {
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

	/* F46_14_EN2_ISOLATE: opt-in vayu_en2_isolate=1 (default 0) skips default route via 10.11.0.1 */
	{
		uint32_t en2_isolate = 0;

		(void)PE_parse_boot_argn("vayu_en2_isolate", &en2_isolate, sizeof(en2_isolate));
		if (en2_isolate == 0) {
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
 *   bcb        misc's command as the flash holds it (bcb_reboot=1)
 *   recovery   misc's command set to "boot-recovery" (bcb_reboot=1: hakios.ufs.c, the loader 2.6 writes it and
 *              reads it back), then the orderly end of the run; the loader restarts the phone and ABL starts the
 *              recovery. Not written: nothing else is done.
 *   reboot     the orderly end of the run alone: the phone starts again as it would
 *
 * The end of the run is the loader's way, "xl stop" (loader_return.c loader_live_stop_set): the filesystems
 * synced first, then var_store's save, the GPU, Wi-Fi and the DSP stopped. iOS's own shutdown (reboot_kernel) is
 * not taken: from a kernel thread it hung after unmounting /dev on vayu-dev (its run 020558).
 */
#define USBNET_CMD_PORT         5141

extern int hakios_ufs_bcb_get(char *out, size_t size);
extern int hakios_ufs_bcb_set(bool recovery);
/* F42_08_MAC13_STATUS_EXTERNS: opt-in read-only diagnostics for TCP 5141 status */
extern void vayu_vfs_union_stats(uint64_t *clears, uint64_t *traversals, int *enabled) __attribute__((weak));
extern uint64_t vayu_vfs_union_bulk_count(void) __attribute__((weak)); /* F42_10_MAC13_STATUS_BULK_EXTERN */
extern void vayu_gpu_diag_counts(uint32_t *done, uint32_t *total, uint64_t *frames) __attribute__((weak));
extern void loader_live_stop_set(void);
extern int sync_internal(void);
extern void IOSleep(unsigned int milliseconds);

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
	printf("vayu-usbnet: the command port is TCP %u on en2 (ping, bcb, recovery, reboot)\n", USBNET_CMD_PORT);
	for (;;) {
		struct timeval patience = { .tv_sec = 10, .tv_usec = 0 };
		char line[64], reply[256]; /* F42_08_MAC13_CMD_STATUS: room for status line */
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
			char now[40];
			int error = hakios_ufs_bcb_get(now, sizeof(now));

			if (error == 0) {
				snprintf(reply, sizeof(reply), "bcb: \"%s\"\n", now);
			} else {
				snprintf(reply, sizeof(reply), "bcb: not read (%d; bcb_reboot=1?)\n", error);
			}
		} else if (strcmp(line, "recovery") == 0) {
			int error = hakios_ufs_bcb_set(true);

			if (error == 0) {
				strlcpy(reply, "recovery: misc says boot-recovery (read back); the run ends, the phone restarts\n",
				    sizeof(reply));
				end = true;
			} else {
				snprintf(reply, sizeof(reply), "recovery: misc NOT written (%d; bcb_reboot=1?): nothing done\n", error);
			}
		} else if (strcmp(line, "status") == 0) { /* F42_08_MAC13_CMD_STATUS_HANDLER + F42_10_MAC13_STATUS_BULK_FIELD */
			uint64_t u_clr = 0, u_trav = 0, u_bulk = 0, fb_frames = 0;
			uint32_t g_done = 0, g_tot = 0;
			int u_en = 0;
			if (vayu_vfs_union_stats != NULL) {
				vayu_vfs_union_stats(&u_clr, &u_trav, &u_en);
			}
			if (vayu_vfs_union_bulk_count != NULL) {
				u_bulk = vayu_vfs_union_bulk_count();
			}
			if (vayu_gpu_diag_counts != NULL) {
				vayu_gpu_diag_counts(&g_done, &g_tot, &fb_frames);
			}
			snprintf(reply, sizeof(reply),
			    "status: union_fix=%d clr=%llu trav=%llu bulk=%llu gpu=%u/%u frames=%llu mux=%d vid=%04x fifo=%d\n",
			    u_en, (unsigned long long)u_clr, (unsigned long long)u_trav, (unsigned long long)u_bulk,
			    g_done, g_tot, (unsigned long long)fb_frames,
			    vayu_usbnet_mux_wanted() ? 1 : 0,
			    vayu_usbnet_apple_vid_wanted() ? 0x05acu : 0x18d1u,
			    vayu_usbnet_mux_fifo_ok() ? 1 : 0);
		} else if (strcmp(line, "reboot") == 0) {
			strlcpy(reply, "reboot: the run ends, the phone restarts\n", sizeof(reply));
			end = true;
		} else {
			strlcpy(reply, "? (ping, bcb, recovery, reboot)\n", sizeof(reply));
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

extern uint32_t loader_log_copy(uint64_t *pos, char *out, uint32_t max);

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

/* ---- what the controller's side calls -------------------------------------------------------- */

void
vayu_usbnet_ecm_init(void)
{
	uint32_t manual = 0, ncm = 0, recover = 0, resetfix = 0;

	/*
	 * vayu_usb_ncm=1 (default 0): CDC-NCM instead of CDC-ECM (the top of the file). Read before the
	 * level: level 2 enumerates the descriptors without an interface, and the host must meet the same
	 * function at both levels.
	 */
	if (PE_parse_boot_argn("vayu_usb_ncm", &ncm, sizeof(ncm)) && ncm == 1) {
		usbnet_ncm = true;
	}
	/* vayu_usb_recover=1 (default 0): the rings and ep0 brought back after a reconnect, a suspend. */
	if (PE_parse_boot_argn("vayu_usb_recover", &recover, sizeof(recover)) && recover == 1) {
		usbnet_recover = true;
	}
	/* usbnet_resetfix=1 (default 0): the endpoint, ep0 and configuration recovery above. */
	if (PE_parse_boot_argn("usbnet_resetfix", &resetfix, sizeof(resetfix)) && resetfix != 0) {
		usbnet_resetfix = true;
	}
	if (usbnet_ncm || usbnet_recover || usbnet_resetfix) {
		printf("vayu-usbnet: %s, recovery %s, resetfix %s\n",
		    usbnet_ncm ? "CDC-NCM (vayu_usb_ncm=1)" : "CDC-ECM",
		    usbnet_recover ? "on (vayu_usb_recover=1)" : "off (vayu_usb_recover=0)",
		    usbnet_resetfix ? "on (usbnet_resetfix=1)" : "off (usbnet_resetfix=0)");
	}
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
	} else {
		HakiosEthernetStart("en2", usbnet_address);
		printf("vayu-usbnet: en2 left to configd (DHCP); usbnet_static=1 would set it here\n");
	}
	usbnet_cmd_start();
	usbnet_log_start();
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

static void
ncm_state_reset(void)
{
	if (!usbnet_ncm) {
		return;
	}
	ncm_in_max = NCM_NTB_MAX;
	ncm_datagram_max = ETHER_MAX_LEN - ETHER_CRC_LEN;
	ncm_sequence = 0;
	ncm_out_request = 0;
}

void
vayu_usbnet_ecm_reset(void)
{
	usbnet_data_abandon();
	ncm_state_reset();
	ep0_configured = false;
	usbnet_configured_ok = false;
	ep0_alt = 0;
	usbnet_suspended = false;       /* (a reset is the bus's own: whatever it suspended for is gone) */
	usbnet_backoff = 0;
	/* (a halt the host set does not outlive the reset: gadget.c dwc3_clear_stall_all_ep) */
	vayu_usbnet_ep_cmd(USB_EP_NOTIFY, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
	vayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
	vayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
	if (vayu_usbnet_mux_wanted()) { /* N08_MAC13_USB_MUX: reset */
		vayu_usbnet_ep_cmd(USB_EP_MUX_OUT, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
		vayu_usbnet_ep_cmd(USB_EP_MUX_IN, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
		vayu_usbnet_mux_reset();
	}
	/* (an armed SETUP TRB lives through a bus reset, which is what ep0.c assumes; a request that was
	 * under way is ended first, gadget.c:3360 dwc3_ep0_end_control_data) */
	if (ep0_state != EP0_ARMED) {
		ep0_end();
		vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_SETSTALL, 0, 0, 0);
		ep0_restart();
	}
}

void
vayu_usbnet_ecm_quiesce_soft(void)
{
	usbnet_data_stop();
	if (vayu_usbnet_mux_wanted()) { /* F42_08_MAC13_QUIESCE_MUX_RESET: matches i16-f12:2528 */
		vayu_usbnet_mux_reset();
	}
	ep0_end();
	ncm_state_reset();
	ep0_configured = false;
	usbnet_configured_ok = false;
	ep0_alt = 0;
	usbnet_suspended = false;
	usbnet_backoff = 0;
	ep0_length = 0;
	ep0_wlength = 0;
	ep0_state = EP0_ARMED;
	ep0_active = -1;
}

void
vayu_usbnet_ecm_disconnect(void)
{
	if (vayu_usbnet_stable()) {
		usbnet_data_stop();
	} else {
		usbnet_data_abandon();
	}
	if (vayu_usbnet_mux_wanted()) { /* N08_MAC13_USB_MUX: disconnect */
		if (!usbnet_recover) {
			vayu_usbnet_ep_cmd(USB_EP_MUX_OUT, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
			vayu_usbnet_ep_cmd(USB_EP_MUX_IN, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
		}
		vayu_usbnet_mux_reset();
	}
	ncm_state_reset();
	ep0_configured = false;
	usbnet_configured_ok = false;
	ep0_alt = 0;
	usbnet_suspended = false;
	usbnet_backoff = 0;
	if (ep0_state != EP0_ARMED) {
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
	if (!usbnet_recover) {
		return;
	}
	if (state == USB_LINK_SUSPEND) {
		if (usbnet_suspended) {
			return;
		}
		usbnet_suspended = true;
		usbnet_recovery.suspends++;
		usbnet_data_abandon();  /* (no endpoint command: the core's clocks are gone with the bus) */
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

	/*
	 * usbnet_resetfix=1: these two run whether or not vayu_usb_recover=1 is on, and before the
	 * recover check -- a control endpoint that lost an event and a configuration whose endpoints
	 * never came up are exactly the states vayu_usb_recover's own tests cannot see.
	 */
	if (usbnet_resetfix) {
		usbnet_ep0_watch();
		usbnet_config_retry();
	}
	if (!usbnet_recover || usbnet_suspended) {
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
	/*
	 * The armed SETUP TRB is the host's cue to send a request; one the host took with no event after
	 * it leaves the control endpoint deaf until the next bus reset (ep0.c re-arms on that alone). Eight
	 * passes, not one: the controller's event for a TRB it just took arrives well inside them, and an
	 * arm in that window would be a second STARTTRANSFER for a request already under way.
	 */
	if (ep0_state == EP0_ARMED && !usbnet_setup_armed()) {
		if (++usbnet_ep0_lost >= 8) {
			usbnet_ep0_lost = 0;
			printf("vayu-usbnet: ep0: the SETUP TRB was taken and no event came: armed again\n");
			vayu_usbnet_setup_arm();
		}
	} else {
		usbnet_ep0_lost = 0;
	}
	if (failed) {
		usbnet_backoff = 1000;  /* (a second: what failed fails again, at 10 ms a command) */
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
		if (!usbnet_resetfix) {
			if (event == USB_DEPEVT_XFERNOTREADY && !out_running && data_up) {
				usbnet_out_kick();      /* (no transfer runs: start one at the oldest TRB, gadget.c:3098) */
			}
			break;
		}
		/*
		 * usbnet_resetfix=1: an XFERNOTREADY whose status says the endpoint is not started
		 * (DEPEVT_STATUS bit 3 clear) is the core having given the transfer up -- the ring's
		 * bookkeeping is dropped and the ring started again. A transfer that is still running gets
		 * UPDATETRANSFER, which is the DWC3's own way to re-point it at a refilled TRB.
		 */
		if (event == USB_DEPEVT_XFERNOTREADY && (status & 8) == 0) {
			out_running = false;
			out_rsc = 0;
		}
		if (!out_running && data_up) {
			usbnet_out_kick();
		} else if (event == USB_DEPEVT_XFERNOTREADY && out_running && data_up) {
			vayu_usbnet_ep_cmd(USB_EP_OUT, USB_DEPCMD_UPDATETRANSFER | USB_DEPCMD_PARAM(out_rsc), 0, 0, 0);
		}
		break;
	case USB_EP_IN:
		lck_mtx_lock(&usbnet_lock);
		in_reclaim();
		if (!usbnet_resetfix) {
			if (event == USB_DEPEVT_XFERCOMPLETE) {
				/* (only after an ENDTRANSFER, as no TRB carries LST: the transfer is over) */
				in_running = false;
				in_rsc = 0;
			}
			if (!in_running && in_used != 0 && data_up) {
				usbnet_in_kick();
			}
		} else {
			if (event == USB_DEPEVT_XFERCOMPLETE ||
			    (event == USB_DEPEVT_XFERNOTREADY && (status & 8) == 0)) {
				in_running = false;
				in_rsc = 0;
			}
			if (in_used != 0 && data_up) {
				if (!in_running) {
					usbnet_in_kick();
				} else if (event == USB_DEPEVT_XFERNOTREADY) {
					vayu_usbnet_ep_cmd(USB_EP_IN, USB_DEPCMD_UPDATETRANSFER | USB_DEPCMD_PARAM(in_rsc), 0, 0, 0);
				}
			}
		}
		lck_mtx_unlock(&usbnet_lock);
		break;
	case USB_EP_MUX_OUT: /* N08_MAC13_USB_MUX */
	case USB_EP_MUX_IN:
		vayu_usbnet_mux_ep_event(phys, event, status);
		break;
	default:
		printf("vayu-usbnet: endpoint %u: event %u\n", phys, event);
		break;
	}
}

bool
vayu_usbnet_ecm_is_configured(void)
{
	return ep0_configured && usbnet_configured_ok;
}

void
vayu_usbnet_ecm_counters(void)
{
	if (!ep0_configured) {
		return;
	}
	vayu_usbnet_mux_counters(); /* N08_MAC13_USB_MUX */
	printf("vayu-usbnet: %llu frames in (%llu bytes), %llu out (%llu bytes), %llu dropped; %llu events\n",
	    usbnet_count.rx_frames, usbnet_count.rx_bytes, usbnet_count.tx_frames, usbnet_count.tx_bytes,
	    usbnet_count.drops, vayu_usbnet_events());
	if (usbnet_ncm) {
		printf("vayu-usbnet: NCM: %llu blocks in, %llu out, %llu bad; blocks of %u, datagrams of %u\n",
		    ncm_count.blocks_in, ncm_count.blocks_out, ncm_count.bad, ncm_in_max, ncm_datagram_max);
	}
	if (usbnet_recover) {
		printf("vayu-usbnet: recovery: %llu rewinds, %llu suspends; %s\n", usbnet_recovery.rewinds,
		    usbnet_recovery.suspends, usbnet_suspended ? "the bus is suspended" : "the bus is on");
	}
}
