/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * Pure C11 + XNU-safe Apple CarPlay protocol engine for POCO X3 Pro (vayu / SM8150).
 *
 * Scope & Honest Architecture Distinction (OEM Head Units vs Lab / Open-Source):
 * -------------------------------------------------------------------------------
 * 1. Real OEM CarPlay Head Units (factory automotive stereos, Pioneer/Alpine/Kenwood):
 *    - The car head unit owns an Apple MFi CP3.0 hardware authentication coprocessor.
 *    - On USB attach, the head unit initially acts as USB Host and sends Apple Vendor
 *      EP0 Control Request bRequest=0x51 (bmRequestType=0x40, wValue=0x01, wIndex=0x00,
 *      wLength=0) asking the iPhone to perform a USB Role Switch to USB Host.
 *    - After role swap, the head unit re-enumerates as a USB Device exposing iAP2
 *      (0xFF/0xF0/0x00) and CDC-NCM (0x02/0x0D + 0x0A). Native iOS `iap2d` then
 *      verifies the head unit's MFi CP3.0 certificate and 19-byte challenge signature
 *      (0xAA00..0xAA03) before bringing up IPv6 link-local (fe80::) + AirPlay RTSP.
 *    - On HakiOS/vayu, true OEM wired CarPlay additionally requires an explicit
 *      `vayu_carplay_otg_swap=1` opt-in plus XHCI host + CDC-NCM host driver support
 *      and native iOS `iap2d` verification. This header NEVER flips DWC3 GCTL.PRTCAPDIR
 *      inside an EP0 callback and NEVER writes PMIC VBUS registers.
 *
 * 2. Open-Source / Lab Receivers (LIVI, carplayd, Autokit/Carlinkit, TCP/RFCOMM lab):
 *    - Can operate over existing USB/usbmux/CDC-ECM/TCP loopback or BT RFCOMM without
 *      performing a DWC3 OTG role swap.
 *    - May opt into an explicit, loud lab-only `nomfi=1` (`--nomfi`) bypass when no
 *      hardware MFi CP3.0 chip is present on the bench.
 *
 * Strict Safety & Opt-In Rules:
 * -----------------------------
 * - `vayu_carplay=0` (default): `vayu_carplay_handle_ep0()` returns -1 with ZERO
 *   side effects.
 * - `vayu_carplay=1` with `vayu_carplay_otg_swap=0` (default): `bRequest=0x51`
 *   returns 0 (0-byte status ACK), sets `role_switch_pending=1`, increments
 *   `role_switch_count`, and leaves `otg_swap_ready=0` (DWC3 GCTL untouched).
 * - `vayu_carplay=1` with `vayu_carplay_otg_swap=1`: signals `otg_swap_ready=1`
 *   for deferred state-machine handling outside EP0; still NEVER touches PMIC VBUS.
 */
#ifndef _SYS_VAYU_CARPLAY_PROTO_H_
#define _SYS_VAYU_CARPLAY_PROTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <string.h>
#endif

/* ---- USB / CarPlay Interface & Vendor Request Constants -------------------------------------- */

#define VAYU_CP_APPLE_VID               0x05acu
#define VAYU_CP_APPLE_PID               0x12a8u

/* Apple Vendor EP0 Request: USB Host Role Switch (CarPlay) */
#define VAYU_CP_VENDOR_REQ_ROLE_SWITCH  0x51u
#define VAYU_CP_ROLE_SWITCH_REQTYPE     0x40u   /* Host-to-device | Vendor | Device */
#define VAYU_CP_ROLE_SWITCH_WVALUE      0x0001u
#define VAYU_CP_ROLE_SWITCH_WINDEX      0x0000u

/* iAP2 USB Interface Descriptor Class Triple (0xFF / 0xF0 / 0x00) */
#define VAYU_CP_IAP2_IFACE_CLASS        0xffu
#define VAYU_CP_IAP2_IFACE_SUBCLASS     0xf0u
#define VAYU_CP_IAP2_IFACE_PROTOCOL     0x00u

/* CDC-NCM USB Interface Descriptor Class Constants (0x02/0x0D ctrl + 0x0A data) */
#define VAYU_CP_CDC_NCM_CTRL_CLASS      0x02u
#define VAYU_CP_CDC_NCM_CTRL_SUBCLASS   0x0du
#define VAYU_CP_CDC_NCM_CTRL_PROTOCOL   0x00u
#define VAYU_CP_CDC_NCM_DATA_CLASS      0x0au
#define VAYU_CP_CDC_NCM_DATA_SUBCLASS   0x00u
#define VAYU_CP_CDC_NCM_DATA_PROTO_NCM  0x01u

/* Standard CarPlay / AirPlay / Bonjour ports & service names */
#define VAYU_CP_PORT_AIRPLAY            7000u
#define VAYU_CP_PORT_CARPLAY_CTRL       7001u
#define VAYU_CP_PORT_RAOP               7000u

#define VAYU_CP_SVC_AIRPLAY             "_airplay._tcp.local."
#define VAYU_CP_SVC_CARPLAY_CTRL        "_carplay-ctrl._tcp.local."
#define VAYU_CP_SVC_RAOP                "_raop._tcp.local."

/* ---- Sysctl ABI State Struct (shared between kernel & userland) ------------------------------ */

#define VAYU_CP_SYSCTL_VERSION          1u
#define VAYU_CP_FLAG_GCTL_UNTOUCHED     (1u << 0)
#define VAYU_CP_FLAG_PMIC_UNTOUCHED     (1u << 1)

typedef struct vayu_cp_sysctl_state {
	uint32_t version;
	uint32_t size;
	uint32_t enabled;               /* vayu_carplay=1 */
	uint32_t otg_swap_enabled;      /* vayu_carplay_otg_swap=1 */
	uint32_t role_switch_pending;   /* 1 after bRequest=0x51 ACK */
	uint32_t otg_swap_ready;        /* 1 only if enabled && otg_swap_enabled && pending */
	uint64_t role_switch_count;     /* cumulative bRequest=0x51 ACKs */
	uint64_t vendor_req_ignored;    /* non-matching or disabled EP0 calls */
	uint32_t link_state;            /* vayu_cp_link_state_t snapshot */
	uint32_t flags;                 /* VAYU_CP_FLAG_* safety invariants */
} vayu_cp_sysctl_state_t;

_Static_assert(sizeof(vayu_cp_sysctl_state_t) == 48u, "vayu_cp_sysctl_state_t ABI size");

/* ---- EP0 State & Apple Vendor bRequest=0x51 Handler ------------------------------------------ */

typedef struct vayu_cp_ep0_state {
	uint32_t enabled;               /* 0 by default (vayu_carplay=0) */
	uint32_t otg_swap_enabled;      /* 0 by default (vayu_carplay_otg_swap=0) */
	uint32_t role_switch_pending;   /* set atomically on 0x51 when enabled */
	uint32_t otg_swap_ready;        /* set ONLY if otg_swap_enabled == 1 */
	uint64_t role_switch_count;     /* monotonic count of accepted 0x51 requests */
	uint64_t vendor_req_ignored;    /* count of rejected/unhandled calls while enabled */
} vayu_cp_ep0_state_t;

static inline void
vayu_cp_ep0_init(vayu_cp_ep0_state_t *st, bool enabled, bool otg_swap_enabled)
{
	if (st == NULL) {
		return;
	}
	memset(st, 0, sizeof(*st));
	st->enabled = enabled ? 1u : 0u;
	st->otg_swap_enabled = (enabled && otg_swap_enabled) ? 1u : 0u;
}

static inline void
vayu_cp_ep0_reset_pending(vayu_cp_ep0_state_t *st)
{
	if (st == NULL) {
		return;
	}
	__atomic_store_n(&st->role_switch_pending, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&st->otg_swap_ready, 0u, __ATOMIC_RELEASE);
}

/*
 * Handle Apple CarPlay Vendor EP0 Control Request bRequest=0x51:
 *   bmRequestType=0x40, bRequest=0x51, wValue=0x0001, wIndex=0x0000, wLength=0.
 *
 * Returns:
 *   -1 when vayu_carplay=0 (ZERO side effects) or request does not match 0x51.
 *    0 when vayu_carplay=1 and request matches (0-byte status-stage ACK).
 *
 * Safety invariant: NEVER writes DWC3 GCTL.PRTCAPDIR and NEVER touches PMIC VBUS.
 */
static inline int
vayu_carplay_handle_ep0(vayu_cp_ep0_state_t *st, uint8_t bmRequestType, uint8_t bRequest,
    uint16_t wValue, uint16_t wIndex, uint16_t wLength, uint8_t *out, uint32_t *out_len)
{
	(void)out;

	/* Strict default-off isolation: zero state mutations when disabled. */
	if (st == NULL || __atomic_load_n(&st->enabled, __ATOMIC_ACQUIRE) == 0u) {
		return -1;
	}

	if (bmRequestType != VAYU_CP_ROLE_SWITCH_REQTYPE ||
	    bRequest != VAYU_CP_VENDOR_REQ_ROLE_SWITCH ||
	    wValue != VAYU_CP_ROLE_SWITCH_WVALUE ||
	    wIndex != VAYU_CP_ROLE_SWITCH_WINDEX ||
	    wLength != 0u) {
		__atomic_fetch_add(&st->vendor_req_ignored, 1u, __ATOMIC_RELAXED);
		return -1;
	}

	__atomic_store_n(&st->role_switch_pending, 1u, __ATOMIC_RELEASE);
	__atomic_fetch_add(&st->role_switch_count, 1u, __ATOMIC_RELAXED);
	if (__atomic_load_n(&st->otg_swap_enabled, __ATOMIC_ACQUIRE) != 0u) {
		__atomic_store_n(&st->otg_swap_ready, 1u, __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&st->otg_swap_ready, 0u, __ATOMIC_RELEASE);
	}
	if (out_len != NULL) {
		*out_len = 0u;
	}
	return 0;
}

/* ---- USB Interface Descriptor Match Helpers -------------------------------------------------- */

static inline bool
vayu_cp_match_iap2_iface(uint8_t iface_class, uint8_t iface_subclass, uint8_t iface_protocol)
{
	return iface_class == VAYU_CP_IAP2_IFACE_CLASS &&
	       iface_subclass == VAYU_CP_IAP2_IFACE_SUBCLASS &&
	       iface_protocol == VAYU_CP_IAP2_IFACE_PROTOCOL;
}

static inline bool
vayu_cp_match_cdc_ncm_ctrl(uint8_t iface_class, uint8_t iface_subclass)
{
	return iface_class == VAYU_CP_CDC_NCM_CTRL_CLASS &&
	       iface_subclass == VAYU_CP_CDC_NCM_CTRL_SUBCLASS;
}

static inline bool
vayu_cp_match_cdc_ncm_data(uint8_t iface_class, uint8_t iface_subclass)
{
	return iface_class == VAYU_CP_CDC_NCM_DATA_CLASS &&
	       iface_subclass == VAYU_CP_CDC_NCM_DATA_SUBCLASS;
}

/* ---- Big-Endian Wire Helpers ----------------------------------------------------------------- */

static inline uint16_t
vayu_cp_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void
vayu_cp_put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline uint16_t
vayu_cp_le16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[1] << 8) | (uint16_t)p[0]);
}

static inline void
vayu_cp_put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)(v >> 8);
}

/* ---- iAP2 Link Layer (0xFF 0x5A) Constants & Checksums --------------------------------------- */

#define VAYU_CP_IAP2_SYNC0              0xffu
#define VAYU_CP_IAP2_SYNC1              0x5au
#define VAYU_CP_IAP2_HDR_LEN            9u
#define VAYU_CP_IAP2_MAX_PKT            2048u
#define VAYU_CP_IAP2_MAX_PAYLOAD        (VAYU_CP_IAP2_MAX_PKT - VAYU_CP_IAP2_HDR_LEN - 1u)
#define VAYU_CP_IAP2_TX_SLOTS           16u

/* Link Control Byte Flags */
#define VAYU_CP_CTRL_SYN                0x80u
#define VAYU_CP_CTRL_ACK                0x40u
#define VAYU_CP_CTRL_EAK                0x20u
#define VAYU_CP_CTRL_RST                0x10u
#define VAYU_CP_CTRL_SLP                0x08u

/* Default Session IDs */
#define VAYU_CP_SESS_LINK               0x00u
#define VAYU_CP_SESS_CONTROL            0x0au
#define VAYU_CP_SESS_TYPE_CONTROL       0x00u
#define VAYU_CP_SESS_VER_CONTROL        0x01u

/* Control Session Message Framing (0x40 0x40) */
#define VAYU_CP_CTL_MAGIC0              0x40u
#define VAYU_CP_CTL_MAGIC1              0x40u
#define VAYU_CP_CTL_HDR_LEN             6u
#define VAYU_CP_TLV_HDR_LEN             4u

/* iAP2 Control Session Message IDs */
#define VAYU_CP_MSG_START_IDENT         0x1d00u
#define VAYU_CP_MSG_IDENT_INFO          0x1d01u
#define VAYU_CP_MSG_IDENT_ACCEPTED      0x1d02u
#define VAYU_CP_MSG_IDENT_REJECTED      0x1d03u

#define VAYU_CP_MSG_REQ_AUTH_CERT       0xaa00u
#define VAYU_CP_MSG_AUTH_CERT           0xaa01u
#define VAYU_CP_MSG_REQ_AUTH_CHALLENGE  0xaa02u
#define VAYU_CP_MSG_AUTH_RESPONSE       0xaa03u
#define VAYU_CP_MSG_AUTH_FAILED         0xaa04u
#define VAYU_CP_MSG_AUTH_SUCCEEDED      0xaa05u

#define VAYU_CP_MSG_START_HID           0x6800u
#define VAYU_CP_MSG_DEV_HID_REPORT      0x6801u
#define VAYU_CP_MSG_ACC_HID_REPORT      0x6802u
#define VAYU_CP_MSG_STOP_HID            0x6803u

/* Authentication TLV parameter IDs & challenge length */
#define VAYU_CP_AUTH_PARAM_CERT         0x0000u
#define VAYU_CP_AUTH_PARAM_CHALLENGE    0x0000u
#define VAYU_CP_AUTH_PARAM_RESPONSE     0x0000u
#define VAYU_CP_AUTH_CHALLENGE_LEN      19u
#define VAYU_CP_AUTH_MIN_CERT_LEN       16u
#define VAYU_CP_AUTH_MIN_RESP_LEN       16u

/* Identification TLV parameter IDs */
#define VAYU_CP_IDENT_NAME              0x0000u
#define VAYU_CP_IDENT_MODEL             0x0001u
#define VAYU_CP_IDENT_MANUFACTURER      0x0002u
#define VAYU_CP_IDENT_SERIAL            0x0003u
#define VAYU_CP_IDENT_FW_VER            0x0004u
#define VAYU_CP_IDENT_HW_VER            0x0005u
#define VAYU_CP_IDENT_MSGS_SENT         0x0006u
#define VAYU_CP_IDENT_MSGS_RECV         0x0007u
#define VAYU_CP_IDENT_POWER_CAP         0x0008u
#define VAYU_CP_IDENT_MAX_CURRENT       0x0009u
#define VAYU_CP_IDENT_CUR_LANG          0x000cu
#define VAYU_CP_IDENT_SUP_LANG          0x000du
#define VAYU_CP_IDENT_USB_HOST_COMP     0x0010u
#define VAYU_CP_IDENT_HID_COMP          0x0012u
#define VAYU_CP_IDENT_DISPLAY_W         0x0100u
#define VAYU_CP_IDENT_DISPLAY_H         0x0101u
#define VAYU_CP_IDENT_IPV6_LL           0x0102u
#define VAYU_CP_IDENT_AUDIO_FMT         0x0103u

/* Two's-complement checksum over data[0..len-1]: (sum + cksum) & 0xFF == 0 */
static inline uint8_t
vayu_cp_cksum(const uint8_t *data, uint32_t len)
{
	uint32_t sum = 0u;

	for (uint32_t i = 0u; i < len; i++) {
		sum += data[i];
	}
	return (uint8_t)((0u - sum) & 0xffu);
}

static inline bool
vayu_cp_cksum_ok(const uint8_t *data, uint32_t len)
{
	uint32_t sum = 0u;

	if (data == NULL || len == 0u) {
		return false;
	}
	for (uint32_t i = 0u; i < len; i++) {
		sum += data[i];
	}
	return (sum & 0xffu) == 0u;
}

typedef struct vayu_cp_iap2_pkt {
	uint16_t packet_len;
	uint8_t  ctrl;
	uint8_t  seq;
	uint8_t  ack;
	uint8_t  session_id;
	uint16_t payload_len;
	const uint8_t *payload;
} vayu_cp_iap2_pkt_t;

/*
 * Build a complete iAP2 Link Layer packet into out[0..cap-1].
 * Returns total packet length (>= 9), or 0 on error/overflow.
 */
static inline uint32_t
vayu_cp_iap2_build(uint8_t *out, uint32_t cap, uint8_t ctrl, uint8_t seq, uint8_t ack,
    uint8_t session_id, const uint8_t *payload, uint16_t payload_len)
{
	uint32_t total;

	if (out == NULL) {
		return 0u;
	}
	if (payload_len > 0u && payload == NULL) {
		return 0u;
	}
	if (payload_len > VAYU_CP_IAP2_MAX_PAYLOAD) {
		return 0u;
	}
	total = VAYU_CP_IAP2_HDR_LEN + (payload_len > 0u ? ((uint32_t)payload_len + 1u) : 0u);
	if (total > cap || total > VAYU_CP_IAP2_MAX_PKT) {
		return 0u;
	}

	out[0] = VAYU_CP_IAP2_SYNC0;
	out[1] = VAYU_CP_IAP2_SYNC1;
	vayu_cp_put_be16(out + 2, (uint16_t)total);
	out[4] = ctrl;
	out[5] = seq;
	out[6] = ack;
	out[7] = session_id;
	out[8] = vayu_cp_cksum(out, 8u);

	if (payload_len > 0u) {
		memcpy(out + VAYU_CP_IAP2_HDR_LEN, payload, payload_len);
		out[VAYU_CP_IAP2_HDR_LEN + payload_len] = vayu_cp_cksum(payload, payload_len);
	}
	return total;
}

/*
 * Validate and parse a complete iAP2 Link Layer packet in buf[0..len-1].
 * Returns true if sync, length, header checksum, and (if present) payload checksum all pass.
 */
static inline bool
vayu_cp_iap2_parse(const uint8_t *buf, uint32_t len, vayu_cp_iap2_pkt_t *out)
{
	uint16_t pkt_len;

	if (buf == NULL || out == NULL || len < VAYU_CP_IAP2_HDR_LEN) {
		return false;
	}
	if (buf[0] != VAYU_CP_IAP2_SYNC0 || buf[1] != VAYU_CP_IAP2_SYNC1) {
		return false;
	}
	pkt_len = vayu_cp_be16(buf + 2);
	if (pkt_len < VAYU_CP_IAP2_HDR_LEN || pkt_len == (VAYU_CP_IAP2_HDR_LEN + 1u) ||
	    pkt_len > VAYU_CP_IAP2_MAX_PKT || pkt_len > len) {
		return false;
	}
	if (!vayu_cp_cksum_ok(buf, VAYU_CP_IAP2_HDR_LEN)) {
		return false;
	}
	if (pkt_len > VAYU_CP_IAP2_HDR_LEN) {
		uint32_t plen_with_ck = (uint32_t)pkt_len - VAYU_CP_IAP2_HDR_LEN;
		if (!vayu_cp_cksum_ok(buf + VAYU_CP_IAP2_HDR_LEN, plen_with_ck)) {
			return false;
		}
		out->payload = buf + VAYU_CP_IAP2_HDR_LEN;
		out->payload_len = (uint16_t)(plen_with_ck - 1u);
	} else {
		out->payload = NULL;
		out->payload_len = 0u;
	}
	out->packet_len = pkt_len;
	out->ctrl = buf[4];
	out->seq = buf[5];
	out->ack = buf[6];
	out->session_id = buf[7];
	return true;
}

/* ---- Control Session (0x40 0x40) Builder & TLV Parser ---------------------------------------- */

typedef struct vayu_cp_ctl_builder {
	uint8_t *buf;
	uint32_t cap;
	uint32_t len;
	bool     overflow;
} vayu_cp_ctl_builder_t;

static inline void
vayu_cp_ctl_begin(vayu_cp_ctl_builder_t *b, uint8_t *buf, uint32_t cap, uint16_t msg_id)
{
	b->buf = buf;
	b->cap = cap;
	b->len = 0u;
	b->overflow = false;
	if (buf == NULL || cap < VAYU_CP_CTL_HDR_LEN) {
		b->overflow = true;
		return;
	}
	buf[0] = VAYU_CP_CTL_MAGIC0;
	buf[1] = VAYU_CP_CTL_MAGIC1;
	vayu_cp_put_be16(buf + 2, VAYU_CP_CTL_HDR_LEN);
	vayu_cp_put_be16(buf + 4, msg_id);
	b->len = VAYU_CP_CTL_HDR_LEN;
}

static inline bool
vayu_cp_ctl_add_tlv(vayu_cp_ctl_builder_t *b, uint16_t param_id, const void *val, uint16_t val_len)
{
	uint32_t tlv_len;

	if (b == NULL || b->overflow) {
		return false;
	}
	if (val_len > 0u && val == NULL) {
		b->overflow = true;
		return false;
	}
	tlv_len = VAYU_CP_TLV_HDR_LEN + (uint32_t)val_len;
	if (tlv_len > 0xffffu || b->len + tlv_len > b->cap || b->len + tlv_len > 0xffffu) {
		b->overflow = true;
		return false;
	}
	vayu_cp_put_be16(b->buf + b->len + 0u, (uint16_t)tlv_len);
	vayu_cp_put_be16(b->buf + b->len + 2u, param_id);
	if (val_len > 0u) {
		memcpy(b->buf + b->len + VAYU_CP_TLV_HDR_LEN, val, val_len);
	}
	b->len += tlv_len;
	return true;
}

static inline bool
vayu_cp_ctl_add_u16(vayu_cp_ctl_builder_t *b, uint16_t param_id, uint16_t v)
{
	uint8_t tmp[2];
	vayu_cp_put_be16(tmp, v);
	return vayu_cp_ctl_add_tlv(b, param_id, tmp, 2u);
}

static inline bool
vayu_cp_ctl_add_str(vayu_cp_ctl_builder_t *b, uint16_t param_id, const char *s)
{
	size_t slen;

	if (s == NULL) {
		return false;
	}
	slen = strlen(s);
	if (slen + 1u > 0xfffbu) {
		if (b != NULL) {
			b->overflow = true;
		}
		return false;
	}
	/* iAP2 UTF-8 string TLVs include trailing NUL terminator */
	return vayu_cp_ctl_add_tlv(b, param_id, s, (uint16_t)(slen + 1u));
}

static inline uint16_t
vayu_cp_ctl_finish(vayu_cp_ctl_builder_t *b)
{
	if (b == NULL || b->overflow || b->len < VAYU_CP_CTL_HDR_LEN || b->len > 0xffffu) {
		return 0u;
	}
	vayu_cp_put_be16(b->buf + 2, (uint16_t)b->len);
	return (uint16_t)b->len;
}

typedef struct vayu_cp_ctl_msg {
	uint16_t msg_len;
	uint16_t msg_id;
	const uint8_t *tlvs;
	uint16_t tlvs_len;
} vayu_cp_ctl_msg_t;

typedef struct vayu_cp_tlv {
	uint16_t param_id;
	uint16_t val_len;
	const uint8_t *val;
} vayu_cp_tlv_t;

static inline bool
vayu_cp_ctl_parse(const uint8_t *buf, uint32_t len, vayu_cp_ctl_msg_t *out)
{
	uint16_t mlen;

	if (buf == NULL || out == NULL || len < VAYU_CP_CTL_HDR_LEN) {
		return false;
	}
	if (buf[0] != VAYU_CP_CTL_MAGIC0 || buf[1] != VAYU_CP_CTL_MAGIC1) {
		return false;
	}
	mlen = vayu_cp_be16(buf + 2);
	if (mlen < VAYU_CP_CTL_HDR_LEN || (uint32_t)mlen > len) {
		return false;
	}
	out->msg_len = mlen;
	out->msg_id = vayu_cp_be16(buf + 4);
	out->tlvs = buf + VAYU_CP_CTL_HDR_LEN;
	out->tlvs_len = (uint16_t)(mlen - VAYU_CP_CTL_HDR_LEN);
	return true;
}

/*
 * Iterate TLVs inside a parsed Control Session message.
 * Initialize *cursor = 0 before first call. Returns true for each valid TLV,
 * false at end or on malformed/truncated TLV (sets *malformed if non-NULL).
 */
static inline bool
vayu_cp_ctl_next_tlv(const vayu_cp_ctl_msg_t *msg, uint16_t *cursor, vayu_cp_tlv_t *tlv, bool *malformed)
{
	uint16_t pos;
	uint16_t tlv_len;

	if (malformed != NULL) {
		*malformed = false;
	}
	if (msg == NULL || cursor == NULL || tlv == NULL) {
		return false;
	}
	pos = *cursor;
	if (pos >= msg->tlvs_len) {
		return false;
	}
	if ((uint32_t)msg->tlvs_len - (uint32_t)pos < VAYU_CP_TLV_HDR_LEN) {
		if (malformed != NULL) {
			*malformed = true;
		}
		return false;
	}
	tlv_len = vayu_cp_be16(msg->tlvs + pos);
	if (tlv_len < VAYU_CP_TLV_HDR_LEN || (uint32_t)pos + (uint32_t)tlv_len > (uint32_t)msg->tlvs_len) {
		if (malformed != NULL) {
			*malformed = true;
		}
		return false;
	}
	tlv->param_id = vayu_cp_be16(msg->tlvs + pos + 2u);
	tlv->val_len = (uint16_t)(tlv_len - VAYU_CP_TLV_HDR_LEN);
	tlv->val = (tlv->val_len > 0u) ? (msg->tlvs + pos + VAYU_CP_TLV_HDR_LEN) : NULL;
	*cursor = (uint16_t)(pos + tlv_len);
	return true;
}

/* ---- RFC 4291 EUI-64 IPv6 Link-Local (fe80::) Helper ----------------------------------------- */

static inline void
vayu_cp_mac_to_ipv6_ll(const uint8_t mac[6], uint8_t ipv6_out[16])
{
	if (mac == NULL || ipv6_out == NULL) {
		return;
	}
	memset(ipv6_out, 0, 16u);
	ipv6_out[0] = 0xfeu;
	ipv6_out[1] = 0x80u;
	/* RFC 4291 Appendix A: Modified EUI-64 (flip universal/local bit 1 of byte 0, insert ff:fe) */
	ipv6_out[8]  = (uint8_t)(mac[0] ^ 0x02u);
	ipv6_out[9]  = mac[1];
	ipv6_out[10] = mac[2];
	ipv6_out[11] = 0xffu;
	ipv6_out[12] = 0xfeu;
	ipv6_out[13] = mac[3];
	ipv6_out[14] = mac[4];
	ipv6_out[15] = mac[5];
}

/* Freestanding lowercase hex formatter for fe80::xxxx:xxxx:xxxx:xxxx (RFC 5952 compliant). */
static inline uint32_t
vayu_cp_format_ipv6_ll(const uint8_t mac[6], char *out, uint32_t cap)
{
	static const char hex[] = "0123456789abcdef";
	uint8_t ip[16];
	char tmp[40];
	uint32_t pos = 0u;

	if (mac == NULL || out == NULL || cap == 0u) {
		return 0u;
	}
	vayu_cp_mac_to_ipv6_ll(mac, ip);

	tmp[pos++] = 'f';
	tmp[pos++] = 'e';
	tmp[pos++] = '8';
	tmp[pos++] = '0';
	tmp[pos++] = ':';
	tmp[pos++] = ':';

	for (uint32_t g = 4u; g < 8u; g++) {
		uint16_t word = vayu_cp_be16(ip + g * 2u);
		bool started = false;

		if (g > 4u) {
			tmp[pos++] = ':';
		}
		for (int shift = 12; shift >= 0; shift -= 4) {
			uint8_t nib = (uint8_t)((word >> shift) & 0x0fu);
			if (nib != 0u || started || shift == 0) {
				tmp[pos++] = hex[nib];
				started = true;
			}
		}
	}
	tmp[pos] = '\0';
	if (pos + 1u > cap) {
		return 0u;
	}
	memcpy(out, tmp, pos + 1u);
	return pos;
}

/* ---- Bonjour / mDNS Service Record Formatters ------------------------------------------------ */

static inline uint32_t
vayu_cp_str_append(char *out, uint32_t cap, uint32_t pos, const char *s)
{
	if (out == NULL || s == NULL || cap == 0u || pos >= cap) {
		return cap;
	}
	while (*s != '\0') {
		if (pos + 1u >= cap) {
			return cap;
		}
		out[pos++] = *s++;
	}
	out[pos] = '\0';
	return pos;
}

static inline uint32_t
vayu_cp_u32_append(char *out, uint32_t cap, uint32_t pos, uint32_t v)
{
	char rev[16];
	uint32_t n = 0u;

	if (out == NULL || cap == 0u || pos >= cap) {
		return cap;
	}
	do {
		rev[n++] = (char)('0' + (v % 10u));
		v /= 10u;
	} while (v != 0u && n < sizeof(rev));

	while (n > 0u) {
		if (pos + 1u >= cap) {
			return cap;
		}
		out[pos++] = rev[--n];
	}
	out[pos] = '\0';
	return pos;
}

static inline uint32_t
vayu_cp_format_mac_colon(const uint8_t mac[6], char out[18])
{
	static const char hex[] = "0123456789ABCDEF";
	uint32_t pos = 0u;

	if (mac == NULL || out == NULL) {
		return 0u;
	}
	for (uint32_t i = 0u; i < 6u; i++) {
		if (i > 0u) {
			out[pos++] = ':';
		}
		out[pos++] = hex[(mac[i] >> 4) & 0x0fu];
		out[pos++] = hex[mac[i] & 0x0fu];
	}
	out[pos] = '\0';
	return pos;
}

/*
 * Format a Bonjour / DNS-SD service advertisement descriptor string:
 *   "<instance>.<service> port=<port> target=<ipv6_ll> deviceid=<MAC> features=<hex>"
 * Supported standard service types:
 *   VAYU_CP_SVC_AIRPLAY ("_airplay._tcp.local.", default port 7000)
 *   VAYU_CP_SVC_CARPLAY_CTRL ("_carplay-ctrl._tcp.local.")
 *   VAYU_CP_SVC_RAOP ("_raop._tcp.local.")
 * Returns length written (excluding NUL), or 0 on insufficient cap / invalid args.
 */
static inline uint32_t
vayu_cp_format_bonjour_record(const char *instance, const char *service, uint16_t port,
    const uint8_t mac[6], uint32_t width, uint32_t height, char *out, uint32_t cap)
{
	char mac_str[18];
	char ip6_str[40];
	uint32_t pos = 0u;

	if (instance == NULL || service == NULL || mac == NULL || out == NULL || cap < 32u) {
		return 0u;
	}
	if (vayu_cp_format_mac_colon(mac, mac_str) == 0u ||
	    vayu_cp_format_ipv6_ll(mac, ip6_str, sizeof(ip6_str)) == 0u) {
		return 0u;
	}

	pos = vayu_cp_str_append(out, cap, pos, instance);
	pos = vayu_cp_str_append(out, cap, pos, ".");
	pos = vayu_cp_str_append(out, cap, pos, service);
	pos = vayu_cp_str_append(out, cap, pos, " port=");
	pos = vayu_cp_u32_append(out, cap, pos, port);
	pos = vayu_cp_str_append(out, cap, pos, " ip6=");
	pos = vayu_cp_str_append(out, cap, pos, ip6_str);
	pos = vayu_cp_str_append(out, cap, pos, " deviceid=");
	pos = vayu_cp_str_append(out, cap, pos, mac_str);
	if (width > 0u && height > 0u) {
		pos = vayu_cp_str_append(out, cap, pos, " display=");
		pos = vayu_cp_u32_append(out, cap, pos, width);
		pos = vayu_cp_str_append(out, cap, pos, "x");
		pos = vayu_cp_u32_append(out, cap, pos, height);
	}
	if (pos >= cap) {
		out[0] = '\0';
		return 0u;
	}
	return pos;
}

/* Append one DNS-SD RFC 6763 length-prefixed TXT entry ("key=val"). */
static inline uint32_t
vayu_cp_dns_txt_append(uint8_t *buf, uint32_t cap, uint32_t off, const char *kv)
{
	size_t kv_len;

	if (buf == NULL || kv == NULL) {
		return 0u;
	}
	kv_len = strlen(kv);
	if (kv_len == 0u || kv_len > 255u || off + 1u + kv_len > cap) {
		return 0u;
	}
	buf[off] = (uint8_t)kv_len;
	memcpy(buf + off + 1u, kv, kv_len);
	return off + 1u + (uint32_t)kv_len;
}

/* ---- Reverse HID Touch Normalizer (matches struct hakios_touch in hakios.input.h) ------------ */

#define VAYU_CP_TOUCH_DOWN              1u
#define VAYU_CP_TOUCH_MOVE              2u
#define VAYU_CP_TOUCH_UP                3u
#define VAYU_CP_TOUCH_MAX_COORD         65535u
#define VAYU_CP_TOUCH_MAX_FINGERS       10u

/* Binary-compatible with struct hakios_touch (/dev/hakios-touch). */
typedef struct vayu_cp_touch_ev {
	uint64_t time;
	uint32_t type;      /* VAYU_CP_TOUCH_DOWN / MOVE / UP */
	uint32_t finger;    /* 0..9 */
	uint32_t x;         /* 0..65535 */
	uint32_t y;         /* 0..65535 */
} vayu_cp_touch_ev_t;

_Static_assert(sizeof(vayu_cp_touch_ev_t) == 24u, "vayu_cp_touch_ev_t must match struct hakios_touch (24B)");

static inline uint32_t
vayu_cp_clamp_scale_coord(int32_t raw, uint32_t max_dim)
{
	uint64_t clamped;
	uint64_t scaled;

	if (raw <= 0 || max_dim == 0u) {
		return 0u;
	}
	clamped = (uint64_t)(uint32_t)raw;
	if (clamped >= (uint64_t)max_dim) {
		return VAYU_CP_TOUCH_MAX_COORD;
	}
	scaled = (clamped * (uint64_t)VAYU_CP_TOUCH_MAX_COORD + ((uint64_t)max_dim / 2u)) / (uint64_t)max_dim;
	if (scaled > (uint64_t)VAYU_CP_TOUCH_MAX_COORD) {
		scaled = (uint64_t)VAYU_CP_TOUCH_MAX_COORD;
	}
	return (uint32_t)scaled;
}

/*
 * Normalize head-unit touch coordinates (raw_x in [0..max_w], raw_y in [0..max_h])
 * into bounds-clamped 0..65535 struct vayu_cp_touch_ev (hakios_touch ABI).
 */
static inline bool
vayu_cp_normalize_touch(int32_t raw_x, int32_t raw_y, uint32_t max_w, uint32_t max_h,
    uint32_t finger, uint32_t type, uint64_t time, vayu_cp_touch_ev_t *out)
{
	if (out == NULL || max_w == 0u || max_h == 0u) {
		return false;
	}
	if (type < VAYU_CP_TOUCH_DOWN || type > VAYU_CP_TOUCH_UP) {
		return false;
	}
	if (finger >= VAYU_CP_TOUCH_MAX_FINGERS) {
		finger = VAYU_CP_TOUCH_MAX_FINGERS - 1u;
	}
	out->time = time;
	out->type = type;
	out->finger = finger;
	out->x = vayu_cp_clamp_scale_coord(raw_x, max_w);
	out->y = vayu_cp_clamp_scale_coord(raw_y, max_h);
	return true;
}

/*
 * Decode compact 6-byte reverse HID touch report:
 *   [0] report_id (0x01)
 *   [1] bits 0..1: touch phase (1=DOWN, 2=MOVE, 3=UP), bits 4..7: finger id (0..9)
 *   [2..3] little-endian uint16_t raw_x
 *   [4..5] little-endian uint16_t raw_y
 */
static inline bool
vayu_cp_decode_hid_touch(const uint8_t *report, uint32_t report_len, uint32_t max_w, uint32_t max_h,
    uint64_t time, vayu_cp_touch_ev_t *out)
{
	uint32_t phase;
	uint32_t finger;
	int32_t rx, ry;

	if (report == NULL || report_len < 6u || report[0] != 0x01u) {
		return false;
	}
	phase = (uint32_t)(report[1] & 0x03u);
	finger = (uint32_t)((report[1] >> 4) & 0x0fu);
	rx = (int32_t)vayu_cp_le16(report + 2);
	ry = (int32_t)vayu_cp_le16(report + 4);
	return vayu_cp_normalize_touch(rx, ry, max_w, max_h, finger, phase, time, out);
}

/* ---- Complete iAP2 Link + CarPlay Handshake State Machine ------------------------------------ */

typedef enum vayu_cp_link_state {
	CP_LINK_DETACHED  = 0,
	CP_LINK_SYN_SENT  = 1,
	CP_LINK_SYN_ACKED = 2,
	CP_LINK_IDENTIFY  = 3,
	CP_LINK_AUTH      = 4,
	CP_LINK_READY     = 5,
	CP_LINK_TEARDOWN  = 6,
} vayu_cp_link_state_t;

typedef struct vayu_cp_tx_pkt {
	uint16_t len;
	uint8_t  data[VAYU_CP_IAP2_MAX_PKT];
} vayu_cp_tx_pkt_t;

typedef struct vayu_cp_stats {
	uint64_t rx_bytes;
	uint64_t rx_packets;
	uint64_t tx_packets;
	uint64_t resync_bytes;
	uint64_t bad_hdr_cksum;
	uint64_t bad_payload_cksum;
	uint64_t bad_len;
	uint64_t bad_ctl_msgs;
	uint64_t ident_accepted;
	uint64_t auth_succeeded;
	uint64_t auth_failed;
	uint64_t nomfi_bypasses;
	uint64_t rst_received;
	uint64_t rst_recoveries;
	uint64_t hid_touch_events;
	uint64_t tx_drops;
} vayu_cp_stats_t;

typedef struct vayu_cp_ops {
	/* Optional real MFi verifier callback: returns true if cert+challenge+response verify. */
	bool (*verify_mfi)(void *user, const uint8_t *cert, uint16_t cert_len,
	    const uint8_t challenge[VAYU_CP_AUTH_CHALLENGE_LEN],
	    const uint8_t *response, uint16_t response_len);
	/* Optional HID touch event callback. */
	void (*on_touch)(void *user, const vayu_cp_touch_ev_t *ev);
	/* Optional control session observer callback. */
	void (*on_ctl_msg)(void *user, const vayu_cp_ctl_msg_t *msg);
} vayu_cp_ops_t;

typedef struct vayu_cp_ctx {
	vayu_cp_link_state_t state;
	bool     nomfi;                 /* Explicit lab-only bypass (default false) */
	bool     auth_bypassed_nomfi;   /* True if current READY session used --nomfi */

	uint8_t  tx_seq;
	uint8_t  rx_seq;
	bool     rx_seq_valid;
	uint8_t  ctrl_session_id;

	/* Display dimensions for HID touch normalization */
	uint32_t display_w;
	uint32_t display_h;

	/* Identification tracking */
	bool     ident_started;
	bool     ident_info_seen;
	bool     ident_accepted;

	/* Authentication tracking (real MFi 0xAA00..0xAA03) */
	bool     auth_cert_req_seen;
	bool     auth_cert_seen;
	bool     auth_challenge_seen;
	bool     auth_verified;
	uint16_t auth_cert_len;
	uint8_t  auth_cert[1280];
	uint8_t  auth_challenge[VAYU_CP_AUTH_CHALLENGE_LEN];

	/* Streaming byte-by-byte RX reassembly buffer */
	uint32_t rx_have;
	uint8_t  rx_buf[VAYU_CP_IAP2_MAX_PKT];

	/* Outbound packet ring */
	uint32_t tx_head;
	uint32_t tx_count;
	vayu_cp_tx_pkt_t tx_ring[VAYU_CP_IAP2_TX_SLOTS];

	/* Scratch buffer for building outbound packets (keeps stack frames tiny) */
	uint8_t  scratch[VAYU_CP_IAP2_MAX_PAYLOAD];

	vayu_cp_ops_t ops;
	void    *user;
	vayu_cp_stats_t stats;
} vayu_cp_ctx_t;

static inline void
vayu_cp_ctx_init(vayu_cp_ctx_t *c, bool nomfi, uint32_t display_w, uint32_t display_h,
    const vayu_cp_ops_t *ops, void *user)
{
	if (c == NULL) {
		return;
	}
	memset(c, 0, sizeof(*c));
	c->state = CP_LINK_DETACHED;
	c->nomfi = nomfi;
	c->ctrl_session_id = VAYU_CP_SESS_CONTROL;
	c->display_w = display_w > 0u ? display_w : 800u;
	c->display_h = display_h > 0u ? display_h : 480u;
	if (ops != NULL) {
		c->ops = *ops;
	}
	c->user = user;
}

static inline void
vayu_cp_clear_session_flags(vayu_cp_ctx_t *c)
{
	c->tx_seq = 0u;
	c->rx_seq = 0u;
	c->rx_seq_valid = false;
	c->ident_started = false;
	c->ident_info_seen = false;
	c->ident_accepted = false;
	c->auth_cert_req_seen = false;
	c->auth_cert_seen = false;
	c->auth_challenge_seen = false;
	c->auth_verified = false;
	c->auth_bypassed_nomfi = false;
	c->auth_cert_len = 0u;
	memset(c->auth_challenge, 0, sizeof(c->auth_challenge));
}

static inline bool
vayu_cp_tx_enqueue(vayu_cp_ctx_t *c, uint8_t ctrl, uint8_t seq, uint8_t ack,
    uint8_t session_id, const uint8_t *payload, uint16_t payload_len)
{
	uint32_t tail;
	uint32_t n;

	if (c == NULL || c->tx_count >= VAYU_CP_IAP2_TX_SLOTS) {
		if (c != NULL) {
			c->stats.tx_drops++;
		}
		return false;
	}
	tail = (c->tx_head + c->tx_count) % VAYU_CP_IAP2_TX_SLOTS;
	n = vayu_cp_iap2_build(c->tx_ring[tail].data, VAYU_CP_IAP2_MAX_PKT,
	    ctrl, seq, ack, session_id, payload, payload_len);
	if (n == 0u) {
		c->stats.tx_drops++;
		return false;
	}
	c->tx_ring[tail].len = (uint16_t)n;
	c->tx_count++;
	c->stats.tx_packets++;
	return true;
}

static inline bool
vayu_cp_tx_peek(const vayu_cp_ctx_t *c, const uint8_t **data_out, uint16_t *len_out)
{
	if (c == NULL || c->tx_count == 0u) {
		return false;
	}
	if (data_out != NULL) {
		*data_out = c->tx_ring[c->tx_head].data;
	}
	if (len_out != NULL) {
		*len_out = c->tx_ring[c->tx_head].len;
	}
	return true;
}

static inline void
vayu_cp_tx_pop(vayu_cp_ctx_t *c)
{
	if (c == NULL || c->tx_count == 0u) {
		return;
	}
	c->tx_head = (c->tx_head + 1u) % VAYU_CP_IAP2_TX_SLOTS;
	c->tx_count--;
}

static inline uint16_t
vayu_cp_build_syn_payload(uint8_t out[14], uint8_t ctrl_session_id)
{
	out[0] = 0x01u;                         /* Link Version 1 */
	out[1] = 0x04u;                         /* Max Outstanding Packets */
	vayu_cp_put_be16(out + 2, VAYU_CP_IAP2_MAX_PKT);
	vayu_cp_put_be16(out + 4, 1000u);       /* Retransmission Timeout ms */
	vayu_cp_put_be16(out + 6, 500u);        /* Cumulative Ack Timeout ms */
	out[8] = 0x03u;                         /* Max Retransmissions */
	out[9] = 0x03u;                         /* Max Cumulative Acks */
	/* Session descriptor: Control Session */
	out[10] = ctrl_session_id;
	out[11] = VAYU_CP_SESS_TYPE_CONTROL;
	out[12] = VAYU_CP_SESS_VER_CONTROL;
	out[13] = 0x00u;                        /* Reserved/pad */
	return 14u;
}

/* Initiate iAP2 Link Handshake: DETACHED -> SYN_SENT */
static inline bool
vayu_cp_start_link(vayu_cp_ctx_t *c)
{
	uint8_t syn_pl[14];
	uint16_t plen;

	if (c == NULL) {
		return false;
	}
	if (c->state != CP_LINK_DETACHED && c->state != CP_LINK_TEARDOWN) {
		return false;
	}
	vayu_cp_clear_session_flags(c);
	plen = vayu_cp_build_syn_payload(syn_pl, c->ctrl_session_id);
	c->tx_seq = 1u;
	if (!vayu_cp_tx_enqueue(c, VAYU_CP_CTRL_SYN, c->tx_seq, 0u, VAYU_CP_SESS_LINK, syn_pl, plen)) {
		return false;
	}
	c->state = CP_LINK_SYN_SENT;
	return true;
}

/* Send an iAP2 Control Session (0x40 0x40) message wrapped in an ACK data packet. */
static inline bool
vayu_cp_send_ctl(vayu_cp_ctx_t *c, const uint8_t *ctl_bytes, uint16_t ctl_len)
{
	uint8_t next_seq;
	uint8_t ack;

	if (c == NULL || ctl_bytes == NULL || ctl_len < VAYU_CP_CTL_HDR_LEN) {
		return false;
	}
	next_seq = (uint8_t)(c->tx_seq + 1u);
	ack = c->rx_seq_valid ? c->rx_seq : 0u;
	if (!vayu_cp_tx_enqueue(c, VAYU_CP_CTRL_ACK, next_seq, ack, c->ctrl_session_id, ctl_bytes, ctl_len)) {
		return false;
	}
	c->tx_seq = next_seq;
	return true;
}

/* Transition SYN_ACKED -> IDENTIFY and send StartIdentification (0x1D00). */
static inline bool
vayu_cp_begin_identify(vayu_cp_ctx_t *c)
{
	vayu_cp_ctl_builder_t b;
	uint16_t len;

	if (c == NULL || c->state != CP_LINK_SYN_ACKED) {
		return false;
	}
	vayu_cp_ctl_begin(&b, c->scratch, sizeof(c->scratch), VAYU_CP_MSG_START_IDENT);
	len = vayu_cp_ctl_finish(&b);
	if (len == 0u || !vayu_cp_send_ctl(c, c->scratch, len)) {
		return false;
	}
	c->ident_started = true;
	c->state = CP_LINK_IDENTIFY;
	return true;
}

/* Teardown an active CarPlay link cleanly: -> CP_LINK_TEARDOWN */
static inline bool
vayu_cp_teardown(vayu_cp_ctx_t *c)
{
	uint8_t ack;

	if (c == NULL) {
		return false;
	}
	ack = c->rx_seq_valid ? c->rx_seq : 0u;
	(void)vayu_cp_tx_enqueue(c, VAYU_CP_CTRL_RST, c->tx_seq, ack, VAYU_CP_SESS_LINK, NULL, 0u);
	c->state = CP_LINK_TEARDOWN;
	return true;
}

/* Apply explicit lab-only nomfi=1 transition when in CP_LINK_AUTH. */
static inline bool
vayu_cp_apply_nomfi_if_enabled(vayu_cp_ctx_t *c)
{
	if (c == NULL || c->state != CP_LINK_AUTH || !c->nomfi) {
		return false;
	}
	c->auth_bypassed_nomfi = true;
	c->stats.nomfi_bypasses++;
	c->state = CP_LINK_READY;
	return true;
}

static inline void
vayu_cp_handle_ctl_msg(vayu_cp_ctx_t *c, const vayu_cp_ctl_msg_t *msg)
{
	uint16_t cursor = 0u;
	vayu_cp_tlv_t tlv;
	bool malformed = false;

	if (c->ops.on_ctl_msg != NULL) {
		c->ops.on_ctl_msg(c->user, msg);
	}

	switch (msg->msg_id) {
	case VAYU_CP_MSG_START_IDENT:
		if (c->state == CP_LINK_SYN_ACKED || c->state == CP_LINK_IDENTIFY) {
			c->ident_started = true;
			c->state = CP_LINK_IDENTIFY;
		}
		return;

	case VAYU_CP_MSG_IDENT_INFO:
		if (c->state == CP_LINK_SYN_ACKED || c->state == CP_LINK_IDENTIFY) {
			/* Validate all TLVs are structurally well-formed */
			while (vayu_cp_ctl_next_tlv(msg, &cursor, &tlv, &malformed)) {
				if (tlv.param_id == VAYU_CP_IDENT_DISPLAY_W && tlv.val_len == 2u) {
					uint16_t w = vayu_cp_be16(tlv.val);
					if (w > 0u) {
						c->display_w = w;
					}
				} else if (tlv.param_id == VAYU_CP_IDENT_DISPLAY_H && tlv.val_len == 2u) {
					uint16_t h = vayu_cp_be16(tlv.val);
					if (h > 0u) {
						c->display_h = h;
					}
				}
			}
			if (malformed) {
				c->stats.bad_ctl_msgs++;
				return;
			}
			c->ident_info_seen = true;
			c->state = CP_LINK_IDENTIFY;
		}
		return;

	case VAYU_CP_MSG_IDENT_ACCEPTED:
		if (c->state == CP_LINK_IDENTIFY) {
			c->ident_accepted = true;
			c->stats.ident_accepted++;
			c->state = CP_LINK_AUTH;
			/* If explicit lab-only nomfi=1 is set, bypass MFi challenge into READY */
			(void)vayu_cp_apply_nomfi_if_enabled(c);
		}
		return;

	case VAYU_CP_MSG_IDENT_REJECTED:
		if (c->state == CP_LINK_IDENTIFY) {
			c->ident_accepted = false;
			c->state = CP_LINK_TEARDOWN;
		}
		return;

	case VAYU_CP_MSG_REQ_AUTH_CERT:
		if (c->state == CP_LINK_AUTH) {
			c->auth_cert_req_seen = true;
		}
		return;

	case VAYU_CP_MSG_AUTH_CERT:
		if (c->state == CP_LINK_AUTH) {
			bool found_cert = false;
			while (vayu_cp_ctl_next_tlv(msg, &cursor, &tlv, &malformed)) {
				if (tlv.param_id == VAYU_CP_AUTH_PARAM_CERT &&
				    tlv.val_len >= VAYU_CP_AUTH_MIN_CERT_LEN &&
				    tlv.val_len <= sizeof(c->auth_cert)) {
					memcpy(c->auth_cert, tlv.val, tlv.val_len);
					c->auth_cert_len = tlv.val_len;
					c->auth_cert_seen = true;
					found_cert = true;
				}
			}
			if (malformed || !found_cert) {
				c->stats.auth_failed++;
			}
		}
		return;

	case VAYU_CP_MSG_REQ_AUTH_CHALLENGE:
		if (c->state == CP_LINK_AUTH) {
			bool found_ch = false;
			while (vayu_cp_ctl_next_tlv(msg, &cursor, &tlv, &malformed)) {
				if (tlv.param_id == VAYU_CP_AUTH_PARAM_CHALLENGE &&
				    tlv.val_len == VAYU_CP_AUTH_CHALLENGE_LEN) {
					memcpy(c->auth_challenge, tlv.val, VAYU_CP_AUTH_CHALLENGE_LEN);
					c->auth_challenge_seen = true;
					found_ch = true;
				}
			}
			if (malformed || !found_ch) {
				c->stats.auth_failed++;
			}
		}
		return;

	case VAYU_CP_MSG_AUTH_RESPONSE:
		if (c->state == CP_LINK_AUTH) {
			const uint8_t *resp = NULL;
			uint16_t resp_len = 0u;

			while (vayu_cp_ctl_next_tlv(msg, &cursor, &tlv, &malformed)) {
				if (tlv.param_id == VAYU_CP_AUTH_PARAM_RESPONSE &&
				    tlv.val_len >= VAYU_CP_AUTH_MIN_RESP_LEN) {
					resp = tlv.val;
					resp_len = tlv.val_len;
				}
			}
			if (malformed || resp == NULL || !c->auth_cert_seen || !c->auth_challenge_seen) {
				c->stats.auth_failed++;
				return;
			}
			if (c->ops.verify_mfi != NULL) {
				if (!c->ops.verify_mfi(c->user, c->auth_cert, c->auth_cert_len,
				    c->auth_challenge, resp, resp_len)) {
					c->stats.auth_failed++;
					return;
				}
			}
			c->auth_verified = true;
			c->stats.auth_succeeded++;
			c->state = CP_LINK_READY;
		}
		return;

	case VAYU_CP_MSG_AUTH_SUCCEEDED:
		if (c->state == CP_LINK_AUTH && (c->auth_cert_seen || c->nomfi)) {
			if (c->nomfi && !c->auth_cert_seen) {
				c->auth_bypassed_nomfi = true;
				c->stats.nomfi_bypasses++;
			} else {
				c->auth_verified = true;
				c->stats.auth_succeeded++;
			}
			c->state = CP_LINK_READY;
		}
		return;

	case VAYU_CP_MSG_AUTH_FAILED:
		if (c->state == CP_LINK_AUTH) {
			c->auth_verified = false;
			c->stats.auth_failed++;
		}
		return;

	case VAYU_CP_MSG_DEV_HID_REPORT:
	case VAYU_CP_MSG_ACC_HID_REPORT:
		if (c->state == CP_LINK_READY) {
			while (vayu_cp_ctl_next_tlv(msg, &cursor, &tlv, &malformed)) {
				if (tlv.param_id == 0x0001u && tlv.val_len >= 6u) {
					vayu_cp_touch_ev_t ev;
					if (vayu_cp_decode_hid_touch(tlv.val, tlv.val_len,
					    c->display_w, c->display_h, 0u, &ev)) {
						c->stats.hid_touch_events++;
						if (c->ops.on_touch != NULL) {
							c->ops.on_touch(c->user, &ev);
						}
					}
				}
			}
			if (malformed) {
				c->stats.bad_ctl_msgs++;
			}
		}
		return;

	default:
		return;
	}
}

static inline void
vayu_cp_handle_pkt(vayu_cp_ctx_t *c, const vayu_cp_iap2_pkt_t *pkt)
{
	c->stats.rx_packets++;

	/* RST from peer recovers any state cleanly back to CP_LINK_DETACHED */
	if ((pkt->ctrl & VAYU_CP_CTRL_RST) != 0u) {
		c->stats.rst_received++;
		if (c->state != CP_LINK_DETACHED) {
			c->stats.rst_recoveries++;
		}
		vayu_cp_clear_session_flags(c);
		c->state = CP_LINK_DETACHED;
		return;
	}

	/* SLP transitions active session to CP_LINK_TEARDOWN */
	if ((pkt->ctrl & VAYU_CP_CTRL_SLP) != 0u) {
		c->state = CP_LINK_TEARDOWN;
		return;
	}

	/* SYN or SYN|ACK handling */
	if ((pkt->ctrl & VAYU_CP_CTRL_SYN) != 0u) {
		c->rx_seq = pkt->seq;
		c->rx_seq_valid = true;

		if (c->state == CP_LINK_DETACHED || c->state == CP_LINK_TEARDOWN) {
			uint8_t syn_pl[14];
			uint16_t plen = vayu_cp_build_syn_payload(syn_pl, c->ctrl_session_id);
			c->tx_seq = 1u;
			(void)vayu_cp_tx_enqueue(c, (uint8_t)(VAYU_CP_CTRL_SYN | VAYU_CP_CTRL_ACK),
			    c->tx_seq, c->rx_seq, VAYU_CP_SESS_LINK, syn_pl, plen);
			c->state = CP_LINK_SYN_ACKED;
			return;
		}
		if (c->state == CP_LINK_SYN_SENT && (pkt->ctrl & VAYU_CP_CTRL_ACK) != 0u) {
			(void)vayu_cp_tx_enqueue(c, VAYU_CP_CTRL_ACK, c->tx_seq, c->rx_seq,
			    VAYU_CP_SESS_LINK, NULL, 0u);
			c->state = CP_LINK_SYN_ACKED;
			return;
		}
		return;
	}

	/* Track peer sequence number on data packets */
	if (pkt->payload_len > 0u) {
		c->rx_seq = pkt->seq;
		c->rx_seq_valid = true;
	}

	/* Control session payload (0x40 0x40) */
	if (pkt->session_id == c->ctrl_session_id && pkt->payload_len > 0u) {
		vayu_cp_ctl_msg_t msg;

		if (!vayu_cp_ctl_parse(pkt->payload, pkt->payload_len, &msg)) {
			c->stats.bad_ctl_msgs++;
			return;
		}
		/* ACK the control packet before dispatching state transitions */
		(void)vayu_cp_tx_enqueue(c, VAYU_CP_CTRL_ACK, c->tx_seq, c->rx_seq,
		    VAYU_CP_SESS_LINK, NULL, 0u);
		vayu_cp_handle_ctl_msg(c, &msg);
	}
}

/* Shift rx_buf left by drop bytes (resync helper). */
static inline void
vayu_cp_rx_drop(vayu_cp_ctx_t *c, uint32_t drop, bool count_resync)
{
	if (drop == 0u) {
		return;
	}
	if (drop > c->rx_have) {
		drop = c->rx_have;
	}
	if (count_resync) {
		c->stats.resync_bytes += drop;
	}
	if (drop < c->rx_have) {
		memmove(c->rx_buf, c->rx_buf + drop, c->rx_have - drop);
	}
	c->rx_have -= drop;
}

/*
 * Feed arbitrary byte chunks (including 1-byte chunks or garbage-prefixed streams)
 * into the iAP2 Link Layer reassembler and state machine.
 * Returns number of valid packets dispatched during this call.
 */
static inline uint32_t
vayu_cp_rx_feed(vayu_cp_ctx_t *c, const uint8_t *data, uint32_t len)
{
	uint32_t off = 0u;
	uint32_t dispatched = 0u;

	if (c == NULL || (data == NULL && len > 0u)) {
		return 0u;
	}
	c->stats.rx_bytes += len;

	while (off < len || c->rx_have > 0u) {
		/* Pull as many bytes as fit into rx_buf */
		if (off < len && c->rx_have < VAYU_CP_IAP2_MAX_PKT) {
			uint32_t space = VAYU_CP_IAP2_MAX_PKT - c->rx_have;
			uint32_t take = (len - off < space) ? (len - off) : space;
			memcpy(c->rx_buf + c->rx_have, data + off, take);
			c->rx_have += take;
			off += take;
		}

		/* Sync hunt for 0xFF 0x5A */
		if (c->rx_have == 0u) {
			break;
		}
		if (c->rx_buf[0] != VAYU_CP_IAP2_SYNC0) {
			uint32_t skip = 1u;
			while (skip < c->rx_have && c->rx_buf[skip] != VAYU_CP_IAP2_SYNC0) {
				skip++;
			}
			vayu_cp_rx_drop(c, skip, true);
			continue;
		}
		if (c->rx_have < 2u) {
			break; /* wait for next byte */
		}
		if (c->rx_buf[1] != VAYU_CP_IAP2_SYNC1) {
			/* Keep byte 1 in case it is itself 0xFF */
			vayu_cp_rx_drop(c, 1u, true);
			continue;
		}
		if (c->rx_have < VAYU_CP_IAP2_HDR_LEN) {
			break; /* wait for full 9-byte header */
		}

		/* Validate header checksum and packet length before waiting for payload */
		if (!vayu_cp_cksum_ok(c->rx_buf, VAYU_CP_IAP2_HDR_LEN)) {
			c->stats.bad_hdr_cksum++;
			vayu_cp_rx_drop(c, 1u, true);
			continue;
		}

		uint16_t pkt_len = vayu_cp_be16(c->rx_buf + 2);
		if (pkt_len < VAYU_CP_IAP2_HDR_LEN ||
		    pkt_len == (VAYU_CP_IAP2_HDR_LEN + 1u) ||
		    pkt_len > VAYU_CP_IAP2_MAX_PKT) {
			c->stats.bad_len++;
			vayu_cp_rx_drop(c, 1u, true);
			continue;
		}

		if (c->rx_have < (uint32_t)pkt_len) {
			if (off >= len) {
				break; /* need more bytes from caller */
			}
			continue;
		}

		/* Full packet buffered: verify payload checksum (if payload present) */
		vayu_cp_iap2_pkt_t pkt;
		if (!vayu_cp_iap2_parse(c->rx_buf, (uint32_t)pkt_len, &pkt)) {
			c->stats.bad_payload_cksum++;
			vayu_cp_rx_drop(c, 1u, true);
			continue;
		}

		/* Valid packet! Dispatch and consume exact pkt_len bytes */
		vayu_cp_handle_pkt(c, &pkt);
		dispatched++;
		vayu_cp_rx_drop(c, (uint32_t)pkt_len, false);
	}

	return dispatched;
}

#endif /* _SYS_VAYU_CARPLAY_PROTO_H_ */
