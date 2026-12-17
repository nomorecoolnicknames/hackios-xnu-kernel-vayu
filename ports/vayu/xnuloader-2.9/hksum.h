/*
 * The slots' sums (loader 2.9, boot_menu_sum=1): CRC-32 and SHA-256 fed a piece at a time, and the two lines the
 * phone's Diagnostics page shows of them.
 *
 * hakios sum (HakiOS UEFI, 3207566: "a flashed partition checked from the phone itself") is what this is for: the
 * Tri-Boot's slots are in the flash, and a header that says a payload's SHA-256 is worth nothing until the phone
 * itself reads that payload back and computes it. A payload is up to 64 MiB, so the sums are fed the blocks as they
 * arrive (hk_sha256_update / hk_crc32_update) rather than over a copy of the whole thing.
 *
 * Self-contained as hkboot.h is, and its SHA-256 is that header's one block function: the same arithmetic the loader
 * checks a slot's payload with, so that a sum here and the check of hkboot_load_slot() cannot disagree.
 */
#ifndef XNULOADER_HKSUM_H
#define XNULOADER_HKSUM_H

#include <stdint.h>
#include "hkboot.h"             /* hkboot_sha256_block(): one 64-byte block of SHA-256, as FIPS 180-4 has it */

#if defined(__GNUC__)
#define HK_SUM_UNUSED __attribute__((unused))
#else
#define HK_SUM_UNUSED
#endif

/* ---- SHA-256, a piece at a time (FIPS 180-4; the output is hkboot_sha256()'s, byte for byte) ---- */

struct hk_sha256 {
	uint32_t h[8];
	uint8_t buf[64];                /* the bytes of the block being filled */
	uint32_t fill;                  /* how many of them there are */
	uint64_t bytes;                 /* the whole message, for the length at the end */
};

static HK_SUM_UNUSED void
hk_sha256_init(struct hk_sha256 *s)
{
	static const uint32_t iv[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu,
		0x1f83d9abu, 0x5be0cd19u };

	for (unsigned i = 0; i < 8; i++) {
		s->h[i] = iv[i];
	}
	for (unsigned i = 0; i < sizeof(s->buf); i++) {
		s->buf[i] = 0;
	}
	s->fill = 0;
	s->bytes = 0;
}

static HK_SUM_UNUSED void
hk_sha256_update(struct hk_sha256 *s, const uint8_t *p, uint64_t n)
{
	if (p == NULL) {
		return;
	}
	if (s->fill >= 64) {
		s->fill = 0;            /* (an update after a final: that one ended its message, this one begins another) */
	}
	s->bytes += n;
	while (n != 0) {
		uint32_t take = 64u - s->fill;

		if (take > n) {
			take = (uint32_t)n;
		}
		for (uint32_t i = 0; i < take; i++) {
			s->buf[s->fill + i] = p[i];
		}
		s->fill += take;
		p += take;
		n -= take;
		if (s->fill == 64) {
			hkboot_sha256_block(s->h, s->buf);
			s->fill = 0;
		}
	}
}

static HK_SUM_UNUSED void
hk_sha256_final(struct hk_sha256 *s, uint8_t out[32])
{
	uint64_t bits = s->bytes * 8;

	if (s->fill >= 64) {
		s->fill = 0;            /* (final twice: the second one would write past the block it is filling) */
	}
	s->buf[s->fill++] = 0x80;
	if (s->fill > 56) {
		while (s->fill < 64) {
			s->buf[s->fill++] = 0;
		}
		hkboot_sha256_block(s->h, s->buf);
		s->fill = 0;
	}
	while (s->fill < 56) {
		s->buf[s->fill++] = 0;
	}
	for (unsigned i = 0; i < 8; i++) {
		s->buf[56 + i] = (uint8_t)(bits >> (8 * (7u - i)));
	}
	hkboot_sha256_block(s->h, s->buf);
	for (unsigned i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(s->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)s->h[i];
	}
}

/* ---- CRC-32, a piece at a time (IEEE 802.3 as the GPT and hkboot.h's header field have it) ---- */

struct hk_crc32 {
	uint32_t c;
};

/*
 * The table its byte loop needs: the eight shifts of every byte, made once at the first update (256 words of the
 * loader's .data). A payload of 64 MiB is 64 million bytes through this: a table, not eight shifts a byte -- the sums of
 * two slots are 128 MiB, and the Diagnostics page is meant to answer while someone is looking at it.
 */
static uint32_t hk_crc32_table[256];
static int hk_crc32_table_made;

static HK_SUM_UNUSED void
hk_crc32_make_table(void)
{
	if (hk_crc32_table_made) {
		return;
	}
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;

		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
		}
		hk_crc32_table[i] = c;
	}
	hk_crc32_table_made = 1;
}

static HK_SUM_UNUSED void
hk_crc32_init(struct hk_crc32 *c)
{
	c->c = 0xffffffffu;
}

static HK_SUM_UNUSED void
hk_crc32_update(struct hk_crc32 *c, const uint8_t *p, uint64_t n)
{
	if (p == NULL) {
		return;
	}
	hk_crc32_make_table();
	for (uint64_t i = 0; i < n; i++) {
		c->c = (c->c >> 8) ^ hk_crc32_table[(c->c ^ p[i]) & 0xffu];
	}
}

static HK_SUM_UNUSED uint32_t
hk_crc32_final(const struct hk_crc32 *c)
{
	return ~c->c;
}

/* ---- what one slot's sum says, in the two lines the Diagnostics page has room for ---- */

struct hk_slot_sum {
	const char *part;               /* "darwin" / "ios27" / "macos" (the header's part_name, or the image's own) */
	char label[33];                 /* the slot's own label, as its header has it ("" when it has none) */
	uint32_t payload_size;          /* the header's payload_size */
	uint32_t payload_blocks;        /* the header's payload_blocks */
	uint32_t header_crc32;          /* the header's own CRC-32, which the probe already checked */
	uint32_t payload_crc32;         /* CRC-32 of the payload, read back from the flash */
	uint8_t payload_sha256[32];     /* what the header says the payload's SHA-256 is */
	uint8_t read_sha256[32];        /* what was read back */
	int read_ok;                    /* 1: the payload was read; 0: it was not (nothing is claimed) */
	int has_expected;               /* 1: a header says what the SHA-256 must be (the image's own payload has none) */
	int sum_ok;                     /* 1: the two SHA-256s are the same */
};

#define HK_SUM_LINE 72                  /* the Diagnostics page's line, boot_menu.c's menu.diag[] */

static HK_SUM_UNUSED unsigned
hk_sum_put(char *out, unsigned cap, unsigned at, const char *s)
{
	while (*s != 0) {
		if (at + 1 < cap) {
			out[at++] = *s;
		}
		s++;
	}
	if (cap != 0) {
		out[at < cap ? at : cap - 1] = 0;
	}
	return at;
}

static HK_SUM_UNUSED unsigned
hk_sum_put_num(char *out, unsigned cap, unsigned at, uint64_t v, unsigned base)
{
	char t[24], o[24];
	unsigned i = 0, k = 0;

	do {
		t[i++] = "0123456789abcdef"[v % base];
		v /= base;
	} while (v != 0 && i < sizeof(t));
	while (i != 0) {
		o[k++] = t[--i];
	}
	o[k] = 0;
	return hk_sum_put(out, cap, at, o);
}

static HK_SUM_UNUSED unsigned
hk_sum_put_hex(char *out, unsigned cap, unsigned at, const uint8_t *p, unsigned n)
{
	static const char hex[] = "0123456789abcdef";

	for (unsigned i = 0; i < n; i++) {
		char two[3];

		two[0] = hex[p[i] >> 4];
		two[1] = hex[p[i] & 15];
		two[2] = 0;
		at = hk_sum_put(out, cap, at, two);
	}
	return at;
}

/*
 * The first line of a slot's sum: "41943040 B, 10240 blocks, crc 1a2b3c4d". The bytes and the blocks are the
 * header's (what the slot claims), the CRC-32 the payload's own (what the flash has).
 */
static HK_SUM_UNUSED unsigned
hk_sum_line(char *out, unsigned cap, const struct hk_slot_sum *s)
{
	unsigned at = 0;

	at = hk_sum_put_num(out, cap, at, s->payload_size, 10);
	at = hk_sum_put(out, cap, at, " B, ");
	at = hk_sum_put_num(out, cap, at, s->payload_blocks, 10);
	at = hk_sum_put(out, cap, at, " blocks, crc ");
	if (s->read_ok) {
		at = hk_sum_put_num(out, cap, at, s->payload_crc32, 16);
	} else {
		at = hk_sum_put(out, cap, at, "not read");
	}
	return at;
}

/*
 * The second line: the payload's SHA-256 in full against the header's -- "sha <64 hex> OK", or BAD, or "not read" when
 * boot_menu_sum=1 is not on this image's line (a payload is up to 64 MiB of flash, and nothing is read for nothing).
 */
static HK_SUM_UNUSED unsigned
hk_sum_sha_line(char *out, unsigned cap, const struct hk_slot_sum *s)
{
	unsigned at = 0;

	if (!s->read_ok) {
		return hk_sum_put(out, cap, at, "sha not read (boot_menu_sum=1 asks)");
	}
	at = hk_sum_put(out, cap, at, "sha ");
	at = hk_sum_put_hex(out, cap, at, s->read_sha256, 32);
	if (!s->has_expected) {
		return at;              /* (the image's own payload: there is no header to be right or wrong against) */
	}
	return hk_sum_put(out, cap, at, s->sum_ok ? " OK" : " BAD");
}

#endif /* XNULOADER_HKSUM_H */
