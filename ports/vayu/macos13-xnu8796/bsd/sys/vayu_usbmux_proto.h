/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * Pure C11 + XNU-safe Apple USBMux v2 (0xfeedface) wire protocol, TCP stream
 * multiplexer, and USB composite descriptor helpers for POCO X3 Pro (vayu).
 *
 * Wire format matches libimobiledevice/usbmuxd (src/device.c) and Apple's
 * native USBMux v2 protocol:
 *   - USB Interface: bInterfaceClass=0xff, bInterfaceSubClass=0xfe,
 *     bInterfaceProtocol=0x02, Bulk IN (0x83) & Bulk OUT (0x03).
 *   - Initial version handshake (MUX_PROTO_VERSION = 0):
 *       Host sends 8-byte prefix (protocol=0, length=20) + 12-byte
 *       version_header (major=2, minor=0, padding=0). Device replies with
 *       20-byte version_header (major=2, minor=0, padding=0) and upgrades to
 *       v2 framing. Also accepts v2-framed 28-byte version packets.
 *   - Version 2 framing (16-byte big-endian mux_header):
 *       uint32_t protocol (0=VERSION, 1=CONTROL, 2=SETUP, 6=TCP)
 *       uint32_t length   (total bytes including 16-byte header)
 *       uint32_t magic    (0xfeedface)
 *       uint16_t tx_seq   (sender packet counter, starts at 0 after SETUP)
 *       uint16_t rx_seq   (last tx_seq received from peer; 0xFFFF before SETUP)
 *   - TCP streams (MUX_PROTO_TCP = 6):
 *       Standard 20-byte big-endian TCP header immediately after mux_header,
 *       with th_win scaled by << 8 (matching usbmuxd). Up to 16 concurrent
 *       loopback streams (e.g. 127.0.0.1:62078 lockdownd, dynamic afcd ports).
 */
#ifndef _SYS_VAYU_USBMUX_PROTO_H_
#define _SYS_VAYU_USBMUX_PROTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <string.h>
#endif

/* ---- USB descriptor constants ---------------------------------------------------------------- */

#define VAYU_USBMUX_DT_DEVICE           1u
#define VAYU_USBMUX_DT_CONFIG           2u
#define VAYU_USBMUX_DT_STRING           3u
#define VAYU_USBMUX_DT_INTERFACE        4u
#define VAYU_USBMUX_DT_ENDPOINT         5u
#define VAYU_USBMUX_XFER_BULK           2u

#define VAYU_USBMUX_APPLE_VID           0x05acu
#define VAYU_USBMUX_APPLE_PID           0x12a8u

#define VAYU_USBMUX_IFACE_NUM           2u
#define VAYU_USBMUX_IFACE_CLASS         0xffu
#define VAYU_USBMUX_IFACE_SUBCLASS      0xfeu
#define VAYU_USBMUX_IFACE_PROTOCOL      0x02u
#define VAYU_USBMUX_EP_IN_ADDR          0x83u
#define VAYU_USBMUX_EP_OUT_ADDR         0x03u
#define VAYU_USBMUX_IFACE_DESC_LEN      23u     /* 9 (iface) + 7 (EP IN) + 7 (EP OUT) */
#define VAYU_USBMUX_UDID_LEN            40u

/* ---- USBMux v2 wire constants ---------------------------------------------------------------- */

#define VAYU_USBMUX_MAGIC               0xfeedfaceu

#define VAYU_USBMUX_PROTO_VERSION       0u
#define VAYU_USBMUX_PROTO_CONTROL       1u
#define VAYU_USBMUX_PROTO_SETUP         2u
#define VAYU_USBMUX_PROTO_TCP           6u

#define VAYU_USBMUX_HDR_V1_LEN          8u
#define VAYU_USBMUX_HDR_V2_LEN          16u
#define VAYU_USBMUX_VER_BODY_LEN        12u
#define VAYU_USBMUX_VER_V1_TOTAL        (VAYU_USBMUX_HDR_V1_LEN + VAYU_USBMUX_VER_BODY_LEN)
#define VAYU_USBMUX_VER_V2_TOTAL        (VAYU_USBMUX_HDR_V2_LEN + VAYU_USBMUX_VER_BODY_LEN)
#define VAYU_USBMUX_TCP_HDR_LEN         20u

#define VAYU_USBMUX_VER_MAJOR           2u
#define VAYU_USBMUX_VER_MINOR           0u

#define VAYU_USBMUX_TCP_FIN             0x01u
#define VAYU_USBMUX_TCP_SYN             0x02u
#define VAYU_USBMUX_TCP_RST             0x04u
#define VAYU_USBMUX_TCP_PSH             0x08u
#define VAYU_USBMUX_TCP_ACK             0x10u

/* Window value on the wire is shifted by << 8 in Apple USBMux / usbmuxd. */
#define VAYU_USBMUX_WIN_SHIFT           8u
#define VAYU_USBMUX_WIN_ADV_RAW         0x0400u /* 1024 << 8 = 262144 bytes */

/* Limits & ring sizes (matching usbmuxd USB_MRU=16384, USB_MTU=49152) */
#define VAYU_USBMUX_HOST_USB_MRU        16384u
#define VAYU_USBMUX_HOST_USB_MTU        49152u
#define VAYU_USBMUX_VENDOR_REQ_MODE     0x52u   /* Apple kVendorRequestSelectExtendedFunction */
#define VAYU_USBMUX_MAX_STREAMS         16u
#define VAYU_USBMUX_USB_TRB_MAX         2048u
#define VAYU_USBMUX_MAX_TCP_CHUNK       1984u   /* 16 + 20 + 1984 = 2020 <= 2048 (and % 512 != 0) */
#define VAYU_USBMUX_RX_BUF_MAX          (65536u + 64u)
#define VAYU_USBMUX_TX_QUEUE_SLOTS      32u
#define VAYU_USBMUX_SOCK_TX_BUF         4096u

_Static_assert(VAYU_USBMUX_RX_BUF_MAX >= VAYU_USBMUX_HOST_USB_MTU, "RX buffer must hold full usbmuxd USB_MTU (49152)");
_Static_assert(VAYU_USBMUX_USB_TRB_MAX <= VAYU_USBMUX_HOST_USB_MRU, "TX packet must fit usbmuxd USB_MRU (16384)");

static inline bool
vayu_usbmux_needs_zlp(uint32_t transfer_len, uint32_t maxpacket)
{
	return transfer_len > 0u && maxpacket > 0u && (transfer_len % maxpacket) == 0u;
}

static inline bool
vayu_usbmux_valid_udid(const char *udid)
{
	if (udid == NULL) {
		return false;
	}
	for (uint32_t i = 0; i < VAYU_USBMUX_UDID_LEN; i++) {
		char c = udid[i];
		bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
		if (!hex) {
			return false;
		}
	}
	return udid[VAYU_USBMUX_UDID_LEN] == '\0';
}

/* IO status returned by socket callbacks */
#define VAYU_USBMUX_IO_OK               0
#define VAYU_USBMUX_IO_AGAIN            1
#define VAYU_USBMUX_IO_EOF              2
#define VAYU_USBMUX_IO_ERR              (-1)

/* ---- Big-endian wire helpers ----------------------------------------------------------------- */

static inline uint16_t
vayu_usbmux_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t
vayu_usbmux_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void
vayu_usbmux_put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline void
vayu_usbmux_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xffu);
	p[2] = (uint8_t)((v >> 8) & 0xffu);
	p[3] = (uint8_t)(v & 0xffu);
}

/* ---- Pure USB descriptor helpers ------------------------------------------------------------- */

/*
 * Apple composite device descriptor (when vayu_usb_apple_vid=1):
 *   bDeviceClass=0x00 (per-interface), VID=0x05ac, PID=0x12a8,
 *   iManufacturer=1, iProduct=2, iSerialNumber=3, bNumConfigurations=1.
 * Allows Linux cdc_ether to bind Interface 0+1 while Linux usbmuxd and
 * macOS Finder/iTunes bind Interface 2 (ff/fe/02).
 */
static inline uint32_t
vayu_usbmux_apple_device_desc(uint8_t *out, uint32_t cap)
{
	static const uint8_t desc[18] = {
		18, VAYU_USBMUX_DT_DEVICE,
		0x00, 0x02,                     /* bcdUSB 2.00 */
		0x00, 0x00, 0x00,               /* per-interface class */
		64,                             /* bMaxPacketSize0 */
		(uint8_t)(VAYU_USBMUX_APPLE_VID & 0xffu),
		(uint8_t)(VAYU_USBMUX_APPLE_VID >> 8),
		(uint8_t)(VAYU_USBMUX_APPLE_PID & 0xffu),
		(uint8_t)(VAYU_USBMUX_APPLE_PID >> 8),
		0x00, 0x01,                     /* bcdDevice 1.00 */
		1, 2, 3,                        /* iManufacturer, iProduct, iSerialNumber */
		1,                              /* bNumConfigurations */
	};

	if (out == NULL || cap < sizeof(desc)) {
		return 0;
	}
	memcpy(out, desc, sizeof(desc));
	return (uint32_t)sizeof(desc);
}

/*
 * Append Interface 2 (Apple USBMux: ff/fe/02, EP3 IN 0x83, EP3 OUT 0x03) to an
 * existing USB configuration descriptor, updating wTotalLength and bNumInterfaces.
 * Returns the new total length, or the original length unchanged if it would
 * exceed cap (never overflows USB_EP0_DATA_MAX).
 */
static inline uint32_t
vayu_usbmux_append_config(uint8_t *config, uint32_t length, uint32_t cap, uint16_t maxpacket)
{
	uint8_t iface[VAYU_USBMUX_IFACE_DESC_LEN];
	uint32_t total;

	if (config == NULL || length < 9u || length + VAYU_USBMUX_IFACE_DESC_LEN > cap) {
		return length;
	}
	if (maxpacket == 0) {
		maxpacket = 512u;
	}

	/* Interface 2: Apple USBMux (ff/fe/02), 2 bulk endpoints */
	iface[0] = 9u;
	iface[1] = VAYU_USBMUX_DT_INTERFACE;
	iface[2] = VAYU_USBMUX_IFACE_NUM;
	iface[3] = 0u;                          /* bAlternateSetting */
	iface[4] = 2u;                          /* bNumEndpoints */
	iface[5] = VAYU_USBMUX_IFACE_CLASS;
	iface[6] = VAYU_USBMUX_IFACE_SUBCLASS;
	iface[7] = VAYU_USBMUX_IFACE_PROTOCOL;
	iface[8] = 0u;                          /* iInterface */

	/* EP3 IN (0x83): Bulk */
	iface[9]  = 7u;
	iface[10] = VAYU_USBMUX_DT_ENDPOINT;
	iface[11] = VAYU_USBMUX_EP_IN_ADDR;
	iface[12] = VAYU_USBMUX_XFER_BULK;
	iface[13] = (uint8_t)(maxpacket & 0xffu);
	iface[14] = (uint8_t)(maxpacket >> 8);
	iface[15] = 0u;

	/* EP3 OUT (0x03): Bulk */
	iface[16] = 7u;
	iface[17] = VAYU_USBMUX_DT_ENDPOINT;
	iface[18] = VAYU_USBMUX_EP_OUT_ADDR;
	iface[19] = VAYU_USBMUX_XFER_BULK;
	iface[20] = (uint8_t)(maxpacket & 0xffu);
	iface[21] = (uint8_t)(maxpacket >> 8);
	iface[22] = 0u;

	memcpy(config + length, iface, sizeof(iface));
	total = length + VAYU_USBMUX_IFACE_DESC_LEN;
	config[2] = (uint8_t)(total & 0xffu);   /* wTotalLength */
	config[3] = (uint8_t)((total >> 8) & 0xffu);
	config[4] = (uint8_t)(VAYU_USBMUX_IFACE_NUM + 1u); /* bNumInterfaces = 3 */
	return total;
}

/*
 * Deterministic 40-char lowercase hex UDID derived from a non-secret 6-byte seed
 * (e.g. the synthetic locally-administered en2 MAC 02:a0:b0:c0:d0:02) via FNV-1a
 * mixing. No real hardware secrets are read or embedded.
 */
static inline void
vayu_usbmux_format_udid(const uint8_t seed[6], char out[VAYU_USBMUX_UDID_LEN + 1u])
{
	static const char hex[] = "0123456789abcdef";
	static const uint8_t default_seed[6] = { 0x02, 0xa0, 0xb0, 0xc0, 0xd0, 0x02 };
	const uint8_t *s = seed != NULL ? seed : default_seed;
	uint8_t digest[20];
	uint32_t h = 0x811c9dc5u;

	/* Mix domain separator + seed into 5 independent 32-bit FNV-1a words (160 bits = 40 hex chars). */
	for (uint32_t w = 0; w < 5u; w++) {
		static const char tag[] = "vayu-hakios-sm8150-usbmux";
		h ^= (0x5a3c9617u + w * 0x9e3779b9u);
		for (uint32_t i = 0; tag[i] != '\0'; i++) {
			h ^= (uint32_t)(uint8_t)tag[i];
			h *= 0x01000193u;
		}
		for (uint32_t i = 0; i < 6u; i++) {
			h ^= (uint32_t)s[i] ^ (w << 4);
			h *= 0x01000193u;
		}
		h ^= (h >> 16);
		digest[w * 4u + 0u] = (uint8_t)(h >> 24);
		digest[w * 4u + 1u] = (uint8_t)(h >> 16);
		digest[w * 4u + 2u] = (uint8_t)(h >> 8);
		digest[w * 4u + 3u] = (uint8_t)(h & 0xffu);
	}
	for (uint32_t i = 0; i < 20u; i++) {
		out[i * 2u + 0u] = hex[(digest[i] >> 4) & 0x0fu];
		out[i * 2u + 1u] = hex[digest[i] & 0x0fu];
	}
	out[VAYU_USBMUX_UDID_LEN] = '\0';
}

/*
 * UTF-16LE USB string descriptors for Apple VID mode (indices 1, 2, 3).
 * If udid_override is a valid 40-char hex UDID (matching lockdownd UniqueDeviceID
 * verbatim), string 3 uses it normalized to lowercase; otherwise derives a
 * deterministic 40-char hex UDID from seed.
 * Returns descriptor length in bytes, or 0 if index is not overridden (0 or >= 4)
 * or cap is insufficient.
 */
static inline uint32_t
vayu_usbmux_apple_string_desc_udid(uint32_t index, const uint8_t seed[6], const char *udid_override,
    uint8_t *out, uint32_t cap)
{
	char udid[VAYU_USBMUX_UDID_LEN + 1u];
	const char *text;
	uint32_t len, bytes;

	if (out == NULL) {
		return 0;
	}
	switch (index) {
	case 1u:
		text = "Apple Inc.";
		break;
	case 2u:
		text = "iPhone";
		break;
	case 3u:
		if (vayu_usbmux_valid_udid(udid_override)) {
			for (uint32_t i = 0; i < VAYU_USBMUX_UDID_LEN; i++) {
				char c = udid_override[i];
				udid[i] = (c >= 'A' && c <= 'F') ? (char)(c - 'A' + 'a') : c;
			}
			udid[VAYU_USBMUX_UDID_LEN] = '\0';
		} else {
			vayu_usbmux_format_udid(seed, udid);
		}
		text = udid;
		break;
	default:
		return 0;
	}
	len = (uint32_t)strlen(text);
	bytes = 2u + 2u * len;
	if (bytes > cap || bytes > 255u) {
		return 0;
	}
	out[0] = (uint8_t)bytes;
	out[1] = VAYU_USBMUX_DT_STRING;
	for (uint32_t i = 0; i < len; i++) {
		out[2u + 2u * i] = (uint8_t)text[i];
		out[3u + 2u * i] = 0u;
	}
	return bytes;
}

static inline uint32_t
vayu_usbmux_apple_string_desc(uint32_t index, const uint8_t seed[6], uint8_t *out, uint32_t cap)
{
	return vayu_usbmux_apple_string_desc_udid(index, seed, NULL, out, cap);
}

/*
 * Handle Apple vendor EP0 request bRequest=0x52 (kVendorRequestSelectExtendedFunction)
 * sent by macOS and Linux usbmuxd during device probing.
 * Returns:
 *   1 if handled with IN data (*out_len bytes written into out),
 *   0 if handled with 0-byte status stage only,
 *  -1 if not handled (caller proceeds with normal EP0 dispatch / STALL).
 */
static inline int
vayu_usbmux_handle_vendor_ep0(uint8_t bmRequestType, uint8_t bRequest,
    uint16_t wValue, uint16_t wIndex, uint16_t wLength, uint8_t *out, uint32_t *out_len)
{
	(void)wValue;
	(void)wIndex;
	if (bRequest != VAYU_USBMUX_VENDOR_REQ_MODE) {
		return -1;
	}
	/* Device-to-host vendor query (0xc0, 0x52): reply 0x00 (single-byte OK, no EP0 hang) */
	if (bmRequestType == 0xc0u) {
		if (wLength == 0u) {
			if (out_len != NULL) *out_len = 0u;
			return 0;
		}
		if (out != NULL) {
			out[0] = 0x00u;
		}
		if (out_len != NULL) {
			*out_len = 1u;
		}
		return 1;
	}
	/* Host-to-device vendor select (0x40, 0x52) with no OUT data stage: 0-byte ZLP status ACK */
	if (bmRequestType == 0x40u && wLength == 0u) {
		if (out_len != NULL) {
			*out_len = 0u;
		}
		return 0;
	}
	return -1;
}

/* ---- USBMux v2 Multiplexer Engine ------------------------------------------------------------ */

typedef struct vayu_usbmux_ops {
	/* Open non-blocking TCP connection to 127.0.0.1:dport. Returns 0 on success/EINPROGRESS, <0 on error. */
	int (*connect)(void *ctx, uint32_t slot, uint16_t dport, void **handle_out);
	/* Non-blocking send to socket. Returns VAYU_USBMUX_IO_OK/AGAIN/ERR. */
	int (*send)(void *ctx, uint32_t slot, void *handle, const uint8_t *data, uint32_t len, uint32_t *sent_out);
	/* Non-blocking receive from socket. Returns VAYU_USBMUX_IO_OK/AGAIN/EOF/ERR. */
	int (*recv)(void *ctx, uint32_t slot, void *handle, uint8_t *buf, uint32_t cap, uint32_t *got_out);
	/* Close socket handle cleanly. */
	void (*close)(void *ctx, uint32_t slot, void *handle);
} vayu_usbmux_ops_t;

enum vayu_usbmux_stream_state {
	VAYU_USBMUX_STREAM_FREE = 0,
	VAYU_USBMUX_STREAM_SYN_RCVD = 1,
	VAYU_USBMUX_STREAM_ESTABLISHED = 2,
};

typedef struct vayu_usbmux_stream {
	uint8_t  state;
	uint16_t host_port;
	uint16_t dev_port;
	uint32_t rx_next;               /* Next expected TCP seq from host */
	uint32_t tx_next;               /* Next TCP seq we will send to host */
	uint32_t tx_acked;              /* Highest TCP seq ACKed by host */
	uint32_t peer_win;              /* Host advertised window in bytes (th_win << 8) */
	void    *handle;                /* Opaque socket handle from ops->connect */
	uint32_t sock_tx_len;           /* Buffered bytes awaiting non-blocking socket write */
	uint32_t sock_tx_off;
	uint8_t  sock_tx_buf[VAYU_USBMUX_SOCK_TX_BUF];
} vayu_usbmux_stream_t;

typedef struct vayu_usbmux_tx_pkt {
	uint32_t len;
	uint8_t  data[VAYU_USBMUX_USB_TRB_MAX];
} vayu_usbmux_tx_pkt_t;

typedef struct vayu_usbmux_stats {
	uint64_t rx_bytes;
	uint64_t tx_bytes;
	uint64_t rx_packets;
	uint64_t tx_packets;
	uint64_t bad_packets;
	uint64_t version_handshakes;
	uint64_t setup_packets;
	uint64_t control_packets;
	uint64_t tcp_syns;
	uint64_t tcp_resets_sent;
	uint64_t streams_opened;
	uint64_t streams_closed;
	uint64_t tx_drops;
} vayu_usbmux_stats_t;

typedef struct vayu_usbmux_state {
	vayu_usbmux_ops_t ops;
	void *ctx;

	uint32_t version;               /* 0 until negotiated, then 2 */
	uint16_t tx_seq;                /* Device -> host v2 packet sequence */
	uint16_t rx_seq;                /* Last host -> device v2 packet sequence */
	uint32_t next_isn;              /* Monotonic TCP ISN seed */

	/* Bulk OUT packet reassembly */
	uint32_t rx_have;
	uint32_t rx_need;
	uint8_t  rx_buf[VAYU_USBMUX_RX_BUF_MAX];

	/* Bulk IN packet queue */
	uint32_t tx_head;
	uint32_t tx_count;
	vayu_usbmux_tx_pkt_t tx_ring[VAYU_USBMUX_TX_QUEUE_SLOTS];

	/* Active TCP streams */
	uint32_t active_streams;
	vayu_usbmux_stream_t streams[VAYU_USBMUX_MAX_STREAMS];

	/* Scratch buffer for poll_streams (keeps kernel stack frame < 128 bytes) */
	uint8_t  poll_tmp[VAYU_USBMUX_MAX_TCP_CHUNK];

	vayu_usbmux_stats_t stats;
} vayu_usbmux_state_t;

/* ---- Internal helpers ------------------------------------------------------------------------ */

static inline void
vayu_usbmux_init(vayu_usbmux_state_t *m, const vayu_usbmux_ops_t *ops, void *ctx)
{
	memset(m, 0, sizeof(*m));
	if (ops != NULL) {
		m->ops = *ops;
	}
	m->ctx = ctx;
	m->rx_seq = 0xffffu;
	m->next_isn = 0x10000u;
}

static inline void
vayu_usbmux_stream_release(vayu_usbmux_state_t *m, uint32_t idx)
{
	vayu_usbmux_stream_t *s = &m->streams[idx];

	if (s->state == VAYU_USBMUX_STREAM_FREE) {
		return;
	}
	if (s->handle != NULL && m->ops.close != NULL) {
		m->ops.close(m->ctx, idx, s->handle);
	}
	memset(s, 0, sizeof(*s));
	if (m->active_streams > 0) {
		m->active_streams--;
	}
	m->stats.streams_closed++;
}

static inline void
vayu_usbmux_reset(vayu_usbmux_state_t *m)
{
	for (uint32_t i = 0; i < VAYU_USBMUX_MAX_STREAMS; i++) {
		vayu_usbmux_stream_release(m, i);
	}
	m->version = 0;
	m->tx_seq = 0;
	m->rx_seq = 0xffffu;
	m->rx_have = 0;
	m->rx_need = 0;
	m->tx_head = 0;
	m->tx_count = 0;
}

static inline uint32_t
vayu_usbmux_tx_free_slots(const vayu_usbmux_state_t *m)
{
	return VAYU_USBMUX_TX_QUEUE_SLOTS - m->tx_count;
}

static inline bool
vayu_usbmux_tx_enqueue_raw(vayu_usbmux_state_t *m, const uint8_t *pkt, uint32_t len)
{
	uint32_t tail;

	if (len == 0 || len > VAYU_USBMUX_USB_TRB_MAX || m->tx_count >= VAYU_USBMUX_TX_QUEUE_SLOTS) {
		m->stats.tx_drops++;
		return false;
	}
	tail = (m->tx_head + m->tx_count) % VAYU_USBMUX_TX_QUEUE_SLOTS;
	memcpy(m->tx_ring[tail].data, pkt, len);
	m->tx_ring[tail].len = len;
	m->tx_count++;
	m->stats.tx_packets++;
	m->stats.tx_bytes += len;
	return true;
}

static inline bool
vayu_usbmux_tx_peek(const vayu_usbmux_state_t *m, const uint8_t **data_out, uint32_t *len_out)
{
	if (m->tx_count == 0) {
		return false;
	}
	*data_out = m->tx_ring[m->tx_head].data;
	*len_out = m->tx_ring[m->tx_head].len;
	return true;
}

static inline void
vayu_usbmux_tx_pop(vayu_usbmux_state_t *m)
{
	if (m->tx_count == 0) {
		return;
	}
	m->tx_head = (m->tx_head + 1u) % VAYU_USBMUX_TX_QUEUE_SLOTS;
	m->tx_count--;
}

static inline bool
vayu_usbmux_send_version_reply(vayu_usbmux_state_t *m, bool v2_framed)
{
	uint8_t pkt[VAYU_USBMUX_VER_V2_TOTAL];

	if (!v2_framed) {
		/* Standard usbmuxd initial handshake reply: 8-byte prefix + 12-byte version_header */
		vayu_usbmux_put_be32(pkt + 0, VAYU_USBMUX_PROTO_VERSION);
		vayu_usbmux_put_be32(pkt + 4, VAYU_USBMUX_VER_V1_TOTAL);
		vayu_usbmux_put_be32(pkt + 8, VAYU_USBMUX_VER_MAJOR);
		vayu_usbmux_put_be32(pkt + 12, VAYU_USBMUX_VER_MINOR);
		vayu_usbmux_put_be32(pkt + 16, 0u);
		return vayu_usbmux_tx_enqueue_raw(m, pkt, VAYU_USBMUX_VER_V1_TOTAL);
	}
	/* v2-framed version reply (28 bytes) */
	vayu_usbmux_put_be32(pkt + 0, VAYU_USBMUX_PROTO_VERSION);
	vayu_usbmux_put_be32(pkt + 4, VAYU_USBMUX_VER_V2_TOTAL);
	vayu_usbmux_put_be32(pkt + 8, VAYU_USBMUX_MAGIC);
	vayu_usbmux_put_be16(pkt + 12, m->tx_seq++);
	vayu_usbmux_put_be16(pkt + 14, m->rx_seq);
	vayu_usbmux_put_be32(pkt + 16, VAYU_USBMUX_VER_MAJOR);
	vayu_usbmux_put_be32(pkt + 20, VAYU_USBMUX_VER_MINOR);
	vayu_usbmux_put_be32(pkt + 24, 0u);
	return vayu_usbmux_tx_enqueue_raw(m, pkt, VAYU_USBMUX_VER_V2_TOTAL);
}

static inline bool
vayu_usbmux_send_tcp(vayu_usbmux_state_t *m, uint16_t sport, uint16_t dport,
    uint32_t seq, uint32_t ack, uint8_t flags, uint16_t win_raw,
    const uint8_t *payload, uint32_t payload_len)
{
	uint32_t hdr_len = (m->version >= 2u) ? VAYU_USBMUX_HDR_V2_LEN : VAYU_USBMUX_HDR_V1_LEN;
	uint32_t total = hdr_len + VAYU_USBMUX_TCP_HDR_LEN + payload_len;
	uint32_t tail;
	uint8_t *pkt;
	uint8_t *tcp;

	if (total > VAYU_USBMUX_USB_TRB_MAX || m->tx_count >= VAYU_USBMUX_TX_QUEUE_SLOTS) {
		m->stats.tx_drops++;
		return false;
	}
	tail = (m->tx_head + m->tx_count) % VAYU_USBMUX_TX_QUEUE_SLOTS;
	pkt = m->tx_ring[tail].data;

	vayu_usbmux_put_be32(pkt + 0, VAYU_USBMUX_PROTO_TCP);
	vayu_usbmux_put_be32(pkt + 4, total);
	if (m->version >= 2u) {
		vayu_usbmux_put_be32(pkt + 8, VAYU_USBMUX_MAGIC);
		vayu_usbmux_put_be16(pkt + 12, m->tx_seq++);
		vayu_usbmux_put_be16(pkt + 14, m->rx_seq);
	}

	tcp = pkt + hdr_len;
	vayu_usbmux_put_be16(tcp + 0, sport);
	vayu_usbmux_put_be16(tcp + 2, dport);
	vayu_usbmux_put_be32(tcp + 4, seq);
	vayu_usbmux_put_be32(tcp + 8, ack);
	tcp[12] = (uint8_t)((VAYU_USBMUX_TCP_HDR_LEN / 4u) << 4); /* th_off = 5 (20 bytes) */
	tcp[13] = flags;
	vayu_usbmux_put_be16(tcp + 14, win_raw);
	vayu_usbmux_put_be16(tcp + 16, 0u);     /* checksum unused on Apple USBMux */
	vayu_usbmux_put_be16(tcp + 18, 0u);     /* urgent pointer */

	if (payload_len > 0 && payload != NULL) {
		memcpy(tcp + VAYU_USBMUX_TCP_HDR_LEN, payload, payload_len);
	}
	m->tx_ring[tail].len = total;
	m->tx_count++;
	m->stats.tx_packets++;
	m->stats.tx_bytes += total;
	if ((flags & VAYU_USBMUX_TCP_RST) != 0) {
		m->stats.tcp_resets_sent++;
	}
	return true;
}

static inline int
vayu_usbmux_find_stream(const vayu_usbmux_state_t *m, uint16_t host_port, uint16_t dev_port)
{
	for (uint32_t i = 0; i < VAYU_USBMUX_MAX_STREAMS; i++) {
		if (m->streams[i].state != VAYU_USBMUX_STREAM_FREE &&
		    m->streams[i].host_port == host_port &&
		    m->streams[i].dev_port == dev_port) {
			return (int)i;
		}
	}
	return -1;
}

static inline int
vayu_usbmux_alloc_stream(const vayu_usbmux_state_t *m)
{
	for (uint32_t i = 0; i < VAYU_USBMUX_MAX_STREAMS; i++) {
		if (m->streams[i].state == VAYU_USBMUX_STREAM_FREE) {
			return (int)i;
		}
	}
	return -1;
}

/* Drain any per-stream buffered bytes waiting on a non-blocking loopback socket. */
static inline bool
vayu_usbmux_flush_sock_tx(vayu_usbmux_state_t *m, uint32_t idx)
{
	vayu_usbmux_stream_t *s = &m->streams[idx];

	while (s->sock_tx_len > 0) {
		uint32_t sent = 0;
		int rc;

		if (m->ops.send == NULL) {
			return false;
		}
		rc = m->ops.send(m->ctx, idx, s->handle,
		    s->sock_tx_buf + s->sock_tx_off, s->sock_tx_len, &sent);
		if (rc == VAYU_USBMUX_IO_AGAIN) {
			return true;
		}
		if (rc != VAYU_USBMUX_IO_OK) {
			return false;
		}
		if (sent == 0) {
			return true;
		}
		if (sent > s->sock_tx_len) {
			sent = s->sock_tx_len;
		}
		s->sock_tx_off += sent;
		s->sock_tx_len -= sent;
		if (s->sock_tx_len == 0) {
			s->sock_tx_off = 0;
		}
	}
	return true;
}

static inline uint16_t
vayu_usbmux_stream_win(const vayu_usbmux_stream_t *s)
{
	if (s->sock_tx_len >= VAYU_USBMUX_SOCK_TX_BUF) {
		return 0u;
	}
	if (s->sock_tx_len > 0) {
		uint32_t avail = VAYU_USBMUX_SOCK_TX_BUF - s->sock_tx_len;
		uint16_t scaled = (uint16_t)(avail >> VAYU_USBMUX_WIN_SHIFT);
		return scaled == 0 ? 1u : scaled;
	}
	return VAYU_USBMUX_WIN_ADV_RAW;
}

static inline void
vayu_usbmux_handle_tcp(vayu_usbmux_state_t *m, const uint8_t *tcp, uint32_t tcp_len)
{
	uint16_t sport, dport, host_win;
	uint32_t host_seq, host_ack, data_off, payload_len;
	uint8_t flags;
	const uint8_t *payload;
	int idx;

	if (tcp_len < VAYU_USBMUX_TCP_HDR_LEN) {
		m->stats.bad_packets++;
		return;
	}
	sport = vayu_usbmux_be16(tcp + 0);
	dport = vayu_usbmux_be16(tcp + 2);
	host_seq = vayu_usbmux_be32(tcp + 4);
	host_ack = vayu_usbmux_be32(tcp + 8);
	data_off = ((uint32_t)(tcp[12] >> 4)) * 4u;
	flags = tcp[13];
	host_win = vayu_usbmux_be16(tcp + 14);

	if (data_off < VAYU_USBMUX_TCP_HDR_LEN || data_off > tcp_len) {
		m->stats.bad_packets++;
		return;
	}
	payload = tcp + data_off;
	payload_len = tcp_len - data_off;

	/* SYN: open a new loopback stream to 127.0.0.1:dport */
	if ((flags & VAYU_USBMUX_TCP_SYN) != 0 && (flags & VAYU_USBMUX_TCP_ACK) == 0) {
		void *handle = NULL;
		vayu_usbmux_stream_t *s;
		uint32_t isn;

		m->stats.tcp_syns++;
		if (sport == 0 || dport == 0 || m->ops.connect == NULL) {
			(void)vayu_usbmux_send_tcp(m, dport, sport, 0u, host_seq + 1u,
			    VAYU_USBMUX_TCP_RST | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
			return;
		}
		/* Recycle stale stream on identical port pair if host re-opens it */
		idx = vayu_usbmux_find_stream(m, sport, dport);
		if (idx >= 0) {
			vayu_usbmux_stream_release(m, (uint32_t)idx);
		}
		idx = vayu_usbmux_alloc_stream(m);
		if (idx < 0) {
			(void)vayu_usbmux_send_tcp(m, dport, sport, 0u, host_seq + 1u,
			    VAYU_USBMUX_TCP_RST | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
			return;
		}
		if (m->ops.connect(m->ctx, (uint32_t)idx, dport, &handle) != 0) {
			(void)vayu_usbmux_send_tcp(m, dport, sport, 0u, host_seq + 1u,
			    VAYU_USBMUX_TCP_RST | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
			return;
		}

		s = &m->streams[idx];
		memset(s, 0, sizeof(*s));
		isn = m->next_isn;
		m->next_isn += 0x10001u;
		s->state = VAYU_USBMUX_STREAM_SYN_RCVD;
		s->host_port = sport;
		s->dev_port = dport;
		s->rx_next = host_seq + 1u;
		s->tx_acked = isn;
		s->tx_next = isn + 1u;
		s->peer_win = ((uint32_t)host_win) << VAYU_USBMUX_WIN_SHIFT;
		s->handle = handle;
		m->active_streams++;
		m->stats.streams_opened++;

		(void)vayu_usbmux_send_tcp(m, dport, sport, isn, s->rx_next,
		    VAYU_USBMUX_TCP_SYN | VAYU_USBMUX_TCP_ACK,
		    VAYU_USBMUX_WIN_ADV_RAW, NULL, 0u);
		return;
	}

	idx = vayu_usbmux_find_stream(m, sport, dport);
	if (idx < 0) {
		if ((flags & VAYU_USBMUX_TCP_RST) == 0) {
			uint32_t rst_seq = (flags & VAYU_USBMUX_TCP_ACK) != 0 ? host_ack : 0u;
			uint8_t rst_flags = (flags & VAYU_USBMUX_TCP_ACK) != 0 ?
			    VAYU_USBMUX_TCP_RST : (VAYU_USBMUX_TCP_RST | VAYU_USBMUX_TCP_ACK);
			uint32_t rst_ack = (flags & VAYU_USBMUX_TCP_ACK) != 0 ?
			    0u : (host_seq + payload_len + ((flags & VAYU_USBMUX_TCP_FIN) ? 1u : 0u));
			(void)vayu_usbmux_send_tcp(m, dport, sport, rst_seq, rst_ack,
			    rst_flags, 0u, NULL, 0u);
		}
		return;
	}

	vayu_usbmux_stream_t *s = &m->streams[idx];

	if ((flags & VAYU_USBMUX_TCP_RST) != 0) {
		vayu_usbmux_stream_release(m, (uint32_t)idx);
		return;
	}

	if ((flags & VAYU_USBMUX_TCP_ACK) != 0) {
		if ((int32_t)(host_ack - s->tx_acked) > 0 &&
		    (int32_t)(host_ack - s->tx_next) <= 0) {
			s->tx_acked = host_ack;
		}
		s->peer_win = ((uint32_t)host_win) << VAYU_USBMUX_WIN_SHIFT;
		if (s->state == VAYU_USBMUX_STREAM_SYN_RCVD) {
			s->state = VAYU_USBMUX_STREAM_ESTABLISHED;
		}
	}

	if (payload_len > 0) {
		int32_t diff = (int32_t)(host_seq - s->rx_next);
		const uint8_t *in_ptr = payload;
		uint32_t in_len = payload_len;
		uint32_t accepted = 0;

		if (diff > 0) {
			/* Out-of-order segment ahead of rx_next: send duplicate ACK */
			(void)vayu_usbmux_send_tcp(m, s->dev_port, s->host_port,
			    s->tx_next, s->rx_next, VAYU_USBMUX_TCP_ACK,
			    vayu_usbmux_stream_win(s), NULL, 0u);
			return;
		}
		if (diff < 0) {
			/* Retransmit or partial overlap: skip bytes already accepted */
			uint32_t skip = (uint32_t)(-(int64_t)diff);
			if (skip >= in_len) {
				in_len = 0;
			} else {
				in_ptr += skip;
				in_len -= skip;
			}
		}

		if (in_len > 0) {
			/* First drain any previously staged bytes to preserve ordering */
			if (!vayu_usbmux_flush_sock_tx(m, (uint32_t)idx)) {
				uint16_t sp = s->dev_port, dp = s->host_port;
				uint32_t sn = s->tx_next, rn = s->rx_next;
				vayu_usbmux_stream_release(m, (uint32_t)idx);
				(void)vayu_usbmux_send_tcp(m, sp, dp, sn, rn,
				    VAYU_USBMUX_TCP_RST | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
				return;
			}
			/* Send directly to socket if staging buffer is empty */
			if (s->sock_tx_len == 0 && m->ops.send != NULL) {
				uint32_t sent = 0;
				int rc = m->ops.send(m->ctx, (uint32_t)idx, s->handle,
				    in_ptr, in_len, &sent);
				if (rc == VAYU_USBMUX_IO_ERR) {
					uint16_t sp = s->dev_port, dp = s->host_port;
					uint32_t sn = s->tx_next, rn = s->rx_next;
					vayu_usbmux_stream_release(m, (uint32_t)idx);
					(void)vayu_usbmux_send_tcp(m, sp, dp, sn, rn,
					    VAYU_USBMUX_TCP_RST | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
					return;
				}
				if (rc == VAYU_USBMUX_IO_OK) {
					if (sent > in_len) {
						sent = in_len;
					}
					accepted += sent;
					in_ptr += sent;
					in_len -= sent;
				}
			}
			/* Stage any unsent remainder if room exists in sock_tx_buf */
			if (in_len > 0) {
				if (s->sock_tx_off > 0 && s->sock_tx_len > 0) {
					memmove(s->sock_tx_buf, s->sock_tx_buf + s->sock_tx_off, s->sock_tx_len);
					s->sock_tx_off = 0;
				} else if (s->sock_tx_len == 0) {
					s->sock_tx_off = 0;
				}
				uint32_t room = VAYU_USBMUX_SOCK_TX_BUF - s->sock_tx_len;
				uint32_t stage = in_len < room ? in_len : room;
				if (stage > 0) {
					memcpy(s->sock_tx_buf + s->sock_tx_len, in_ptr, stage);
					s->sock_tx_len += stage;
					accepted += stage;
				}
			}
			s->rx_next += accepted;
		}
		if ((flags & VAYU_USBMUX_TCP_FIN) == 0) {
			(void)vayu_usbmux_send_tcp(m, s->dev_port, s->host_port,
			    s->tx_next, s->rx_next, VAYU_USBMUX_TCP_ACK,
			    vayu_usbmux_stream_win(s), NULL, 0u);
		}
	}

	if ((flags & VAYU_USBMUX_TCP_FIN) != 0) {
		uint16_t sp = s->dev_port, dp = s->host_port;
		uint32_t sn = s->tx_next;
		uint32_t rn = s->rx_next + 1u;

		/* Flush any last staged bytes before closing */
		(void)vayu_usbmux_flush_sock_tx(m, (uint32_t)idx);
		vayu_usbmux_stream_release(m, (uint32_t)idx);
		(void)vayu_usbmux_send_tcp(m, sp, dp, sn, rn,
		    VAYU_USBMUX_TCP_FIN | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
	}
}

static inline void
vayu_usbmux_dispatch_packet(vayu_usbmux_state_t *m, const uint8_t *pkt, uint32_t len)
{
	uint32_t proto;

	if (len < VAYU_USBMUX_HDR_V1_LEN) {
		m->stats.bad_packets++;
		return;
	}
	proto = vayu_usbmux_be32(pkt + 0);
	m->stats.rx_packets++;

	if (proto == VAYU_USBMUX_PROTO_VERSION) {
		bool v2_framed = (len >= VAYU_USBMUX_VER_V2_TOTAL &&
		    vayu_usbmux_be32(pkt + 8) == VAYU_USBMUX_MAGIC);
		uint32_t off = v2_framed ? VAYU_USBMUX_HDR_V2_LEN : VAYU_USBMUX_HDR_V1_LEN;
		uint32_t major;

		if (len < off + VAYU_USBMUX_VER_BODY_LEN) {
			m->stats.bad_packets++;
			return;
		}
		major = vayu_usbmux_be32(pkt + off);
		if (v2_framed) {
			m->rx_seq = vayu_usbmux_be16(pkt + 12);
		}
		if (major >= 2u) {
			m->version = 2u;
			if (!v2_framed) {
				m->tx_seq = 0;
				m->rx_seq = 0xffffu;
			}
		}
		m->stats.version_handshakes++;
		(void)vayu_usbmux_send_version_reply(m, v2_framed);
		return;
	}

	/* All non-version packets use v2 framing (16-byte header with 0xfeedface magic). */
	if (len < VAYU_USBMUX_HDR_V2_LEN) {
		m->stats.bad_packets++;
		return;
	}
	if (vayu_usbmux_be32(pkt + 8) != VAYU_USBMUX_MAGIC) {
		m->stats.bad_packets++;
		return;
	}
	/* Auto-upgrade version if a host jumped straight to valid v2 magic packets */
	if (m->version < 2u) {
		m->version = 2u;
	}
	m->rx_seq = vayu_usbmux_be16(pkt + 12);

	switch (proto) {
	case VAYU_USBMUX_PROTO_CONTROL:
		m->stats.control_packets++;
		return;
	case VAYU_USBMUX_PROTO_SETUP:
		/* usbmuxd resets tx_seq=0, rx_seq=0xFFFF on SETUP; device next tx_seq must be 0. */
		m->tx_seq = 0;
		m->stats.setup_packets++;
		return;
	case VAYU_USBMUX_PROTO_TCP:
		vayu_usbmux_handle_tcp(m, pkt + VAYU_USBMUX_HDR_V2_LEN, len - VAYU_USBMUX_HDR_V2_LEN);
		return;
	default:
		m->stats.bad_packets++;
		return;
	}
}

/*
 * Ingest raw bytes received from USB Bulk OUT (EP3 OUT).
 * Supports arbitrary fragmentation (1 byte..64KB) and coalesced packets.
 */
static inline void
vayu_usbmux_rx_bytes(vayu_usbmux_state_t *m, const uint8_t *data, uint32_t len)
{
	uint32_t at = 0;

	if (data == NULL || len == 0) {
		return;
	}
	m->stats.rx_bytes += len;

	while (at < len) {
		uint32_t avail = len - at;
		uint32_t want;

		if (m->rx_have < VAYU_USBMUX_HDR_V1_LEN) {
			want = VAYU_USBMUX_HDR_V1_LEN - m->rx_have;
			if (avail < want) {
				want = avail;
			}
			memcpy(m->rx_buf + m->rx_have, data + at, want);
			m->rx_have += want;
			at += want;
			if (m->rx_have < VAYU_USBMUX_HDR_V1_LEN) {
				return;
			}

			uint32_t proto = vayu_usbmux_be32(m->rx_buf + 0);
			uint32_t pkt_len = vayu_usbmux_be32(m->rx_buf + 4);
			uint32_t min_len = (proto == VAYU_USBMUX_PROTO_VERSION) ?
			    VAYU_USBMUX_VER_V1_TOTAL : VAYU_USBMUX_HDR_V2_LEN;
			bool valid_proto = (proto == VAYU_USBMUX_PROTO_VERSION ||
			    proto == VAYU_USBMUX_PROTO_CONTROL ||
			    proto == VAYU_USBMUX_PROTO_SETUP ||
			    proto == VAYU_USBMUX_PROTO_TCP);

			if (!valid_proto || pkt_len < min_len || pkt_len > VAYU_USBMUX_RX_BUF_MAX) {
				m->stats.bad_packets++;
				m->rx_have = 0;
				m->rx_need = 0;
				return;
			}
			m->rx_need = pkt_len;
			continue;
		}

		want = m->rx_need - m->rx_have;
		if (avail < want) {
			want = avail;
		}
		memcpy(m->rx_buf + m->rx_have, data + at, want);
		m->rx_have += want;
		at += want;

		if (m->rx_have == m->rx_need) {
			uint32_t complete_len = m->rx_need;
			m->rx_have = 0;
			m->rx_need = 0;
			vayu_usbmux_dispatch_packet(m, m->rx_buf, complete_len);
		}
	}
}

/*
 * Non-blocking poll of all active loopback sockets (called from vayu_usbnet_mux_tick()
 * and after EP3 IN completions). Drains staged socket TX buffers and reads socket RX
 * into chunked USBMux v2 PSH|ACK frames. Returns number of frames/events produced.
 */
static inline uint32_t
vayu_usbmux_poll_streams(vayu_usbmux_state_t *m)
{
	uint32_t work = 0;

	if (m->active_streams == 0) {
		return 0;
	}

	for (uint32_t i = 0; i < VAYU_USBMUX_MAX_STREAMS; i++) {
		vayu_usbmux_stream_t *s = &m->streams[i];

		if (s->state == VAYU_USBMUX_STREAM_FREE) {
			continue;
		}

		/* 1. Flush any staged host->socket bytes */
		if (s->sock_tx_len > 0) {
			uint32_t before = s->sock_tx_len;
			if (!vayu_usbmux_flush_sock_tx(m, i)) {
				uint16_t sp = s->dev_port, dp = s->host_port;
				uint32_t sn = s->tx_next, rn = s->rx_next;
				vayu_usbmux_stream_release(m, i);
				(void)vayu_usbmux_send_tcp(m, sp, dp, sn, rn,
				    VAYU_USBMUX_TCP_RST | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
				work++;
				continue;
			}
			if (s->sock_tx_len < before && vayu_usbmux_tx_free_slots(m) >= 2u) {
				/* Window opened back up: update host */
				(void)vayu_usbmux_send_tcp(m, s->dev_port, s->host_port,
				    s->tx_next, s->rx_next, VAYU_USBMUX_TCP_ACK,
				    vayu_usbmux_stream_win(s), NULL, 0u);
				work++;
			}
		}

		/* 2. Pull socket->host bytes while TX queue & peer window permit */
		if (s->state != VAYU_USBMUX_STREAM_ESTABLISHED || m->ops.recv == NULL) {
			continue;
		}

		/* Bound per-stream burst per pass for fairness across all 16 streams */
		for (uint32_t burst = 0; burst < 4u; burst++) {
			uint32_t in_flight, avail, want, got = 0;
			int rc;

			/* Leave 2 slots of headroom for control/ACK/RST responses */
			if (vayu_usbmux_tx_free_slots(m) <= 2u) {
				break;
			}
			in_flight = s->tx_next - s->tx_acked;
			if (s->peer_win <= in_flight) {
				break;
			}
			avail = s->peer_win - in_flight;
			want = avail < VAYU_USBMUX_MAX_TCP_CHUNK ? avail : VAYU_USBMUX_MAX_TCP_CHUNK;
			if (want == 0) {
				break;
			}

			rc = m->ops.recv(m->ctx, i, s->handle, m->poll_tmp, want, &got);
			if (rc == VAYU_USBMUX_IO_AGAIN) {
				break;
			}
			if (rc == VAYU_USBMUX_IO_EOF) {
				uint16_t sp = s->dev_port, dp = s->host_port;
				uint32_t sn = s->tx_next, rn = s->rx_next;
				vayu_usbmux_stream_release(m, i);
				(void)vayu_usbmux_send_tcp(m, sp, dp, sn, rn,
				    VAYU_USBMUX_TCP_FIN | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
				work++;
				break;
			}
			if (rc != VAYU_USBMUX_IO_OK) {
				uint16_t sp = s->dev_port, dp = s->host_port;
				uint32_t sn = s->tx_next, rn = s->rx_next;
				vayu_usbmux_stream_release(m, i);
				(void)vayu_usbmux_send_tcp(m, sp, dp, sn, rn,
				    VAYU_USBMUX_TCP_RST | VAYU_USBMUX_TCP_ACK, 0u, NULL, 0u);
				work++;
				break;
			}
			if (got == 0) {
				break;
			}
			if (got > want) {
				got = want;
			}
			if (vayu_usbmux_send_tcp(m, s->dev_port, s->host_port,
			    s->tx_next, s->rx_next,
			    VAYU_USBMUX_TCP_PSH | VAYU_USBMUX_TCP_ACK,
			    vayu_usbmux_stream_win(s), m->poll_tmp, got)) {
				s->tx_next += got;
				work++;
			} else {
				break;
			}
		}
	}
	return work;
}

#endif /* _SYS_VAYU_USBMUX_PROTO_H_ */
