/*
 * vayu_bb_qmux.h -- freestanding wire helpers for the vayu (SM8150 / MPSS) baseband control plane:
 * the Apple-private TLV filter and the WDA Set Data Format (0x0020) reply normalizer.
 *
 * Ported from iola1999's iOS-side QMUX<->QRTR bridge, which is the only tree in the corpus that
 * answers our "the modem applied a 63-byte downlink buffer" bug in code:
 *   k90k:xnu/files/bsd/dev/annibale/annibale_bb_qmux.h   WDA 0x0020 normalizer, CTL/WDA constants
 *   k90k:xnu/files/bsd/dev/annibale/annibale_bb_wds.h    bbq_wds_tlv_stripped(): the 15 TLV types
 * and reports/research-2026-12/05-cellular-touchid-ios27-userland.md, section 5, fix #1.
 *
 * Why these two helpers exist. f28 answered a WDA Set Data Format request of 16 x 0x3800 with
 *   WDA applied: link 2, UL agg 2 (max 5 x 5), DL agg 5 (max 16 x 0x3f), flow control 1
 * i.e. the modem said it holds 63 bytes per downlink buffer -- no IPv4 packet fits in that, and the
 * EP11 buffers of every run since then held nothing but 4..28-byte pieces. CommCenter never sees
 * such an answer from a real Apple baseband, because Apple's baseband is asked for, and answers,
 * an aggregated format; k90 therefore makes its QRTR backend answer the shape iOS expects instead
 * of the one the modem chose. On vayu the WDA client is our own (bsd/dev/vayu_cell_data.c), so the
 * same correction has two halves: this header states the numbers, and the driver decides to re-send
 * the format once with them (boot argument vayu_cell_wda_norm=1, default 0).
 *
 * The second helper set is the Apple-privacy filter. iOS's QMI client sends extensions a Qualcomm
 * MPSS does not know (WDS 0x90..0xdd and friends); the MPSS answers QMI_ERR_MALFORMED_MSG and the
 * request is lost. A bridge that fronts a Qualcomm modem has to drop them (k90's
 * bbq_wds_tlv_stripped()), and NAS's private message ids have to be recognised so they can be
 * swallowed rather than forwarded: EurekaCallCommandDriver sends NAS 0x00a1, 0x00e2 and 0x5562.
 *
 * Wire formats understood here, both of which exist in our tree:
 *
 *   bare QMI SDU (what QRTR carries, what "vayu-cell-data: WDA rx +000:" prints in the f28 log):
 *     byte 0    flags: 0x00 request, 0x02 response, 0x04 indication
 *     bytes 1-2 transaction, little endian
 *     bytes 3-4 message id, little endian
 *     bytes 5-6 TLV length, little endian -- of the TLV field that follows, nothing else
 *     bytes 7.. TLV field: type u8, length u16 little endian, value
 *
 *   QMUX frame (what the iOS side speaks to k90, k90's BBQ_HDR of 6 bytes):
 *     byte 0    interface type, 1
 *     bytes 1-2 length, little endian, counted from byte 1 to the end of the frame
 *     byte 3    control flags, 0x80 from the modem
 *     byte 4    service type, byte 5 client id
 *     bytes 6.. the QMI SDU above
 *
 * A buffer is a QMUX frame only when byte 0 is 0x01 *and* its length field agrees with the buffer;
 * every other buffer is read as a bare SDU. Nothing is guessed from a short or inconsistent buffer:
 * a rejected buffer comes back as 0 and is left byte for byte untouched.
 *
 * Portability: no kernel headers, no libc beyond <stdint.h>/<stddef.h>, no allocation, no globals,
 * no writes outside the caller's buffers. XNU (bsd/dev/vayu_cell_data.c) and the host test
 * (test_f31_bb_qmux.c, gcc -Wall -Wextra -Werror -O2) include this same file.
 */
#ifndef VAYU_BB_QMUX_H
#define VAYU_BB_QMUX_H

#include <stddef.h>
#include <stdint.h>

/* QMI SDU header: flags, transaction (2), message id (2), TLV length (2). */
#define VAYU_BBQ_QMI_HDR        7u
/* QMUX frame header: I/F type, length (2), control flags, service, client id. */
#define VAYU_BBQ_QMUX_HDR       6u
#define VAYU_BBQ_QMUX_IF_TYPE   0x01u
#define VAYU_BBQ_QMI_REQUEST    0x00u
#define VAYU_BBQ_QMI_RESPONSE   0x02u
#define VAYU_BBQ_QMI_INDICATION 0x04u

/* WDA (service 0x1a) Set Data Format, the message the f28 "0x3f" reply belongs to. */
#define VAYU_BBQ_WDA_SET_DATA_FORMAT 0x0020u
/* WDA Get Data Format, for callers that read the format back. */
#define VAYU_BBQ_WDA_GET_DATA_FORMAT 0x0021u
/* The embedded endpoint/interface pair as the device confirms it (k90's BBQ_WDA_EP_EMBEDDED). */
#define VAYU_BBQ_WDA_EP_EMBEDDED     4u
#define VAYU_BBQ_WDA_IFACE_EMBEDDED  1u
/*
 * The downlink buffer this header asks for when a modem reply cannot carry a packet: 2048 bytes is
 * k90's normalizer value for TLV 0x16 and TLV 0x1c, and a bound an IPv4 MTU fits in with room to
 * spare. VAYU_BBQ_MTU is the Ethernet/IPv4 floor used by the "too small" test.
 */
#define VAYU_BBQ_WDA_DL_SIZE_FIX     2048u
#define VAYU_BBQ_MTU                 1500u

/* Flags of vayu_bbq_wda_normalize_resp(). */
#define VAYU_BBQ_NORM_STRIP_APPLE    0x1u  /* also drop the 15 Apple-private WDS TLVs, not just 0x10 */

/* What a call changed, for the caller's log line. Zeroed on entry; not required to be non-NULL. */
struct vayu_bbq_norm_stats {
	uint32_t in_len;      /* bytes read */
	uint32_t out_len;     /* bytes written: never more than in_len */
	uint32_t tlv_in;      /* TLV field length of the input */
	uint32_t tlv_out;     /* TLV field length of the output */
	uint32_t rewritten;   /* TLV values the normalizer replaced (0x11..0x1c, the 0x17 pair) */
	uint32_t stripped;    /* TLV entries dropped */
	uint32_t dl_size_old; /* TLV 0x16 before the call, 0 when the reply has none */
	uint32_t dl_size_new; /* TLV 0x16 after the call, 0 when the reply has none */
	uint32_t framing;     /* 0 bare QMI SDU, 1 QMUX frame */
	int changed;          /* the reply's bytes differ from the input: length, a value, or a dropped TLV */
};

/* ---------------------------------------------------------------- little-endian accessors */

static inline uint32_t
vayu_bbq_rd16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static inline uint32_t
vayu_bbq_rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void
vayu_bbq_wr16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static inline void
vayu_bbq_wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline void
vayu_bbq_zero_stats(struct vayu_bbq_norm_stats *st)
{
	if (st == NULL) {
		return;
	}
	__builtin_memset(st, 0, sizeof(*st));
}

/* ---------------------------------------------------------------------- Apple-privacy filter */

/*
 * The fifteen WDS TLV types k90 drops from every request it forwards to a Qualcomm modem. None of
 * them exists in libqmi's WDS tables; all of them are Apple extensions whose only reader is Apple's
 * own baseband, and an SM8150 MPSS answers the whole request with QMI_ERR_MALFORMED_MSG (1) when it
 * meets one. k90_bb_qmux.h's comment names no individual type, k90_bb_wds.h lists exactly these:
 *   0x90 0x91 0x9b 0x9c 0xaa 0xae 0xaf 0xbd 0xc1 0xc2 0xd0 0xd1 0xdd 0xa1 0xa2
 * (These are TLV numbers of the WDS service only. 0xa1/0xa2 also number messages elsewhere --
 *  WDS Bind Mux Data Port is message 0x00a2 -- so a filter applied to another service would have to
 *  be a different list; this one matches k90's, which its WDS request path uses.)
 */
static inline int
vayu_bbq_wds_tlv_stripped(uint8_t tlv_type)
{
	switch (tlv_type) {
	case 0x90: case 0x91: case 0x9b: case 0x9c: case 0xaa: case 0xae: case 0xaf: case 0xbd:
	case 0xc1: case 0xc2: case 0xd0: case 0xd1: case 0xdd: case 0xa1: case 0xa2:
		return 1;
	default:
		return 0;
	}
}

/*
 * NAS (service 0x03) message ids that only EurekaCallCommandDriver sends: Apple-private, absent
 * from every Qualcomm NAS table, and the reason a call setup dies halfway when they are forwarded
 * to a Qualcomm modem. A bridge answers them itself (k90 forwards unknown NAS to the MPSS and lets
 * it fail; on vayu the call path is the AP's, so swallowing is the honest answer).
 */
static inline int
vayu_bbq_nas_is_apple_private(uint16_t msg_id)
{
	switch (msg_id) {
	case 0x00a1u:
	case 0x00e2u:
	case 0x5562u:
		return 1;
	default:
		return 0;
	}
}

/* ---------------------------------------------------------------------------- TLV walking */

/*
 * First TLV of `type` in a TLV field of `tlen` bytes. Returns its value, sets *vlen (when non-NULL)
 * to its length, or returns NULL when the field ends first or is malformed. The value is only
 * valid for *vlen bytes; a malformed field yields NULL, never a pointer into the middle of a TLV.
 */
static inline const uint8_t *
vayu_bbq_tlv_find(const uint8_t *tlvs, uint32_t tlen, uint8_t type, uint32_t *vlen)
{
	uint32_t off = 0;

	if (tlvs == NULL && tlen != 0) {
		return NULL;
	}
	while (off + 3u <= tlen) {
		uint32_t len = vayu_bbq_rd16(tlvs + off + 1);

		if (len > tlen - off - 3u) {
			return NULL;
		}
		if (tlvs[off] == type) {
			if (vlen != NULL) {
				*vlen = len;
			}
			return tlvs + off + 3;
		}
		off += 3u + len;
	}
	return NULL;
}

/* 1 when `tlen` bytes are a whole sequence of TLVs that ends exactly at the end of the field. */
static inline int
vayu_bbq_tlv_scan(const uint8_t *tlvs, uint32_t tlen)
{
	uint32_t off = 0;

	if (tlvs == NULL && tlen != 0) {
		return 0;
	}
	while (off < tlen) {
		uint32_t len;

		if (tlen - off < 3u) {
			return 0;
		}
		len = vayu_bbq_rd16(tlvs + off + 1);
		if (len > tlen - off - 3u) {
			return 0;
		}
		off += 3u + len;
	}
	return off == tlen;
}

/* ------------------------------------------------------------------------- TLV rebuild/strip */

/*
 * One TLV field rebuilt in place inside a bare QMI SDU: entries `drop_type` (0xff: none) and, when
 * `drop_apple`, the fifteen vayu_bbq_wds_tlv_stripped() types are removed, every other entry keeps
 * its order and its bytes, and the SDU's TLV length field (bytes 5-6) is rewritten. `len` is the
 * whole SDU. The result never grows, so the write cursor can never pass the read cursor.
 *
 * Returns the new SDU length, or 0 when the SDU is shorter than its header, when the header's TLV
 * length does not describe the rest of the buffer, or when any TLV runs past its field. Nothing is
 * written in the 0 case: the length check and the full scan happen before the first store.
 */
static inline uint32_t
vayu_bbq_tlv_compact(uint8_t *sdu, uint32_t len, uint8_t drop_type, int drop_apple,
    struct vayu_bbq_norm_stats *st)
{
	uint8_t *tlvs, *dst;
	uint32_t tlen, off = 0, written = 0, dropped = 0;

	if (sdu == NULL || len < VAYU_BBQ_QMI_HDR) {
		return 0;
	}
	tlen = vayu_bbq_rd16(sdu + 5);
	if (tlen != len - VAYU_BBQ_QMI_HDR) {
		return 0;
	}
	tlvs = sdu + VAYU_BBQ_QMI_HDR;
	if (!vayu_bbq_tlv_scan(tlvs, tlen)) {
		return 0;
	}
	dst = tlvs;
	while (off + 3u <= tlen) {
		uint32_t vlen = vayu_bbq_rd16(tlvs + off + 1);

		if (tlvs[off] == drop_type || (drop_apple && vayu_bbq_wds_tlv_stripped(tlvs[off]))) {
			dropped++;
		} else {
			if (written != off) {
				__builtin_memmove(dst + written, tlvs + off, 3u + vlen);
			}
			written += 3u + vlen;
		}
		off += 3u + vlen;
	}
	if (st != NULL) {
		st->tlv_in = tlen;
		st->tlv_out = written;
		st->stripped += dropped;
	}
	if (dropped == 0) {
		return len;
	}
	vayu_bbq_wr16(sdu + 5, written);
	return VAYU_BBQ_QMI_HDR + written;
}

/*
 * vayu_bbq_qmi_tlv_strip(): the whole QMI TLV buffer rebuilt without the fifteen Apple-private WDS
 * TLVs, header length included. `sdu` is a bare QMI SDU (either direction), `len` its full length.
 * Returns the new length, or 0 when the buffer is malformed and was therefore left alone.
 */
static inline uint32_t
vayu_bbq_qmi_tlv_strip(uint8_t *sdu, uint32_t len, struct vayu_bbq_norm_stats *st)
{
	uint32_t new_len;

	vayu_bbq_zero_stats(st);
	if (st != NULL) {
		st->in_len = len;
	}
	new_len = vayu_bbq_tlv_compact(sdu, len, 0xffu, 1, st);
	if (new_len == 0) {
		return 0;
	}
	if (st != NULL) {
		st->out_len = new_len;
		st->changed = new_len != len;
	}
	return new_len;
}

/* The same rebuild into a separate buffer; `in` is never written, and a rejected buffer leaves
 * `out` with the input's bytes rather than half rebuilt. */
static inline uint32_t
vayu_bbq_qmi_tlv_strip_copy(const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t room,
    struct vayu_bbq_norm_stats *st)
{
	uint32_t new_len;

	vayu_bbq_zero_stats(st);
	if (in == NULL || out == NULL || in_len < VAYU_BBQ_QMI_HDR || room < in_len) {
		return 0;
	}
	if (out != in) {
		__builtin_memcpy(out, in, in_len);
	}
	new_len = vayu_bbq_qmi_tlv_strip(out, in_len, st);
	if (new_len == 0 && out != in) {
		__builtin_memcpy(out, in, in_len);   /* a rejected buffer must not be half rebuilt */
	}
	return new_len;
}

/* ---------------------------------------------------------------------------- WDA 0x0020 */

/*
 * The f28 bug in one predicate: the modem applied a downlink buffer size that no whole IP packet
 * fits in. 0 means "no such bound in this reply" and is not our business; 1500 is the Ethernet
 * MTU and the floor a data format has to meet. f28's reply carried 0x3f here.
 */
static inline int
vayu_bbq_wda_dl_size_bad(uint32_t dl_max_size)
{
	return dl_max_size > 0u && dl_max_size < VAYU_BBQ_MTU;
}

/*
 * The WDA Set Data Format (0x0020) reply normalized to the shape iOS's baseband manager expects,
 * the port of k90's `service == BBQ_SERVICE_WDA && r.message == 0x0020u` handler:
 *
 *   TLV 0x11 -> 2, 0x12 -> 5, 0x13 -> 5, 0x15 -> 32, 0x16 -> 2048, 0x1b -> 1, 0x1c -> 2048
 *     (u32 each, only when the value field is at least four bytes long, as k90 checks;
 *      the first occurrence of each type, as k90's bbq_tlv() finds it)
 *   TLV 0x17 -> endpoint 4, interface 1 when its value is at least eight bytes long
 *   TLV 0x10 -> dropped (k90 removes up to four occurrences; every occurrence goes here)
 *   with VAYU_BBQ_NORM_STRIP_APPLE the fifteen Apple-private WDS TLVs go too, so one call can
 *   produce a reply a Qualcomm modem's own vocabulary can describe.
 *
 * `in`/`in_len` is a bare QMI SDU or a whole QMUX frame (see the file comment), `out`/`room` the
 * caller's scratch copy; both length fields are rewritten when either framing is present, and the
 * reply is never grown, so `room >= in_len` is the only size requirement (`out == in` needs no room
 * at all: the bytes are edited where they lie). Returns the new length, or 0 with the buffers left
 * untouched when the input is not a well-formed 0x0020 response: flags 0x02, the TLV length field
 * describing exactly the rest of the SDU, and every TLV inside the field. `out` may equal `in` and passed-in bytes are then edited in place.
 *
 * Note what this function is not: it does not talk to the modem. k90 normalizes the reply before
 * handing it to iOS, because there the modem's answer is an answer to CommCenter. On vayu the WDA
 * client reads its own reply, so rewriting the bytes changes what our decoder believes, not what
 * the modem applies -- the driver re-sends the format instead, with VAYU_BBQ_WDA_DL_SIZE_FIX and one
 * datagram per buffer, and uses this call to show what the Apple-side fix makes of the same bytes.
 */
static inline uint32_t
vayu_bbq_wda_normalize_resp(const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t room,
    unsigned flags, struct vayu_bbq_norm_stats *st)
{
	static const struct {
		uint8_t type;
		uint32_t value;
	} norm[] = {
		{ 0x11u, 2u },
		{ 0x12u, 5u },
		{ 0x13u, 5u },
		{ 0x15u, 32u },
		{ 0x16u, VAYU_BBQ_WDA_DL_SIZE_FIX },
		{ 0x1bu, 1u },
		{ 0x1cu, VAYU_BBQ_WDA_DL_SIZE_FIX },
	};
	uint8_t *sdu;
	uint32_t base = 0, slen, tlen, new_slen;
	uint32_t rewritten = 0, dl_old = 0, have_dl = 0;

	vayu_bbq_zero_stats(st);
	if (in == NULL || out == NULL || in_len < VAYU_BBQ_QMI_HDR) {
		return 0;
	}
	if (in_len >= VAYU_BBQ_QMUX_HDR && in[0] == VAYU_BBQ_QMUX_IF_TYPE &&
	    vayu_bbq_rd16(in + 1) == in_len - 1u) {
		base = VAYU_BBQ_QMUX_HDR;
	}
	if (in_len < base + VAYU_BBQ_QMI_HDR) {
		return 0;
	}
	if (in[base] != VAYU_BBQ_QMI_RESPONSE) {
		return 0;
	}
	if (vayu_bbq_rd16(in + base + 3) != VAYU_BBQ_WDA_SET_DATA_FORMAT) {
		return 0;
	}
	slen = in_len - base;
	tlen = vayu_bbq_rd16(in + base + 5);
	if (tlen != slen - VAYU_BBQ_QMI_HDR) {
		return 0;
	}
	if (!vayu_bbq_tlv_scan(in + base + VAYU_BBQ_QMI_HDR, tlen)) {
		return 0;
	}
	if (out != in && room < in_len) {
		return 0;
	}
	if (out != in) {
		__builtin_memcpy(out, in, in_len);
	}
	sdu = out + base;
	{
		uint32_t vlen = 0;
		const uint8_t *v = vayu_bbq_tlv_find(sdu + VAYU_BBQ_QMI_HDR, tlen, 0x16u, &vlen);

		if (v != NULL && vlen >= 4u) {
			have_dl = 1;
			dl_old = vayu_bbq_rd32(v);
		}
	}
	for (unsigned k = 0; k < sizeof(norm) / sizeof(norm[0]); k++) {
		uint32_t vlen = 0;
		const uint8_t *v = vayu_bbq_tlv_find(sdu + VAYU_BBQ_QMI_HDR, tlen, norm[k].type, &vlen);

		if (v == NULL || vlen < 4u) {
			continue;
		}
		if (vayu_bbq_rd32(v) != norm[k].value) {
			rewritten++;
		}
		vayu_bbq_wr32((uint8_t *)v, norm[k].value);
	}
	{
		uint32_t vlen = 0;
		const uint8_t *v = vayu_bbq_tlv_find(sdu + VAYU_BBQ_QMI_HDR, tlen, 0x17u, &vlen);

		if (v != NULL && vlen >= 8u) {
			if (vayu_bbq_rd32(v) != VAYU_BBQ_WDA_EP_EMBEDDED ||
			    vayu_bbq_rd32(v + 4) != VAYU_BBQ_WDA_IFACE_EMBEDDED) {
				rewritten++;
			}
			vayu_bbq_wr32((uint8_t *)v, VAYU_BBQ_WDA_EP_EMBEDDED);
			vayu_bbq_wr32((uint8_t *)v + 4, VAYU_BBQ_WDA_IFACE_EMBEDDED);
		}
	}
	if (st != NULL) {
		st->rewritten = rewritten;
		st->dl_size_old = dl_old;
	}
	new_slen = vayu_bbq_tlv_compact(sdu, slen, 0x10u, (flags & VAYU_BBQ_NORM_STRIP_APPLE) != 0u, st);
	if (new_slen == 0) {
		if (out != in) {
			__builtin_memcpy(out, in, in_len);   /* unwritten output, never half a reply */
		}
		return 0;
	}
	{
		uint32_t new_len = base + new_slen;

		if (base != 0 && new_len != in_len) {
			vayu_bbq_wr16(out + 1, new_len - 1u);
		}
		if (st != NULL) {
			st->framing = base != 0 ? 1u : 0u;
			st->in_len = in_len;
			st->out_len = new_len;
			st->tlv_in = tlen;
			if (have_dl) {
				uint32_t vlen = 0;
				const uint8_t *v = vayu_bbq_tlv_find(out + base + VAYU_BBQ_QMI_HDR,
				    st->tlv_out, 0x16u, &vlen);

				st->dl_size_new = (v != NULL && vlen >= 4u) ? vayu_bbq_rd32(v) : 0u;
			}
			st->changed = new_len != in_len || rewritten != 0;
		}
		return new_len;
	}
}

#endif /* VAYU_BB_QMUX_H */
