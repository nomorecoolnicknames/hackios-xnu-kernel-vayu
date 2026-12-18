/*
 * Host test for vayu_bb_qmux.h: the Apple-private WDS TLV filter and the WDA Set Data Format
 * (0x0020) reply normalizer of the vayu baseband control plane.
 *
 * The first vector is not synthetic. It is the reply our f28 run read from the SM8150 MPSS and
 * printed as "vayu-cell-data: WDA rx +000: ..." in cold-boot-f28-flash-5140.txt, the same datagram
 * the line "WDA applied: ... DL agg 5 (max 16 x 0x3f)" was decoded from: 85 bytes, message 0x0020,
 * 12 TLVs, TLV 0x16 = 0x3f -- 63 bytes per downlink buffer, which no IPv4 packet fits in.
 *
 *   cc -Wall -Wextra -Werror -O2 -o test_f31_bb_qmux test_f31_bb_qmux.c && ./test_f31_bb_qmux
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vayu_bb_qmux.h"

static int checks, failures;

#define CHECK(cond) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	} \
} while (0)

/* The modem's answer as f28 logged it. */
static const uint8_t wda_rx[] = {
	0x02, 0x02, 0x00, 0x20, 0x00, 0x4e, 0x00,             /* response, txn 2, 0x0020, TLV field 78 */
	0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,             /* result 0, error 0 */
	0x10, 0x01, 0x00, 0x00,                               /* endpoint: empty, Apple's own TLV */
	0x11, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00,             /* 2 */
	0x12, 0x04, 0x00, 0x05, 0x00, 0x00, 0x00,             /* 5 */
	0x13, 0x04, 0x00, 0x05, 0x00, 0x00, 0x00,             /* 5 */
	0x14, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,             /* 0 */
	0x15, 0x04, 0x00, 0x10, 0x00, 0x00, 0x00,             /* 16 datagrams */
	0x16, 0x04, 0x00, 0x3f, 0x00, 0x00, 0x00,             /* 0x3f = 63 bytes: the bug */
	0x17, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,             /* flow control 1 */
	0x18, 0x04, 0x00, 0x00, 0x7c, 0x00, 0x00,             /* 0x7c00: not the 0x3800 we asked for */
	0x1a, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,             /* 0 */
	0x1b, 0x01, 0x00, 0x00,                               /* 0 */
};

/* What k90's normalizer makes of the same datagram: 0x10 dropped, 0x15 16 -> 32, 0x16 0x3f -> 2048,
 * 0x1b 0 -> 1; 0x14, 0x17 (a four-byte value), 0x18 and 0x1a keep the modem's numbers. */
static const uint8_t wda_rx_normalized[] = {
	0x02, 0x02, 0x00, 0x20, 0x00, 0x4a, 0x00,             /* TLV field 74 */
	0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x11, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00,
	0x12, 0x04, 0x00, 0x05, 0x00, 0x00, 0x00,
	0x13, 0x04, 0x00, 0x05, 0x00, 0x00, 0x00,
	0x14, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x15, 0x04, 0x00, 0x20, 0x00, 0x00, 0x00,
	0x16, 0x04, 0x00, 0x00, 0x08, 0x00, 0x00,             /* 2048 */
	0x17, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x18, 0x04, 0x00, 0x00, 0x7c, 0x00, 0x00,
	0x1a, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x1b, 0x01, 0x00, 0x00,                               /* one byte: below k90's four, untouched */
};

static int
all_bytes(const uint8_t *p, size_t n, uint8_t value)
{
	for (size_t i = 0; i < n; i++) {
		if (p[i] != value) {
			return 0;
		}
	}
	return 1;
}

static size_t
put_tlv(uint8_t *p, uint8_t type, const uint8_t *value, size_t len)
{
	p[0] = type;
	vayu_bbq_wr16(p + 1, (uint32_t)len);
	if (len != 0 && value != NULL) {
		memcpy(p + 3, value, len);
	}
	return 3u + len;
}

static size_t
put_u32(uint8_t *p, uint8_t type, uint32_t value)
{
	uint8_t v[4];

	vayu_bbq_wr32(v, value);
	return put_tlv(p, type, v, sizeof(v));
}

static size_t
put_sdu_header(uint8_t *p, uint8_t flags, uint16_t txn, uint16_t message, uint32_t tlv_len)
{
	p[0] = flags;
	vayu_bbq_wr16(p + 1, txn);
	vayu_bbq_wr16(p + 3, message);
	vayu_bbq_wr16(p + 5, tlv_len);
	return VAYU_BBQ_QMI_HDR;
}

static void
test_dump_shape(void)
{
	const uint8_t *tlvs = wda_rx + VAYU_BBQ_QMI_HDR;
	uint32_t vlen;

	CHECK(sizeof(wda_rx) == 85u);
	CHECK(wda_rx[0] == VAYU_BBQ_QMI_RESPONSE);
	CHECK(vayu_bbq_rd16(wda_rx + 1) == 2u);
	CHECK(vayu_bbq_rd16(wda_rx + 3) == VAYU_BBQ_WDA_SET_DATA_FORMAT);
	CHECK(vayu_bbq_rd16(wda_rx + 5) == 78u);
	CHECK(vayu_bbq_rd16(wda_rx + 5) == sizeof(wda_rx) - VAYU_BBQ_QMI_HDR);
	CHECK(vayu_bbq_tlv_scan(tlvs, 78) == 1);

	vlen = 0;
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x02, &vlen)) == 0u && vlen == 4u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x11, &vlen)) == 2u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x12, &vlen)) == 5u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x13, &vlen)) == 5u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x14, &vlen)) == 0u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x15, &vlen)) == 16u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x16, &vlen)) == 0x3fu && vlen == 4u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x17, &vlen)) == 1u && vlen == 4u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x18, &vlen)) == 0x7c00u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x1a, &vlen)) == 0u);
	CHECK(vayu_bbq_tlv_find(tlvs, 78, 0x10, &vlen) != NULL && vlen == 1u);
	CHECK(vayu_bbq_tlv_find(tlvs, 78, 0x1c, &vlen) == NULL);

	/* The 63-byte bound the line "DL agg 5 (max 16 x 0x3f)" was decoded from. */
	CHECK(vayu_bbq_wda_dl_size_bad(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 78, 0x16, &vlen))) == 1);
}

static void
test_dump_normalize(void)
{
	uint8_t out[128];
	uint8_t again[128];
	struct vayu_bbq_norm_stats st;
	uint32_t len, len2, vlen = 0;
	const uint8_t *tlvs;

	memset(out, 0xa5, sizeof(out));
	memset(&st, 0x5a, sizeof(st));
	len = vayu_bbq_wda_normalize_resp(wda_rx, sizeof(wda_rx), out, sizeof(out), 0, &st);

	CHECK(len == sizeof(wda_rx_normalized));
	CHECK(len == 81u);
	CHECK(memcmp(out, wda_rx_normalized, sizeof(wda_rx_normalized)) == 0);
	CHECK(st.in_len == 85u);
	CHECK(st.out_len == 81u);
	CHECK(st.tlv_in == 78u);
	CHECK(st.tlv_out == 74u);
	CHECK(st.stripped == 1u);            /* TLV 0x10 */
	CHECK(st.rewritten == 2u);           /* 0x15 16 -> 32, 0x16 0x3f -> 2048; 0x1b is one byte */
	CHECK(st.dl_size_old == 0x3fu);
	CHECK(st.dl_size_new == 2048u);
	CHECK(st.framing == 0u);
	CHECK(st.changed == 1);

	/* The length fields describe what was produced, and the TLV field still parses. */
	CHECK(vayu_bbq_rd16(out + 5) == 74u);
	CHECK(vayu_bbq_rd16(out + 5) == len - VAYU_BBQ_QMI_HDR);
	tlvs = out + VAYU_BBQ_QMI_HDR;
	CHECK(vayu_bbq_tlv_scan(tlvs, 74) == 1);
	CHECK(vayu_bbq_tlv_find(tlvs, 74, 0x10, &vlen) == NULL);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 74, 0x16, &vlen)) == 2048u && vlen == 4u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 74, 0x15, &vlen)) == 32u);
	CHECK(vayu_bbq_tlv_find(tlvs, 74, 0x1b, &vlen) != NULL && vlen == 1u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 74, 0x02, &vlen)) == 0u);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 74, 0x18, &vlen)) == 0x7c00u);
	CHECK(vayu_bbq_wda_dl_size_bad(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, 74, 0x16, &vlen))) == 0);

	/* Nothing was written past the bytes the call copied in, and the input was not touched. */
	CHECK(all_bytes(out + sizeof(wda_rx), sizeof(out) - sizeof(wda_rx), 0xa5) == 1);
	CHECK(wda_rx[14] == 0x10);
	CHECK(vayu_bbq_rd32(wda_rx + 21) == 2u);      /* 0x11's value */
	CHECK(vayu_bbq_rd32(wda_rx + 56) == 0x3fu);   /* 0x16's value */
	CHECK(vayu_bbq_rd16(wda_rx + 5) == 78u);

	/* A second pass changes nothing: the values already match and 0x10 is gone. */
	memset(again, 0x5a, sizeof(again));
	len2 = vayu_bbq_wda_normalize_resp(out, len, again, sizeof(again), 0, &st);
	CHECK(len2 == len);
	CHECK(memcmp(again, out, len) == 0);
	CHECK(st.stripped == 0u);
	CHECK(st.rewritten == 0u);
	CHECK(st.changed == 0);
	CHECK(st.dl_size_old == 2048u && st.dl_size_new == 2048u);
}

static void
test_dump_in_place_and_qmux(void)
{
	uint8_t buf[128];
	uint8_t qmux[160];
	struct vayu_bbq_norm_stats st;
	uint32_t len;

	/* out == in: the same reply edited where it lies. */
	memcpy(buf, wda_rx, sizeof(wda_rx));
	len = vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx), buf, sizeof(wda_rx), 0, &st);
	CHECK(len == 81u);
	CHECK(memcmp(buf, wda_rx_normalized, len) == 0);
	CHECK(vayu_bbq_rd16(buf + 5) == 74u);

	/* The same datagram inside a QMUX frame: both length fields have to follow. */
	qmux[0] = VAYU_BBQ_QMUX_IF_TYPE;
	vayu_bbq_wr16(qmux + 1, VAYU_BBQ_QMUX_HDR - 1u + sizeof(wda_rx));
	qmux[3] = 0x80;                     /* from the modem */
	qmux[4] = 0x1a;                     /* WDA */
	qmux[5] = 0x01;                     /* client id */
	memcpy(qmux + VAYU_BBQ_QMUX_HDR, wda_rx, sizeof(wda_rx));
	len = vayu_bbq_wda_normalize_resp(qmux, VAYU_BBQ_QMUX_HDR + sizeof(wda_rx), buf, sizeof(buf), 0, &st);
	CHECK(len == VAYU_BBQ_QMUX_HDR + 81u);
	CHECK(st.framing == 1u);
	CHECK(vayu_bbq_rd16(buf + 1) == len - 1u);
	CHECK(buf[3] == 0x80 && buf[4] == 0x1a && buf[5] == 0x01);
	CHECK(memcmp(buf + VAYU_BBQ_QMUX_HDR, wda_rx_normalized, 81) == 0);
	CHECK(vayu_bbq_rd16(buf + VAYU_BBQ_QMUX_HDR + 5) == 74u);
}

static void
test_apple_strip(void)
{
	static const uint8_t types[15] = {
		0x90, 0x91, 0x9b, 0x9c, 0xaa, 0xae, 0xaf, 0xbd, 0xc1, 0xc2, 0xd0, 0xd1, 0xdd, 0xa1, 0xa2
	};
	static const uint8_t keep[] = { 0x8f, 0x92, 0x9d, 0xa0, 0xa3, 0xde, 0x00, 0xff, 0x2d, 0x10 };
	uint8_t buf[256], copy[256], dst[256];
	const uint8_t *tlvs;
	struct vayu_bbq_norm_stats st;
	size_t w = 0, tlv_len;
	uint32_t len, vlen;

	for (size_t i = 0; i < sizeof(types); i++) {
		CHECK(vayu_bbq_wds_tlv_stripped(types[i]) == 1);
	}
	for (size_t i = 0; i < sizeof(keep); i++) {
		CHECK(vayu_bbq_wds_tlv_stripped(keep[i]) == 0);
	}
	CHECK(vayu_bbq_wds_tlv_stripped(0x8fu) == 0 && vayu_bbq_wds_tlv_stripped(0x92u) == 0);
	CHECK(vayu_bbq_wds_tlv_stripped(0xdfu) == 0 && vayu_bbq_wds_tlv_stripped(0xffu) == 0);

	/* result, then every Apple type, then a TLV that belongs to the modem's own vocabulary */
	w = put_sdu_header(buf, VAYU_BBQ_QMI_RESPONSE, 7, 0x002d, 0);
	w += put_u32(buf + w, 0x02, 0);
	for (size_t i = 0; i < sizeof(types); i++) {
		w += put_u32(buf + w, types[i], (uint32_t)(0x100 + i));
	}
	w += put_tlv(buf + w, 0x2d, (const uint8_t *)"vayu", 4);
	tlv_len = w - VAYU_BBQ_QMI_HDR;
	vayu_bbq_wr16(buf + 5, (uint32_t)tlv_len);
	CHECK(vayu_bbq_tlv_scan(buf + VAYU_BBQ_QMI_HDR, (uint32_t)tlv_len) == 1);

	memcpy(copy, buf, w);
	len = vayu_bbq_qmi_tlv_strip(copy, (uint32_t)w, &st);
	CHECK(len == VAYU_BBQ_QMI_HDR + 14u);
	CHECK(st.stripped == 15u);
	CHECK(st.tlv_in == tlv_len);
	CHECK(st.tlv_out == 14u);
	CHECK(st.changed == 1);
	CHECK(vayu_bbq_rd16(copy + 5) == 14u);
	CHECK(memcmp(copy, buf, 5) == 0);   /* everything but the TLV length field */
	tlvs = copy + VAYU_BBQ_QMI_HDR;
	CHECK(vayu_bbq_tlv_scan(tlvs, 14) == 1);
	for (size_t i = 0; i < sizeof(types); i++) {
		CHECK(vayu_bbq_tlv_find(tlvs, 14, types[i], &vlen) == NULL);
	}
	CHECK(vayu_bbq_tlv_find(tlvs, 14, 0x02, &vlen) != NULL && vlen == 4u);
	CHECK(vayu_bbq_tlv_find(tlvs, 14, 0x2d, &vlen) != NULL && vlen == 4u);
	CHECK(memcmp(vayu_bbq_tlv_find(tlvs, 14, 0x2d, &vlen), "vayu", 4) == 0);

	/* The copy entry point writes the same bytes and leaves its input alone. */
	len = vayu_bbq_qmi_tlv_strip_copy(buf, (uint32_t)w, dst, sizeof(dst), &st);
	CHECK(len == VAYU_BBQ_QMI_HDR + 14u);
	CHECK(memcmp(dst, copy, len) == 0);
	CHECK(vayu_bbq_rd16(buf + 5) == tlv_len);
	CHECK(memcmp(buf + w - 4, "vayu", 4) == 0);

	/* Nothing to drop: the buffer comes back as it was, flagged as unchanged. */
	memcpy(dst, buf, VAYU_BBQ_QMI_HDR + 7);
	vayu_bbq_wr16(dst + 5, 7);
	len = vayu_bbq_qmi_tlv_strip(dst, VAYU_BBQ_QMI_HDR + 7, &st);
	CHECK(len == VAYU_BBQ_QMI_HDR + 7u);
	CHECK(st.stripped == 0u && st.changed == 0);
}

static void
test_normalize_variants(void)
{
	uint8_t buf[128], out[128];
	uint8_t ep[8];
	struct vayu_bbq_norm_stats st;
	const uint8_t *tlvs;
	size_t w;
	uint32_t len, tlen;

	/* An eight-byte 0x17 carries endpoint and interface: k90 writes 4 and 1 there. */
	vayu_bbq_wr32(ep, 0xdeadbeefu);
	vayu_bbq_wr32(ep + 4, 0xfeedfaceu);
	w = put_sdu_header(buf, VAYU_BBQ_QMI_RESPONSE, 1, 0x0020, 0);
	w += put_u32(buf + w, 0x02, 0);
	w += put_u32(buf + w, 0x16, 0x3f);
	w += put_tlv(buf + w, 0x17, ep, sizeof(ep));
	tlen = (uint32_t)(w - VAYU_BBQ_QMI_HDR);
	vayu_bbq_wr16(buf + 5, tlen);
	len = vayu_bbq_wda_normalize_resp(buf, (uint32_t)w, out, sizeof(out), 0, &st);
	CHECK(len == w);
	tlvs = out + VAYU_BBQ_QMI_HDR;
	CHECK(vayu_bbq_tlv_find(tlvs, tlen, 0x17, NULL) != NULL);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, tlen, 0x17, NULL)) == VAYU_BBQ_WDA_EP_EMBEDDED);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, tlen, 0x17, NULL) + 4) == VAYU_BBQ_WDA_IFACE_EMBEDDED);
	CHECK(vayu_bbq_rd32(vayu_bbq_tlv_find(tlvs, tlen, 0x16, NULL)) == 2048u);
	CHECK(st.rewritten == 2u);            /* 0x16 0x3f -> 2048 and the 0x17 endpoint pair */

	/* A reply without 0x16 or 0x1c: nothing is added, the missing sizes stay missing. */
	w = put_sdu_header(buf, VAYU_BBQ_QMI_RESPONSE, 1, 0x0020, 0);
	w += put_u32(buf + w, 0x02, 0);
	w += put_u32(buf + w, 0x11, 2);
	tlen = (uint32_t)(w - VAYU_BBQ_QMI_HDR);
	vayu_bbq_wr16(buf + 5, tlen);
	len = vayu_bbq_wda_normalize_resp(buf, (uint32_t)w, out, sizeof(out), 0, &st);
	CHECK(len == w);
	CHECK(st.dl_size_old == 0u && st.dl_size_new == 0u);
	CHECK(st.stripped == 0u && st.changed == 0);
	CHECK(vayu_bbq_tlv_find(out + VAYU_BBQ_QMI_HDR, tlen, 0x16, NULL) == NULL);

	/* An Apple TLV in a reply survives by default and goes with VAYU_BBQ_NORM_STRIP_APPLE. */
	w = put_sdu_header(buf, VAYU_BBQ_QMI_RESPONSE, 1, 0x0020, 0);
	w += put_u32(buf + w, 0x02, 0);
	w += put_u32(buf + w, 0x90, 1);
	w += put_u32(buf + w, 0x16, 0x3f);
	tlen = (uint32_t)(w - VAYU_BBQ_QMI_HDR);
	vayu_bbq_wr16(buf + 5, tlen);
	len = vayu_bbq_wda_normalize_resp(buf, (uint32_t)w, out, sizeof(out), 0, &st);
	CHECK(len == w && st.stripped == 0u);
	CHECK(vayu_bbq_tlv_find(out + VAYU_BBQ_QMI_HDR, tlen, 0x90, NULL) != NULL);
	len = vayu_bbq_wda_normalize_resp(buf, (uint32_t)w, out, sizeof(out), VAYU_BBQ_NORM_STRIP_APPLE, &st);
	CHECK(len == w - 7u && st.stripped == 1u);
	tlen = (uint32_t)(len - VAYU_BBQ_QMI_HDR);
	CHECK(vayu_bbq_tlv_find(out + VAYU_BBQ_QMI_HDR, tlen, 0x90, NULL) == NULL);
	CHECK(vayu_bbq_tlv_find(out + VAYU_BBQ_QMI_HDR, tlen, 0x16, NULL) != NULL);
}

static void
test_rejects(void)
{
	uint8_t buf[128], out[128];
	struct vayu_bbq_norm_stats st;
	uint32_t vlen;

	memset(out, 0x5a, sizeof(out));

	/* Not a 0x0020 response: a request, another message, an indication, no buffer at all. */
	memcpy(buf, wda_rx, sizeof(wda_rx));
	buf[0] = VAYU_BBQ_QMI_REQUEST;
	CHECK(vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx), out, sizeof(out), 0, &st) == 0);
	buf[0] = VAYU_BBQ_QMI_RESPONSE;
	vayu_bbq_wr16(buf + 3, VAYU_BBQ_WDA_GET_DATA_FORMAT);
	CHECK(vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx), out, sizeof(out), 0, &st) == 0);
	vayu_bbq_wr16(buf + 3, VAYU_BBQ_WDA_SET_DATA_FORMAT);
	buf[0] = VAYU_BBQ_QMI_INDICATION;
	CHECK(vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx), out, sizeof(out), 0, &st) == 0);
	CHECK(vayu_bbq_wda_normalize_resp(NULL, sizeof(wda_rx), out, sizeof(out), 0, &st) == 0);
	CHECK(vayu_bbq_wda_normalize_resp(wda_rx, sizeof(wda_rx), NULL, sizeof(out), 0, &st) == 0);
	CHECK(all_bytes(out, sizeof(out), 0x5a) == 1);

	/* Truncated: one byte short of the 85 the header promises. */
	CHECK(vayu_bbq_wda_normalize_resp(wda_rx, sizeof(wda_rx) - 1, out, sizeof(out), 0, &st) == 0);
	CHECK(all_bytes(out, sizeof(out), 0x5a) == 1);

	/* Shorter than a QMI header; and an output buffer smaller than the reply. */
	CHECK(vayu_bbq_wda_normalize_resp(wda_rx, 6, out, sizeof(out), 0, &st) == 0);
	CHECK(vayu_bbq_wda_normalize_resp(wda_rx, 0, out, sizeof(out), 0, &st) == 0);
	CHECK(vayu_bbq_wda_normalize_resp(wda_rx, sizeof(wda_rx), out, sizeof(wda_rx) - 1, 0, &st) == 0);

	/* A TLV whose length runs past its field: 0x16 claims 0xffff bytes. */
	memcpy(buf, wda_rx, sizeof(wda_rx));
	buf[54] = 0xff;
	buf[55] = 0xff;
	CHECK(vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx), out, sizeof(out), 0, &st) == 0);
	CHECK(vayu_bbq_tlv_scan(buf + VAYU_BBQ_QMI_HDR, 78) == 0);

	/* The declared TLV field is longer than the buffer holds. */
	memcpy(buf, wda_rx, sizeof(wda_rx));
	vayu_bbq_wr16(buf + 5, 78 + 1);
	CHECK(vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx), out, sizeof(out), 0, &st) == 0);

	/* The declared field matches the buffer, but two bytes at the end are not a TLV. */
	memset(buf, 0, sizeof(buf));
	memcpy(buf, wda_rx, sizeof(wda_rx));
	buf[85] = 0x16;
	buf[86] = 0x00;
	vayu_bbq_wr16(buf + 5, 80);
	CHECK(vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx) + 2, out, sizeof(out), 0, &st) == 0);

	/* A length field that keeps only part of the SDU. */
	memcpy(buf, wda_rx, sizeof(wda_rx));
	vayu_bbq_wr16(buf + 5, 40);
	CHECK(vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx), out, sizeof(out), 0, &st) == 0);

	/* The strip entry points reject the same buffers and never half-rebuild one. */
	memcpy(buf, wda_rx, sizeof(wda_rx));
	CHECK(vayu_bbq_qmi_tlv_strip(buf, sizeof(wda_rx) - 1, &st) == 0);
	CHECK(vayu_bbq_qmi_tlv_strip(buf, 5, &st) == 0);
	CHECK(vayu_bbq_qmi_tlv_strip(NULL, sizeof(wda_rx), &st) == 0);
	CHECK(vayu_bbq_qmi_tlv_strip_copy(wda_rx, sizeof(wda_rx), buf, 8, &st) == 0);
	CHECK(vayu_bbq_qmi_tlv_strip_copy(NULL, sizeof(wda_rx), buf, sizeof(buf), &st) == 0);
	CHECK(vayu_bbq_qmi_tlv_strip_copy(wda_rx, sizeof(wda_rx), NULL, sizeof(buf), &st) == 0);

	/* The TLV helpers on their own. */
	CHECK(vayu_bbq_tlv_scan(NULL, 0) == 1);
	CHECK(vayu_bbq_tlv_scan(NULL, 4) == 0);
	CHECK(vayu_bbq_tlv_find(NULL, 4, 0x01, &vlen) == NULL);
	CHECK(vayu_bbq_tlv_scan(wda_rx + VAYU_BBQ_QMI_HDR, 77) == 0);   /* ends inside a TLV */
	CHECK(vayu_bbq_tlv_scan(wda_rx + VAYU_BBQ_QMI_HDR, 79) == 0);   /* one byte too far */
	CHECK(vayu_bbq_tlv_scan(wda_rx + VAYU_BBQ_QMI_HDR, 2) == 0);    /* not even a header */

	/* QMUX framing is believed only when its length field agrees with the buffer. */
	memcpy(buf, wda_rx, sizeof(wda_rx));
	buf[0] = VAYU_BBQ_QMUX_IF_TYPE;
	vayu_bbq_wr16(buf + 1, 4);
	CHECK(vayu_bbq_wda_normalize_resp(buf, sizeof(wda_rx), out, sizeof(out), 0, &st) == 0);

	/* A stats pointer is optional everywhere. */
	CHECK(vayu_bbq_wda_normalize_resp(wda_rx, sizeof(wda_rx), out, sizeof(out), 0, NULL) == 81u);
	CHECK(vayu_bbq_qmi_tlv_strip(out, 81, NULL) == 81u);
	CHECK(vayu_bbq_qmi_tlv_strip_copy(wda_rx, sizeof(wda_rx), out, sizeof(out), NULL) ==
	    sizeof(wda_rx));   /* the modem's reply carries no Apple TLV: nothing to drop */
}

static void
test_predicates(void)
{
	static const uint32_t bad[] = { 1, 2, 63, 0x3f, 576, 1499 };
	static const uint32_t good[] = { 0, 1500, 1501, 2048, 0x3800, 0xffff, 0xffffffffu };
	static const uint16_t apple[] = { 0x00a1, 0x00e2, 0x5562 };
	static const uint16_t plain[] = {
		0x0000, 0x0001, 0x0003, 0x0022, 0x00a2, 0x00e1, 0x00e3, 0x5561, 0x5563, 0xffff
	};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		CHECK(vayu_bbq_wda_dl_size_bad(bad[i]) == 1);
	}
	for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
		CHECK(vayu_bbq_wda_dl_size_bad(good[i]) == 0);
	}
	for (size_t i = 0; i < sizeof(apple) / sizeof(apple[0]); i++) {
		CHECK(vayu_bbq_nas_is_apple_private(apple[i]) == 1);
	}
	for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
		CHECK(vayu_bbq_nas_is_apple_private(plain[i]) == 0);
	}
	CHECK(VAYU_BBQ_WDA_DL_SIZE_FIX == 2048u);
	CHECK(VAYU_BBQ_MTU == 1500u);
	CHECK(vayu_bbq_wda_dl_size_bad(VAYU_BBQ_MTU) == 0);
	CHECK(vayu_bbq_wda_dl_size_bad(VAYU_BBQ_WDA_DL_SIZE_FIX) == 0);
}

/*
 * Bounds fuzz, deterministic: a real-shaped WDA reply -- result, every Apple TLV, the 63-byte
 * downlink bound, and the modem's own keepers -- mutated at a few bytes and handed to the two
 * entry points with a varying output window. Any call may accept or reject any buffer, but it must
 * never write outside the `room` bytes it was given, never return a length its own output does not
 * describe, and never return more than it was handed: that is the "strictly safe on buffer length"
 * property the normalizer claims.
 */
static uint32_t rng_state = 0x31415926u;

static uint32_t
rng(void)
{
	uint32_t x = rng_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x;
	return x;
}

static size_t
build_mixed_sdu(uint8_t *p)
{
	static const uint8_t types[15] = {
		0x90, 0x91, 0x9b, 0x9c, 0xaa, 0xae, 0xaf, 0xbd, 0xc1, 0xc2, 0xd0, 0xd1, 0xdd, 0xa1, 0xa2
	};
	size_t w = put_sdu_header(p, VAYU_BBQ_QMI_RESPONSE, 3, 0x0020, 0);

	w += put_u32(p + w, 0x02, 0);
	for (size_t i = 0; i < sizeof(types); i++) {
		w += put_u32(p + w, types[i], (uint32_t)(0x100 + i));
	}
	w += put_u32(p + w, 0x16, 0x3f);
	w += put_tlv(p + w, 0x2d, (const uint8_t *)"vayu", 4);
	vayu_bbq_wr16(p + 5, (uint32_t)(w - VAYU_BBQ_QMI_HDR));
	return w;
}

static void
test_fuzz(void)
{
	uint8_t mixed[160], input[160], guard[512];
	struct vayu_bbq_norm_stats st;
	unsigned accepted = 0, rejected = 0, stripped = 0, kept = 0;
	size_t mixed_len = build_mixed_sdu(mixed);

	for (unsigned iter = 0; iter < 20000; iter++) {
		/* every other case is the real f28 reply, which carries no Apple TLV at all */
		const uint8_t *src = (iter & 1u) != 0 ? mixed : wda_rx;
		size_t src_len = (iter & 1u) != 0 ? mixed_len : sizeof(wda_rx);
		size_t in_len = src_len - 4u + (rng() % 9u);
		size_t room = src_len - 8u + (rng() % 49u);
		uint8_t *out = guard + 64;
		uint32_t ret;

		memcpy(input, src, src_len);
		for (size_t i = src_len; i < in_len; i++) {
			input[i] = (uint8_t)rng();
		}
		for (unsigned flips = rng() % 3u; flips != 0; flips--) {
			input[rng() % in_len] ^= (uint8_t)(1u << (rng() % 8u));
		}

		memset(guard, 0xa5, sizeof(guard));
		ret = vayu_bbq_wda_normalize_resp(input, (uint32_t)in_len, out, (uint32_t)room, 0, &st);
		CHECK(all_bytes(guard, 64, 0xa5) == 1);
		CHECK(all_bytes(out + room, sizeof(guard) - 64u - room, 0xa5) == 1);
		if (ret == 0) {
			rejected++;
		} else {
			accepted++;
			CHECK(ret <= in_len);
			CHECK(ret >= VAYU_BBQ_QMI_HDR);
			CHECK(vayu_bbq_rd16(out + 5) == ret - VAYU_BBQ_QMI_HDR);
			CHECK(vayu_bbq_tlv_scan(out + VAYU_BBQ_QMI_HDR, ret - VAYU_BBQ_QMI_HDR) == 1);
			CHECK(st.out_len == ret);
			CHECK(vayu_bbq_tlv_find(out + VAYU_BBQ_QMI_HDR, ret - VAYU_BBQ_QMI_HDR, 0x10, NULL) == NULL);
		}
	}

	/* The same buffers through the in-place strip: bytes past `len` keep their value. */
	for (unsigned iter = 0; iter < 20000; iter++) {
		const uint8_t *src = (iter & 1u) != 0 ? mixed : wda_rx;
		size_t src_len = (iter & 1u) != 0 ? mixed_len : sizeof(wda_rx);
		size_t len = src_len - 4u + (rng() % 9u);
		uint32_t ret;

		memset(input, 0xa5, sizeof(input));
		memcpy(input, src, len < src_len ? len : src_len);
		for (size_t i = src_len; i < len; i++) {
			input[i] = (uint8_t)rng();
		}
		for (unsigned flips = rng() % 3u; flips != 0; flips--) {
			input[rng() % len] ^= (uint8_t)(1u << (rng() % 8u));
		}

		ret = vayu_bbq_qmi_tlv_strip(input, (uint32_t)len, &st);
		CHECK(all_bytes(input + len, sizeof(input) - len, 0xa5) == 1);
		if (ret == 0) {
			CHECK(st.stripped == 0);
		} else {
			CHECK(ret <= len);
			CHECK(vayu_bbq_rd16(input + 5) == ret - VAYU_BBQ_QMI_HDR);
			CHECK(vayu_bbq_tlv_scan(input + VAYU_BBQ_QMI_HDR, ret - VAYU_BBQ_QMI_HDR) == 1);
			for (uint8_t t = 0; t < 16u; t++) {
				uint8_t type = (uint8_t)(0x90u + t);

				if (vayu_bbq_wds_tlv_stripped(type)) {
					CHECK(vayu_bbq_tlv_find(input + VAYU_BBQ_QMI_HDR,
					    ret - VAYU_BBQ_QMI_HDR, type, NULL) == NULL);
				}
			}
			if (st.stripped != 0) {
				stripped++;
			} else {
				kept++;
			}
		}
	}

	printf("fuzz: normalize %u accepted / %u rejected, strip %u stripped / %u unchanged\n",
	    accepted, rejected, stripped, kept);
	CHECK(accepted != 0 && rejected != 0);
	CHECK(stripped != 0 && kept != 0);
}

int
main(void)
{
	test_dump_shape();
	test_dump_normalize();
	test_dump_in_place_and_qmux();
	test_apple_strip();
	test_normalize_variants();
	test_rejects();
	test_predicates();
	test_fuzz();

	printf("test_f31_bb_qmux: %d checks, %d failure(s)\n", checks, failures);
	return failures != 0;
}
