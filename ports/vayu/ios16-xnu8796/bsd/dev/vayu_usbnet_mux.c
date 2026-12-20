/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * Native Apple USBMux v2 (0xfeedface) composite DWC3 function + in-kernel
 * non-blocking loopback TCP multiplexer for POCO X3 Pro (vayu).
 *
 * Supports both iOS 16.5 (XNU 8796, uncached WCOMB 16-byte TRB rings) and
 * iOS 27 (XNU 12377, write-back 64-byte cache-line TRB slots with link TRBs).
 *
 * Concurrency: all public entry points run exclusively on the DWC3 event-loop
 * thread (bsd/dev/vayu_usbnet.c), so no mutex is needed and no socket call may
 * ever block (FIONBIO + MSG_DONTWAIT on every connect/send/receive).
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/filio.h>
#include <sys/kpi_socket.h>
#include <sys/socket.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vayu_usbmux_proto.h>
#include <sys/vayu_usbnet.h>
#include <sys/vayu_usbnet_mux.h>
#include <sys/vayu_usbnet_carplay.h> /* N07_CARPLAY */

extern void loader_log_putc(char c);
static int mux_tee_printf(const char *format, ...) __printflike(1, 2);
static int
mux_tee_printf(const char *format, ...)
{
	char line[320];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (int i = 0; i < length && i < (int)sizeof(line) - 1; i++) {
		loader_log_putc(line[i]);
	}
	return (printf)("%s", line);
}
#define printf(...) mux_tee_printf(__VA_ARGS__)

/* ---- i16 (XNU 8796) vs i27 (XNU 12377) DMA & TRB ring compatibility -------------------------- */

#define MUX_TRB_SLOTS   USB_MUX_TRB_SLOTS
#define MUX_TRB_MAX     VAYU_USBMUX_USB_TRB_MAX

#ifdef USB_DMA_LINE
/* XNU 12377 (iOS 27): write-back DMA, 64-byte cache-line slot per TRB with link TRB at +16 */
static inline vm_offset_t
mux_out_trb_off(uint32_t slot)
{
	return USB_MUX_OUT_SLOT(slot);
}

static inline vm_offset_t
mux_in_trb_off(uint32_t slot)
{
	return USB_MUX_IN_SLOT(slot);
}

static inline void
mux_sync_for_device(vm_offset_t offset, vm_size_t len)
{
	vayu_usbnet_for_device(offset, len);
}

static inline void
mux_sync_for_cpu(vm_offset_t offset, vm_size_t len)
{
	vayu_usbnet_for_cpu(offset, len);
}

static inline void
mux_trb_read(vm_offset_t offset, uint32_t *ctrl, uint32_t *size)
{
	vayu_usbnet_trb_read(offset, ctrl, size);
}

static inline void
mux_init_ring_links(bool is_in)
{
	for (uint32_t slot = 0; slot < MUX_TRB_SLOTS; slot++) {
		vm_offset_t cur = is_in ? mux_in_trb_off(slot) : mux_out_trb_off(slot);
		vm_offset_t nxt = is_in ? mux_in_trb_off((slot + 1u) % MUX_TRB_SLOTS) :
		    mux_out_trb_off((slot + 1u) % MUX_TRB_SLOTS);

		vayu_usbnet_trb(cur + USB_RING_LINK, vayu_usbnet_dma_pa(nxt), 0,
		    USB_TRB_HWO | USB_TRB_TYPE(USB_TRBCTL_LINK));
	}
}
#else
/* XNU 8796 (iOS 16.5): uncached WCOMB DMA, contiguous 16-byte TRBs + tail link TRB */
static inline vm_offset_t
mux_out_trb_off(uint32_t slot)
{
	return USB_DMA_MUX_OUT_TRB + USB_TRB_STRIDE * slot;
}

static inline vm_offset_t
mux_in_trb_off(uint32_t slot)
{
	return USB_DMA_MUX_IN_TRB + USB_TRB_STRIDE * slot;
}

static inline void
mux_sync_for_device(vm_offset_t offset, vm_size_t len)
{
	vayu_usbnet_clean(vayu_usbnet_dma_va(offset), len);
}

static inline void
mux_sync_for_cpu(vm_offset_t offset, vm_size_t len)
{
	vayu_usbnet_inval(vayu_usbnet_dma_va(offset), len);
}

static inline void
mux_trb_read(vm_offset_t offset, uint32_t *ctrl, uint32_t *size)
{
	struct vayu_usbnet_trb *trb = (struct vayu_usbnet_trb *)vayu_usbnet_dma_va(offset);

	vayu_usbnet_inval((vm_offset_t)trb, sizeof(*trb));
	*ctrl = trb->ctrl;
	__asm__ volatile ("dmb oshld" ::: "memory");
	*size = trb->size;
}

static inline void
mux_init_ring_links(bool is_in)
{
	vm_offset_t base = is_in ? USB_DMA_MUX_IN_TRB : USB_DMA_MUX_OUT_TRB;
	vm_offset_t link = base + USB_TRB_STRIDE * MUX_TRB_SLOTS;

	vayu_usbnet_trb(link, vayu_usbnet_dma_pa(base), 0,
	    USB_TRB_HWO | USB_TRB_TYPE(USB_TRBCTL_LINK));
}
#endif /* USB_DMA_LINE */

/* ---- Module state ---------------------------------------------------------------------------- */

static bool mux_args_parsed;
static bool mux_enabled;
static bool mux_apple_vid;
static bool mux_configured;
static bool mux_broken;
static uint32_t mux_maxpacket = USB_MAXPACKET;
static char mux_udid_override[VAYU_USBMUX_UDID_LEN + 1u];
static bool mux_has_udid_override;

static uint32_t mux_out_next;
static uint32_t mux_out_rsc;
static bool mux_out_running;

static uint32_t mux_in_head;
static uint32_t mux_in_queued;
static uint32_t mux_in_rsc;
static bool mux_in_running;

static vayu_usbmux_state_t mux_proto;
static bool mux_proto_ready;

/* ---- Non-blocking XNU KPI loopback socket callbacks ------------------------------------------ */

static int
mux_sock_connect(void *ctx, uint32_t slot, uint16_t dport, void **handle_out)
{
	struct sockaddr_in sin;
	socket_t so = NULL;
	int on = 1;
	int err;

	(void)ctx;
	(void)slot;

	err = sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, NULL, &so);
	if (err != 0 || so == NULL) {
		return -1;
	}
	(void)sock_setsockopt(so, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
	(void)sock_ioctl(so, FIONBIO, &on);

	bzero(&sin, sizeof(sin));
	sin.sin_len = sizeof(sin);
	sin.sin_family = AF_INET;
	sin.sin_port = htons(dport);
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	err = sock_connect(so, (const struct sockaddr *)&sin, MSG_DONTWAIT);
	if (err != 0 && err != EINPROGRESS && err != EALREADY) {
		printf("vayu-mux: sock_connect 127.0.0.1:%u failed err=%d\n", (unsigned)dport, err);
		sock_close(so);
		return -1;
	}
	printf("vayu-mux: sock_connect 127.0.0.1:%u ok (err=%d)\n", (unsigned)dport, err);
	*handle_out = (void *)so;
	return 0;
}

static int
mux_sock_check_error(socket_t so)
{
	int soerr = 0;
	int optlen = (int)sizeof(soerr);

	if (sock_getsockopt(so, SOL_SOCKET, SO_ERROR, &soerr, &optlen) == 0 && soerr != 0) {
		return soerr;
	}
	return 0;
}

static int
mux_sock_send(void *ctx, uint32_t slot, void *handle, const uint8_t *data, uint32_t len, uint32_t *sent_out)
{
	socket_t so = (socket_t)handle;
	struct msghdr msg;
	struct iovec iov;
	size_t sent = 0;
	int err;

	(void)ctx;
	(void)slot;
	*sent_out = 0;

	if (so == NULL) {
		return VAYU_USBMUX_IO_ERR;
	}
	bzero(&msg, sizeof(msg));
	iov.iov_base = (void *)(uintptr_t)data;
	iov.iov_len = len;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;

	err = sock_send(so, &msg, MSG_DONTWAIT, &sent);
	if (err == 0) {
		*sent_out = (uint32_t)sent;
		return VAYU_USBMUX_IO_OK;
	}
	if (err == EAGAIN || err == EWOULDBLOCK || err == EINPROGRESS) {
		return VAYU_USBMUX_IO_AGAIN;
	}
	if (err == ENOTCONN) {
		return mux_sock_check_error(so) != 0 ? VAYU_USBMUX_IO_ERR : VAYU_USBMUX_IO_AGAIN;
	}
	return VAYU_USBMUX_IO_ERR;
}

static int
mux_sock_recv(void *ctx, uint32_t slot, void *handle, uint8_t *buf, uint32_t cap, uint32_t *got_out)
{
	socket_t so = (socket_t)handle;
	struct msghdr msg;
	struct iovec iov;
	size_t got = 0;
	int err;

	(void)ctx;
	(void)slot;
	*got_out = 0;

	if (so == NULL) {
		return VAYU_USBMUX_IO_ERR;
	}
	bzero(&msg, sizeof(msg));
	iov.iov_base = buf;
	iov.iov_len = cap;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;

	err = sock_receive(so, &msg, MSG_DONTWAIT, &got);
	if (err == 0) {
		if (got == 0) {
			return VAYU_USBMUX_IO_EOF;
		}
		*got_out = (uint32_t)got;
		return VAYU_USBMUX_IO_OK;
	}
	if (err == EAGAIN || err == EWOULDBLOCK || err == EINPROGRESS) {
		return VAYU_USBMUX_IO_AGAIN;
	}
	if (err == ENOTCONN) {
		return mux_sock_check_error(so) != 0 ? VAYU_USBMUX_IO_ERR : VAYU_USBMUX_IO_AGAIN;
	}
	return VAYU_USBMUX_IO_ERR;
}

static void
mux_sock_close(void *ctx, uint32_t slot, void *handle)
{
	socket_t so = (socket_t)handle;

	(void)ctx;
	(void)slot;
	if (so != NULL) {
		(void)sock_shutdown(so, SHUT_RDWR);
		sock_close(so);
	}
}

static const vayu_usbmux_ops_t mux_sock_ops = {
	.connect = mux_sock_connect,
	.send    = mux_sock_send,
	.recv    = mux_sock_recv,
	.close   = mux_sock_close,
};

/* ---- Boot-arg parsing (strictly opt-in, default 0) ------------------------------------------- */

static void
mux_parse_args(void)
{
	uint32_t val = 0;
	char udid_arg[VAYU_USBMUX_UDID_LEN + 2u];

	if (mux_args_parsed) {
		return;
	}
	mux_args_parsed = true;

	if (PE_parse_boot_argn("vayu_usb_apple_vid", &val, sizeof(val)) && val == 1) {
		mux_apple_vid = true;
	}
	bzero(udid_arg, sizeof(udid_arg));
	if (PE_parse_boot_argn("vayu_usb_udid", udid_arg, sizeof(udid_arg)) &&
	    vayu_usbmux_valid_udid(udid_arg)) {
		memcpy(mux_udid_override, udid_arg, VAYU_USBMUX_UDID_LEN + 1u);
		mux_has_udid_override = true;
	}
	val = 0;
	if (PE_parse_boot_argn("vayu_usb_mux", &val, sizeof(val)) && val == 1) {
#ifdef USB_EP_MTP_OUT
		if (vayu_usbnet_mtp_wanted()) {
			printf("vayu-mux: vayu_usb_mux=1 conflicts with vayu_usb_mtp=1 on EP3 (phys 6/7); "
			    "keeping MTP and disabling USBMux\n");
			mux_enabled = false;
			return;
		}
#endif
		mux_enabled = true;
	}
}

bool
vayu_usbnet_mux_wanted(void)
{
	mux_parse_args();
	return mux_enabled;
}

bool
vayu_usbnet_apple_vid_wanted(void)
{
	mux_parse_args();
	return mux_apple_vid;
}

/* ---- Descriptor hooks ------------------------------------------------------------------------ */

uint32_t
vayu_usbnet_mux_device_desc(uint8_t *out, uint32_t cap)
{
	if (!vayu_usbnet_apple_vid_wanted()) {
		return 0;
	}
	return vayu_usbmux_apple_device_desc(out, cap);
}

bool
vayu_usbnet_mux_set_udid(const char *udid)
{
	if (!vayu_usbmux_valid_udid(udid)) {
		return false;
	}
	memcpy(mux_udid_override, udid, VAYU_USBMUX_UDID_LEN + 1u);
	mux_has_udid_override = true;
	return true;
}

uint32_t
vayu_usbnet_mux_string_desc(uint32_t index, const uint8_t *mac, uint8_t *out, uint32_t cap)
{
	if (!vayu_usbnet_apple_vid_wanted()) {
		return 0;
	}
	return vayu_usbmux_apple_string_desc_udid(index, mac,
	    mux_has_udid_override ? mux_udid_override : NULL, out, cap);
}

int
vayu_usbnet_mux_vendor_req(uint8_t type, uint8_t req, uint16_t value, uint16_t index,
    uint16_t wlength, uint8_t *out, uint32_t *out_len)
{
	/* N07_CARPLAY: Apple Vendor EP0 bRequest=0x51 (strictly opt-in vayu_carplay=1) */
	int cp_rc = vayu_usbnet_carplay_vendor_req(type, req, value, index, wlength, out, out_len);
	if (cp_rc >= 0) {
		return cp_rc;
	}
	if (!vayu_usbnet_mux_wanted() && !vayu_usbnet_apple_vid_wanted()) {
		return -1;
	}
	return vayu_usbmux_handle_vendor_ep0(type, req, value, index, wlength, out, out_len);
}

uint32_t
vayu_usbnet_mux_config(uint8_t *config, uint32_t length, uint32_t cap, uint32_t maxpacket)
{
	if (!vayu_usbnet_mux_wanted() || mux_broken) {
		return length;
	}
	return vayu_usbmux_append_config(config, length, cap, (uint16_t)maxpacket);
}

/* ---- DWC3 EP3 OUT & EP3 IN TRB ring engines -------------------------------------------------- */

static void
mux_out_arm(uint32_t slot)
{
	vayu_usbnet_trb(mux_out_trb_off(slot),
	    vayu_usbnet_dma_pa(USB_DMA_MUX_OUT_DATA + MUX_TRB_MAX * slot), MUX_TRB_MAX,
	    USB_TRB_HWO | USB_TRB_IOC | USB_TRB_CSP | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
}

static void
mux_out_start(void)
{
	uint64_t trb_pa;

	mux_init_ring_links(false);
	for (uint32_t slot = 0; slot < MUX_TRB_SLOTS; slot++) {
		mux_out_arm(slot);
	}
	mux_out_next = 0;
	mux_out_rsc = 0;
	trb_pa = vayu_usbnet_dma_pa(mux_out_trb_off(0));
	mux_out_running = vayu_usbnet_ep_cmd_rsc(USB_EP_MUX_OUT, USB_DEPCMD_STARTTRANSFER,
	    (uint32_t)(trb_pa >> 32), (uint32_t)trb_pa, 0, &mux_out_rsc) == 0;
	if (!mux_out_running) {
		(void)vayu_usbnet_ep_cmd(USB_EP_MUX_OUT, USB_DEPCMD_CLEARSTALL, 0, 0, 0);
		delay(1000);
		mux_out_rsc = 0;
		mux_out_running = vayu_usbnet_ep_cmd_rsc(USB_EP_MUX_OUT, USB_DEPCMD_STARTTRANSFER,
		    (uint32_t)(trb_pa >> 32), (uint32_t)trb_pa, 0, &mux_out_rsc) == 0;
	}
	if (!mux_out_running) {
		printf("vayu-mux: ep3 OUT: transfer ring cannot be started\n");
	}
}

static void
mux_in_reclaim(void)
{
	uint32_t done = 0;

	while (done < mux_in_queued) {
		uint32_t slot = (mux_in_head + done) % MUX_TRB_SLOTS;
		uint32_t ctrl = 0, size = 0;

		mux_trb_read(mux_in_trb_off(slot), &ctrl, &size);
		if ((ctrl & USB_TRB_HWO) != 0) {
			break;
		}
		done++;
	}
	if (done != 0) {
		mux_in_head = (mux_in_head + done) % MUX_TRB_SLOTS;
		mux_in_queued -= done;
	}
}

static void
mux_in_pump(void)
{
	uint32_t added = 0;

	if (!mux_configured || mux_broken) {
		return;
	}

	while (mux_in_queued < MUX_TRB_SLOTS) {
		const uint8_t *pkt = NULL;
		uint32_t len = 0;
		bool need_zlp;
		uint32_t slot;
		vm_offset_t data_off;

		if (!vayu_usbmux_tx_peek(&mux_proto, &pkt, &len)) {
			break;
		}
		need_zlp = vayu_usbmux_needs_zlp(len, mux_maxpacket);
		if (need_zlp && (MUX_TRB_SLOTS - mux_in_queued) < 2u) {
			break;  /* Wait until both data TRB and ZLP TRB fit atomically */
		}

		slot = (mux_in_head + mux_in_queued) % MUX_TRB_SLOTS;
		data_off = USB_DMA_MUX_IN_DATA + MUX_TRB_MAX * slot;
		memcpy((void *)vayu_usbnet_dma_va(data_off), pkt, len);
		mux_sync_for_device(data_off, len);
		vayu_usbnet_trb(mux_in_trb_off(slot), vayu_usbnet_dma_pa(data_off), len,
		    USB_TRB_HWO | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
		mux_in_queued++;
		added++;

		if (need_zlp) {
			uint32_t zslot = (mux_in_head + mux_in_queued) % MUX_TRB_SLOTS;
			vm_offset_t zoff = USB_DMA_MUX_IN_DATA + MUX_TRB_MAX * zslot;

			vayu_usbnet_trb(mux_in_trb_off(zslot), vayu_usbnet_dma_pa(zoff), 0,
			    USB_TRB_HWO | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_NORMAL));
			mux_in_queued++;
			added++;
		}
		vayu_usbmux_tx_pop(&mux_proto);
	}

	if (added == 0 && (mux_in_running || mux_in_queued == 0)) {
		return;
	}
	if (mux_in_running) {
		vayu_usbnet_ep_cmd(USB_EP_MUX_IN,
		    USB_DEPCMD_UPDATETRANSFER | USB_DEPCMD_PARAM(mux_in_rsc), 0, 0, 0);
	} else {
		uint64_t trb_pa = vayu_usbnet_dma_pa(mux_in_trb_off(mux_in_head));

		mux_in_rsc = 0;
		mux_in_running = vayu_usbnet_ep_cmd_rsc(USB_EP_MUX_IN, USB_DEPCMD_STARTTRANSFER,
		    (uint32_t)(trb_pa >> 32), (uint32_t)trb_pa, 0, &mux_in_rsc) == 0;
		if (!mux_in_running) {
			printf("vayu-mux: ep3 IN: transfer ring cannot be started\n");
			mux_in_queued = 0;
		}
	}
}

static void
mux_stop_endpoints(void)
{
	uint32_t bits = (1u << USB_EP_MUX_OUT) | (1u << USB_EP_MUX_IN);

	if (mux_out_running && mux_out_rsc != 0) {
		(void)vayu_usbnet_ep_cmd(USB_EP_MUX_OUT,
		    USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(mux_out_rsc), 0, 0, 0);
		delay(1000);
	}
	if (mux_in_running && mux_in_rsc != 0) {
		(void)vayu_usbnet_ep_cmd(USB_EP_MUX_IN,
		    USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |
		    USB_DEPCMD_PARAM(mux_in_rsc), 0, 0, 0);
		delay(1000);
	}
	vayu_usbnet_wr(USB_DALEPENA, vayu_usbnet_rd(USB_DALEPENA) & ~bits);
	mux_out_running = false;
	mux_out_rsc = 0;
	mux_in_running = false;
	mux_in_rsc = 0;
	mux_in_head = 0;
	mux_in_queued = 0;
	mux_configured = false;
}

/* ---- Lifecycle entry points ------------------------------------------------------------------ */

bool
vayu_usbnet_mux_configure(bool on, uint32_t maxpacket)
{
	uint32_t bits = (1u << USB_EP_MUX_OUT) | (1u << USB_EP_MUX_IN);

	if (!vayu_usbnet_mux_wanted() || mux_broken) {
		return false;
	}
	if (!mux_proto_ready) {
		vayu_usbmux_init(&mux_proto, &mux_sock_ops, NULL);
		mux_proto_ready = true;
	}
	if (!on) {
		mux_stop_endpoints();
		vayu_usbmux_reset(&mux_proto);
		return true;
	}

	mux_stop_endpoints();
	vayu_usbmux_reset(&mux_proto);
	mux_maxpacket = (maxpacket == 64u || maxpacket == 512u) ? maxpacket : USB_MAXPACKET;

	/* EP3 IN (phys 7) on TX FIFO 3; EP3 OUT (phys 6) uses shared RX FIFO 0 */
	if (vayu_usbnet_ep_config(USB_EP_MUX_IN, USB_DEPCFG_TYPE_BULK, mux_maxpacket, 3, 0, true, 0) != 0 ||
	    vayu_usbnet_ep_config(USB_EP_MUX_OUT, USB_DEPCFG_TYPE_BULK, mux_maxpacket, 0, 0, true, 0) != 0) {
		printf("vayu-mux: core rejected EP3 OUT/IN (phys %u/%u, TX FIFO 3); "
		    "USBMux disabled, CDC-ECM untouched\n", USB_EP_MUX_OUT, USB_EP_MUX_IN);
		vayu_usbnet_wr(USB_DALEPENA, vayu_usbnet_rd(USB_DALEPENA) & ~bits);
		mux_broken = true;
		mux_configured = false;
		return false;
	}

	vayu_usbnet_wr(USB_DALEPENA, vayu_usbnet_rd(USB_DALEPENA) | bits);
	mux_init_ring_links(true);
	mux_configured = true;
	mux_out_start();
	printf("vayu-mux: interface %u ready: Apple USBMux v2 on EP3 OUT/IN bulk %u (apple_vid=%d)\n",
	    VAYU_USBMUX_IFACE_NUM, mux_maxpacket, mux_apple_vid ? 1 : 0);
	return true;
}

void
vayu_usbnet_mux_reset(void)
{
	vayu_usbnet_carplay_reset(); /* N07_CARPLAY */
	if (!vayu_usbnet_mux_wanted()) {
		return;
	}
	mux_stop_endpoints();
	mux_configured = false;
	mux_out_running = false;
	mux_out_rsc = 0;
	mux_in_running = false;
	mux_in_rsc = 0;
	mux_in_head = 0;
	mux_in_queued = 0;
	if (mux_proto_ready) {
		vayu_usbmux_reset(&mux_proto);
	}
}

void
vayu_usbnet_mux_ep_event(unsigned int phys, uint32_t event, uint32_t status)
{
	if (!mux_configured || mux_broken) {
		return;
	}

	switch (phys) {
	case USB_EP_MUX_OUT:
		if (event == USB_DEPEVT_XFERCOMPLETE || event == USB_DEPEVT_XFERINPROGRESS) {
			uint32_t refilled = 0;

			if (!mux_out_running) {
				mux_out_start();
				return;
			}
			for (uint32_t n = 0; n < MUX_TRB_SLOTS; n++) {
				uint32_t ctrl = 0, size = 0, length;

				mux_trb_read(mux_out_trb_off(mux_out_next), &ctrl, &size);
				if ((ctrl & USB_TRB_HWO) != 0) {
					break;
				}
				size &= 0xffffffu;
				length = size > MUX_TRB_MAX ? 0 : (MUX_TRB_MAX - size);
				if (length != 0) {
					vm_offset_t data_off = USB_DMA_MUX_OUT_DATA + MUX_TRB_MAX * mux_out_next;
					const uint8_t *data = (const uint8_t *)vayu_usbnet_dma_va(data_off);

					mux_sync_for_cpu(data_off, length);
					if (mux_proto.stats.rx_packets < 16) {
						printf("vayu-mux: ep3 OUT rx %u B (ver=%u rxp=%llu)\n",
						    length, mux_proto.version, (unsigned long long)mux_proto.stats.rx_packets);
					}
					vayu_usbmux_rx_bytes(&mux_proto, data, length);
				}
				mux_out_arm(mux_out_next);
				refilled++;
				if (++mux_out_next == MUX_TRB_SLOTS) {
					mux_out_next = 0;
				}
			}
			if (refilled != 0 && mux_out_running) {
				vayu_usbnet_ep_cmd(USB_EP_MUX_OUT,
				    USB_DEPCMD_UPDATETRANSFER | USB_DEPCMD_PARAM(mux_out_rsc), 0, 0, 0);
			}
			mux_in_pump();
		} else if (event == USB_DEPEVT_XFERNOTREADY) {
			if ((status & 8u) == 0) {
				mux_out_running = false;
				mux_out_rsc = 0;
			}
			if (!mux_out_running) {
				mux_out_start();
			}
		}
		return;

	case USB_EP_MUX_IN:
		mux_in_reclaim();
		if (event == USB_DEPEVT_XFERCOMPLETE ||
		    (event == USB_DEPEVT_XFERNOTREADY && (status & 8u) == 0)) {
			if (mux_in_queued == 0) {
				mux_in_running = false;
				mux_in_rsc = 0;
			}
		}
		(void)vayu_usbmux_poll_streams(&mux_proto);
		mux_in_pump();
		if (event == USB_DEPEVT_XFERNOTREADY && mux_in_running && mux_in_queued != 0) {
			vayu_usbnet_ep_cmd(USB_EP_MUX_IN,
			    USB_DEPCMD_UPDATETRANSFER | USB_DEPCMD_PARAM(mux_in_rsc), 0, 0, 0);
		}
		return;

	default:
		return;
	}
}

void
vayu_usbnet_mux_tick(void)
{
	if (!mux_configured || mux_broken) {
		return;
	}
	mux_in_reclaim();
	(void)vayu_usbmux_poll_streams(&mux_proto);
	mux_in_pump();
}

void
vayu_usbnet_mux_counters(void)
{
	if (!mux_configured) {
		return;
	}
	printf("vayu-mux: v%u streams=%u (open=%llu close=%llu) rx=%lluB/%llup tx=%lluB/%llup bad=%llu drop=%llu\n",
	    mux_proto.version, mux_proto.active_streams,
	    (unsigned long long)mux_proto.stats.streams_opened,
	    (unsigned long long)mux_proto.stats.streams_closed,
	    (unsigned long long)mux_proto.stats.rx_bytes,
	    (unsigned long long)mux_proto.stats.rx_packets,
	    (unsigned long long)mux_proto.stats.tx_bytes,
	    (unsigned long long)mux_proto.stats.tx_packets,
	    (unsigned long long)mux_proto.stats.bad_packets,
	    (unsigned long long)mux_proto.stats.tx_drops);
}
