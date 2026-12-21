/*
 * mac13_jpeg_enc.h -- Self-contained C11 Baseline DCT YCbCr 4:4:4 JFIF JPEG encoder.
 *
 * Zero external library dependencies (no libjpeg, no libm, no AppKit/ImageIO required):
 * compiles cleanly with `-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined`
 * on both Linux hosts and macOS 13.4 arm64.
 *
 * Produces standards-compliant ITU-T T.81 / JFIF 1.01 Baseline DCT (SOF0, 8-bit,
 * 3-component YCbCr 4:4:4) JPEG files with standard Annex K quantization and Huffman
 * tables, exact 8x8 forward DCT, proper 0xFF->0xFF 0x00 entropy byte stuffing, and
 * strict bounds/error checking on every write.
 */
#ifndef MAC13_JPEG_ENC_H
#define MAC13_JPEG_ENC_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Precomputed cos((2*x + 1) * u * pi / 16) table (no libm dependency). */
static const float kMac13DctCos[8][8] = {
	{  1.00000000f,  0.98078528f,  0.92387953f,  0.83146961f,
	   0.70710678f,  0.55557023f,  0.38268343f,  0.19509032f },
	{  1.00000000f,  0.83146961f,  0.38268343f, -0.19509032f,
	  -0.70710678f, -0.98078528f, -0.92387953f, -0.55557023f },
	{  1.00000000f,  0.55557023f, -0.38268343f, -0.98078528f,
	  -0.70710678f,  0.19509032f,  0.92387953f,  0.83146961f },
	{  1.00000000f,  0.19509032f, -0.92387953f, -0.55557023f,
	   0.70710678f,  0.83146961f, -0.38268343f, -0.98078528f },
	{  1.00000000f, -0.19509032f, -0.92387953f,  0.55557023f,
	   0.70710678f, -0.83146961f, -0.38268343f,  0.98078528f },
	{  1.00000000f, -0.55557023f, -0.38268343f,  0.98078528f,
	  -0.70710678f, -0.19509032f,  0.92387953f, -0.83146961f },
	{  1.00000000f, -0.83146961f,  0.38268343f,  0.19509032f,
	  -0.70710678f,  0.98078528f, -0.92387953f,  0.55557023f },
	{  1.00000000f, -0.98078528f,  0.92387953f, -0.83146961f,
	   0.70710678f, -0.55557023f,  0.38268343f, -0.19509032f },
};

/* ITU-T T.81 zig-zag scan order */
static const uint8_t kMac13ZigZag[64] = {
	 0,  1,  8, 16,  9,  2,  3, 10,
	17, 24, 32, 25, 18, 11,  4,  5,
	12, 19, 26, 33, 40, 48, 41, 34,
	27, 20, 13,  6,  7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36,
	29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46,
	53, 60, 61, 54, 47, 55, 62, 63,
};

/* Annex K Table K.1: standard luminance quantization table (natural order) */
static const uint8_t kMac13QuantY[64] = {
	16, 11, 10, 16, 24, 40, 51, 61,
	12, 12, 14, 19, 26, 58, 60, 55,
	14, 13, 16, 24, 40, 57, 69, 56,
	14, 17, 22, 29, 51, 87, 80, 62,
	18, 22, 37, 56, 68,109,103, 77,
	24, 35, 55, 64, 81,104,113, 92,
	49, 64, 78, 87,103,121,120,101,
	72, 92, 95, 98,112,100,103, 99,
};

/* Annex K Table K.2: standard chrominance quantization table (natural order) */
static const uint8_t kMac13QuantC[64] = {
	17, 18, 24, 47, 99, 99, 99, 99,
	18, 21, 26, 66, 99, 99, 99, 99,
	24, 26, 56, 99, 99, 99, 99, 99,
	47, 66, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
};

/* Annex K Table K.3: Luminance DC Huffman bits & values */
static const uint8_t kMac13BitsDcLum[16] = {
	0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0
};
static const uint8_t kMac13ValsDcLum[12] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11
};

/* Annex K Table K.4: Chrominance DC Huffman bits & values */
static const uint8_t kMac13BitsDcChr[16] = {
	0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0
};
static const uint8_t kMac13ValsDcChr[12] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11
};

/* Annex K Table K.5: Luminance AC Huffman bits & values */
static const uint8_t kMac13BitsAcLum[16] = {
	0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125
};
static const uint8_t kMac13ValsAcLum[162] = {
	0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12,
	0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
	0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08,
	0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
	0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16,
	0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
	0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39,
	0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
	0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
	0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
	0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
	0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
	0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98,
	0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
	0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
	0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
	0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4,
	0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
	0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
	0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
	0xf9, 0xfa,
};

/* Annex K Table K.6: Chrominance AC Huffman bits & values */
static const uint8_t kMac13BitsAcChr[16] = {
	0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119
};
static const uint8_t kMac13ValsAcChr[162] = {
	0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21,
	0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
	0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91,
	0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
	0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34,
	0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
	0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38,
	0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
	0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
	0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
	0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78,
	0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
	0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96,
	0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
	0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
	0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
	0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2,
	0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
	0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9,
	0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
	0xf9, 0xfa,
};

typedef struct {
	uint16_t code[256];
	uint8_t  len[256];
} mac13_huff_table_t;

typedef struct {
	FILE    *fp;
	uint8_t  buf[4096];
	size_t   buf_used;
	uint32_t bit_buf;
	int      bit_count;
	int      err;
	size_t   total_bytes;
} mac13_jpeg_writer_t;

static void
mac13_huff_build(const uint8_t bits[16], const uint8_t *vals, mac13_huff_table_t *tbl)
{
	memset(tbl, 0, sizeof(*tbl));
	uint32_t code = 0u;
	size_t idx = 0u;
	for (int len = 1; len <= 16; len++) {
		for (int i = 0; i < (int)bits[len - 1]; i++) {
			uint8_t sym = vals[idx++];
			tbl->code[sym] = (uint16_t)code;
			tbl->len[sym] = (uint8_t)len;
			code++;
		}
		code <<= 1;
	}
}

static void
mac13_jw_flush_buf(mac13_jpeg_writer_t *jw)
{
	if (jw->err != 0 || jw->buf_used == 0u) {
		return;
	}
	if (fwrite(jw->buf, 1u, jw->buf_used, jw->fp) != jw->buf_used) {
		jw->err = errno ? -errno : -EIO;
	}
	jw->buf_used = 0u;
}

static inline void
mac13_jw_put_byte(mac13_jpeg_writer_t *jw, uint8_t b)
{
	if (jw->err != 0) {
		return;
	}
	if (jw->buf_used == sizeof(jw->buf)) {
		mac13_jw_flush_buf(jw);
		if (jw->err != 0) {
			return;
		}
	}
	jw->buf[jw->buf_used++] = b;
	jw->total_bytes++;
}

static void
mac13_jw_put_bytes(mac13_jpeg_writer_t *jw, const uint8_t *data, size_t n)
{
	for (size_t i = 0u; i < n; i++) {
		mac13_jw_put_byte(jw, data[i]);
	}
}

static inline void
mac13_jw_put_be16(mac13_jpeg_writer_t *jw, uint16_t v)
{
	mac13_jw_put_byte(jw, (uint8_t)(v >> 8));
	mac13_jw_put_byte(jw, (uint8_t)(v & 0xffu));
}

static inline void
mac13_jw_put_bits(mac13_jpeg_writer_t *jw, uint32_t bits, int nbits)
{
	if (nbits <= 0 || jw->err != 0) {
		return;
	}
	uint32_t mask = (nbits >= 32) ? 0xffffffffu : ((1u << nbits) - 1u);
	jw->bit_buf = (jw->bit_buf << nbits) | (bits & mask);
	jw->bit_count += nbits;
	while (jw->bit_count >= 8) {
		jw->bit_count -= 8;
		uint8_t out = (uint8_t)((jw->bit_buf >> jw->bit_count) & 0xffu);
		mac13_jw_put_byte(jw, out);
		if (out == 0xffu) {
			/* JPEG entropy byte stuffing */
			mac13_jw_put_byte(jw, 0x00u);
		}
	}
}

static void
mac13_jw_flush_bits(mac13_jpeg_writer_t *jw)
{
	if (jw->bit_count > 0) {
		int pad = 8 - jw->bit_count;
		mac13_jw_put_bits(jw, (1u << pad) - 1u, pad);
	}
}

static void
mac13_jpeg_scale_quant(const uint8_t base[64], int quality, uint8_t out_zz[64], float inv_q[64])
{
	if (quality < 1) quality = 1;
	if (quality > 100) quality = 100;
	int scale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);
	for (int i = 0; i < 64; i++) {
		int v = ((int)base[i] * scale + 50) / 100;
		if (v < 1) v = 1;
		if (v > 255) v = 255;
		inv_q[i] = 1.0f / (float)v;
	}
	for (int k = 0; k < 64; k++) {
		int idx = kMac13ZigZag[k];
		int v = ((int)base[idx] * scale + 50) / 100;
		if (v < 1) v = 1;
		if (v > 255) v = 255;
		out_zz[k] = (uint8_t)v;
	}
}

/* 2D separable 8x8 forward DCT (input already level-shifted by -128). */
static void
mac13_jpeg_fdct_8x8(const float in[64], float out[64])
{
	float tmp[64];
	/* Horizontal 1D DCT */
	for (int y = 0; y < 8; y++) {
		const float *row = &in[y * 8];
		for (int u = 0; u < 8; u++) {
			float sum = 0.0f;
			for (int x = 0; x < 8; x++) {
				sum += row[x] * kMac13DctCos[x][u];
			}
			float alpha = (u == 0) ? 0.35355339f : 0.5f;
			tmp[y * 8 + u] = sum * alpha;
		}
	}
	/* Vertical 1D DCT */
	for (int u = 0; u < 8; u++) {
		for (int v = 0; v < 8; v++) {
			float sum = 0.0f;
			for (int y = 0; y < 8; y++) {
				sum += tmp[y * 8 + u] * kMac13DctCos[y][v];
			}
			float alpha = (v == 0) ? 0.35355339f : 0.5f;
			out[v * 8 + u] = sum * alpha;
		}
	}
}

static inline int
mac13_jpeg_bit_category(int val)
{
	int v = (val < 0) ? -val : val;
	int nbits = 0;
	while (v > 0) {
		v >>= 1;
		nbits++;
	}
	return nbits;
}

static void
mac13_jpeg_encode_block(mac13_jpeg_writer_t *jw, const float block[64],
    const float inv_q[64], const mac13_huff_table_t *dc_tbl,
    const mac13_huff_table_t *ac_tbl, int *prev_dc)
{
	float dct[64];
	int qcoeff[64];
	mac13_jpeg_fdct_8x8(block, dct);

	for (int k = 0; k < 64; k++) {
		int idx = kMac13ZigZag[k];
		float scaled = dct[idx] * inv_q[idx];
		qcoeff[k] = (scaled >= 0.0f) ? (int)(scaled + 0.5f) : (int)(scaled - 0.5f);
	}

	/* Encode DC difference */
	int dc = qcoeff[0];
	int diff = dc - *prev_dc;
	*prev_dc = dc;

	int cat = mac13_jpeg_bit_category(diff);
	if (cat > 11) cat = 11;
	mac13_jw_put_bits(jw, dc_tbl->code[cat], dc_tbl->len[cat]);
	if (cat > 0) {
		uint32_t vbits = (diff < 0) ? (uint32_t)(diff - 1) : (uint32_t)diff;
		mac13_jw_put_bits(jw, vbits, cat);
	}

	/* Find last non-zero AC coefficient */
	int last_nz = 63;
	while (last_nz > 0 && qcoeff[last_nz] == 0) {
		last_nz--;
	}

	int zero_run = 0;
	for (int k = 1; k <= last_nz; k++) {
		int v = qcoeff[k];
		if (v == 0) {
			zero_run++;
			if (zero_run == 16) {
				/* ZRL (0xF0) */
				mac13_jw_put_bits(jw, ac_tbl->code[0xf0], ac_tbl->len[0xf0]);
				zero_run = 0;
			}
			continue;
		}
		int acat = mac13_jpeg_bit_category(v);
		if (acat > 10) acat = 10;
		uint8_t sym = (uint8_t)((zero_run << 4) | acat);
		mac13_jw_put_bits(jw, ac_tbl->code[sym], ac_tbl->len[sym]);
		uint32_t vbits = (v < 0) ? (uint32_t)(v - 1) : (uint32_t)v;
		mac13_jw_put_bits(jw, vbits, acat);
		zero_run = 0;
	}

	if (last_nz < 63) {
		/* EOB (0x00) */
		mac13_jw_put_bits(jw, ac_tbl->code[0x00], ac_tbl->len[0x00]);
	}
}

static void
mac13_jw_write_dht(mac13_jpeg_writer_t *jw, uint8_t tc_th,
    const uint8_t bits[16], const uint8_t *vals, size_t nvals)
{
	mac13_jw_put_byte(jw, 0xffu);
	mac13_jw_put_byte(jw, 0xc4u);
	mac13_jw_put_be16(jw, (uint16_t)(2u + 1u + 16u + nvals));
	mac13_jw_put_byte(jw, tc_th);
	mac13_jw_put_bytes(jw, bits, 16u);
	mac13_jw_put_bytes(jw, vals, nvals);
}

/*
 * Write RGB888 image as a valid Baseline JFIF JPEG file.
 * Returns 0 on success (optionally setting *out_bytes), negative -errno on failure.
 */
static int
mac13_write_jpeg(const char *path, const uint8_t *rgb, uint32_t w, uint32_t h,
    int quality, size_t *out_bytes)
{
	if (path == NULL || path[0] == '\0' || rgb == NULL ||
	    w == 0u || h == 0u || w > 65535u || h > 65535u) {
		return -EINVAL;
	}
	if (quality < 1) quality = 1;
	if (quality > 100) quality = 100;

	FILE *fp = fopen(path, "wb");
	if (fp == NULL) {
		return -errno;
	}

	mac13_jpeg_writer_t jw;
	memset(&jw, 0, sizeof(jw));
	jw.fp = fp;

	uint8_t qy_zz[64], qc_zz[64];
	float inv_qy[64], inv_qc[64];
	mac13_jpeg_scale_quant(kMac13QuantY, quality, qy_zz, inv_qy);
	mac13_jpeg_scale_quant(kMac13QuantC, quality, qc_zz, inv_qc);

	mac13_huff_table_t dc_lum, ac_lum, dc_chr, ac_chr;
	mac13_huff_build(kMac13BitsDcLum, kMac13ValsDcLum, &dc_lum);
	mac13_huff_build(kMac13BitsAcLum, kMac13ValsAcLum, &ac_lum);
	mac13_huff_build(kMac13BitsDcChr, kMac13ValsDcChr, &dc_chr);
	mac13_huff_build(kMac13BitsAcChr, kMac13ValsAcChr, &ac_chr);

	/* SOI */
	mac13_jw_put_byte(&jw, 0xffu);
	mac13_jw_put_byte(&jw, 0xd8u);

	/* APP0 JFIF 1.01 */
	static const uint8_t kApp0[] = {
		0xffu, 0xe0u, 0x00u, 0x10u,
		'J', 'F', 'I', 'F', 0x00u,
		0x01u, 0x01u, 0x00u,
		0x00u, 0x01u, 0x00u, 0x01u,
		0x00u, 0x00u
	};
	mac13_jw_put_bytes(&jw, kApp0, sizeof(kApp0));

	/* DQT (table 0 = Y, table 1 = Cb/Cr) */
	mac13_jw_put_byte(&jw, 0xffu);
	mac13_jw_put_byte(&jw, 0xdbu);
	mac13_jw_put_be16(&jw, 67u);
	mac13_jw_put_byte(&jw, 0x00u);
	mac13_jw_put_bytes(&jw, qy_zz, 64u);

	mac13_jw_put_byte(&jw, 0xffu);
	mac13_jw_put_byte(&jw, 0xdbu);
	mac13_jw_put_be16(&jw, 67u);
	mac13_jw_put_byte(&jw, 0x01u);
	mac13_jw_put_bytes(&jw, qc_zz, 64u);

	/* SOF0 (Baseline DCT, 8-bit, 3 components YCbCr 4:4:4) */
	mac13_jw_put_byte(&jw, 0xffu);
	mac13_jw_put_byte(&jw, 0xc0u);
	mac13_jw_put_be16(&jw, 17u);
	mac13_jw_put_byte(&jw, 8u);
	mac13_jw_put_be16(&jw, (uint16_t)h);
	mac13_jw_put_be16(&jw, (uint16_t)w);
	mac13_jw_put_byte(&jw, 3u);
	/* Component 1: Y, 1x1 sampling, quant table 0 */
	mac13_jw_put_byte(&jw, 1u); mac13_jw_put_byte(&jw, 0x11u); mac13_jw_put_byte(&jw, 0u);
	/* Component 2: Cb, 1x1 sampling, quant table 1 */
	mac13_jw_put_byte(&jw, 2u); mac13_jw_put_byte(&jw, 0x11u); mac13_jw_put_byte(&jw, 1u);
	/* Component 3: Cr, 1x1 sampling, quant table 1 */
	mac13_jw_put_byte(&jw, 3u); mac13_jw_put_byte(&jw, 0x11u); mac13_jw_put_byte(&jw, 1u);

	/* DHT */
	mac13_jw_write_dht(&jw, 0x00u, kMac13BitsDcLum, kMac13ValsDcLum, sizeof(kMac13ValsDcLum));
	mac13_jw_write_dht(&jw, 0x10u, kMac13BitsAcLum, kMac13ValsAcLum, sizeof(kMac13ValsAcLum));
	mac13_jw_write_dht(&jw, 0x01u, kMac13BitsDcChr, kMac13ValsDcChr, sizeof(kMac13ValsDcChr));
	mac13_jw_write_dht(&jw, 0x11u, kMac13BitsAcChr, kMac13ValsAcChr, sizeof(kMac13ValsAcChr));

	/* SOS */
	mac13_jw_put_byte(&jw, 0xffu);
	mac13_jw_put_byte(&jw, 0xdau);
	mac13_jw_put_be16(&jw, 12u);
	mac13_jw_put_byte(&jw, 3u);
	mac13_jw_put_byte(&jw, 1u); mac13_jw_put_byte(&jw, 0x00u);
	mac13_jw_put_byte(&jw, 2u); mac13_jw_put_byte(&jw, 0x11u);
	mac13_jw_put_byte(&jw, 3u); mac13_jw_put_byte(&jw, 0x11u);
	mac13_jw_put_byte(&jw, 0u);  /* Ss */
	mac13_jw_put_byte(&jw, 63u); /* Se */
	mac13_jw_put_byte(&jw, 0u);  /* Ah/Al */

	int prev_y = 0, prev_cb = 0, prev_cr = 0;
	float blk_y[64], blk_cb[64], blk_cr[64];

	for (uint32_t by = 0u; by < h && jw.err == 0; by += 8u) {
		for (uint32_t bx = 0u; bx < w && jw.err == 0; bx += 8u) {
			for (uint32_t dy = 0u; dy < 8u; dy++) {
				uint32_t sy = (by + dy < h) ? (by + dy) : (h - 1u);
				for (uint32_t dx = 0u; dx < 8u; dx++) {
					uint32_t sx = (bx + dx < w) ? (bx + dx) : (w - 1u);
					const uint8_t *p = rgb + ((size_t)sy * w + sx) * 3u;
					float r = (float)p[0];
					float g = (float)p[1];
					float b = (float)p[2];
					/* Full-range JFIF BT.601 RGB -> YCbCr level-shifted by -128 */
					size_t idx = (size_t)(dy * 8u + dx);
					blk_y[idx]  = ( 0.29900f * r + 0.58700f * g + 0.11400f * b) - 128.0f;
					blk_cb[idx] = (-0.16874f * r - 0.33126f * g + 0.50000f * b);
					blk_cr[idx] = ( 0.50000f * r - 0.41869f * g - 0.08131f * b);
				}
			}
			mac13_jpeg_encode_block(&jw, blk_y,  inv_qy, &dc_lum, &ac_lum, &prev_y);
			mac13_jpeg_encode_block(&jw, blk_cb, inv_qc, &dc_chr, &ac_chr, &prev_cb);
			mac13_jpeg_encode_block(&jw, blk_cr, inv_qc, &dc_chr, &ac_chr, &prev_cr);
		}
	}

	mac13_jw_flush_bits(&jw);
	/* EOI */
	mac13_jw_put_byte(&jw, 0xffu);
	mac13_jw_put_byte(&jw, 0xd9u);
	mac13_jw_flush_buf(&jw);

	int close_rc = 0;
	if (fflush(fp) != 0) {
		close_rc = errno ? -errno : -EIO;
	}
	if (fclose(fp) != 0 && close_rc == 0) {
		close_rc = errno ? -errno : -EIO;
	}
	if (jw.err != 0) {
		return jw.err;
	}
	if (close_rc != 0) {
		return close_rc;
	}
	if (out_bytes != NULL) {
		*out_bytes = jw.total_bytes;
	}
	return 0;
}

#endif /* MAC13_JPEG_ENC_H */
