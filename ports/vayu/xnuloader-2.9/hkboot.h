/*
 * HKBOOT01: the one-block header that says what an XNU payload slot of a partition holds, and the two checks it
 * carries (loader 2.8, the Tri-Boot: iOS 16.5, iOS 27 and macOS 13.4 on one phone).
 *
 * A slot is one block at `header_lba` of its partition, the header, and `payload_blocks` blocks of "XNUP" payload
 * from the block after it. The header is written from the computer (xnuloader/mkboot_slot.py) and only read here
 * (hkboot_probe_slot / hkboot_load_slot, loader.c): nothing of a slot is ever written, and a slot's payload reaches
 * PAYLOAD_BASE only once its SHA-256 is the header's.
 *
 *   0   u64 magic "HKBOOT01"      8  u32 version (1)          12  u32 os_kind
 *   16  u32 payload_size          20 u32 header_crc32         24  u64 payload_blocks
 *   32  sha256 of the payload[32] 64 char label[32]           96  char part_name[16]
 *   112 u32 flags                 116 u32 reserved            120 char extra_cmdline[256]
 *   376 pad[136] to 512; the other 3584 bytes of the block are zero. Little-endian.
 *
 * This header is self-contained (uint8_t/uint32_t/uint64_t and nothing else, no UEFI, no libc and no loader
 * helper), so that the host tools hold the same format as the loader: mkboot_slot.py writes it, test_hkboot.py
 * checks the Python struct against these lines, and loader.c reads it. Where a line here and the loader's own
 * constants meet (PAYLOAD_MAX_SIZE, the slots' places) it is said.
 */
#ifndef XNULOADER_HKBOOT_H
#define XNULOADER_HKBOOT_H

#include <stdint.h>

#define HKBOOT_MAGIC    0x3130544f4f424b48ULL /* "HKBOOT01", little-endian at offset 0 */
#define HKBOOT_VERSION  1u
#define HKBOOT_OS_IOS16 1u
#define HKBOOT_OS_IOS27 2u
#define HKBOOT_OS_MACOS 3u
#define HKBOOT_FLAG_XNU12377  (1u << 0)        /* the payload is an xnu-12377 one (the word "xnu=12377" too) */
#define HKBOOT_FLAG_MACOS_UFS (1u << 1)        /* the payload wants macOS's UFS slice (the word "macos_ufs=1" too) */

#define HKBOOT_HEADER_BYTES 512u               /* what of the block the header fills */
#define HKBOOT_BLOCK_BYTES  4096u              /* the block it is, as UFS gives it */
/* The payload RAM the loader has behind PAYLOAD_BASE (loader.c PAYLOAD_MAX_SIZE): a slot's payload fits in it or is
 * not taken. The slots' own limits are smaller (see HKBOOT_SLOT_*_MAX below). */
#define HKBOOT_PAYLOAD_MAX  0x04000000u

/*
 * Where the Tri-Boot's two payload slots are, in blocks of their partition: iOS 27's in "ios27" (sda34, 6291456
 * blocks: its read-only root up to 6275071, the header at 6275072, the payload behind it), macOS's in "macos"
 * (sda35, 8388608 blocks: sys up to 3670015, the header at 3670016, the payload behind it, the layout block at
 * 3686399). Each max is the payload blocks the slot has room for -- the iOS 27 one ends with its partition, the
 * macOS one 16383 blocks before the layout block.
 */
#define HKBOOT_SLOT_IOS27_LBA 6275072ULL
#define HKBOOT_SLOT_IOS27_MAX 16383u
#define HKBOOT_SLOT_MACOS_LBA 3670016ULL
#define HKBOOT_SLOT_MACOS_MAX 16382u

struct hkboot_header {
	uint64_t magic;              /* offset 0:   HKBOOT_MAGIC */
	uint32_t version;            /* offset 8:   HKBOOT_VERSION */
	uint32_t os_kind;            /* offset 12:  HKBOOT_OS_* */
	uint32_t payload_size;       /* offset 16:  bytes of XNUP payload following the header */
	uint32_t header_crc32;       /* offset 20:  CRC-32 of the block's first 512 bytes with this field zero */
	uint64_t payload_blocks;     /* offset 24:  ceil(payload_size / 4096), from header_lba + 1 on */
	uint8_t payload_sha256[32];  /* offset 32:  SHA-256 of the payload's first payload_size bytes */
	char label[32];              /* offset 64:  the menu's label, NUL-terminated, e.g. "iOS 27 (HakiOS)" */
	char part_name[16];          /* offset 96:  the partition it belongs to ("darwin" / "ios27" / "macos") */
	uint32_t flags;              /* offset 112: HKBOOT_FLAG_* */
	uint32_t reserved;           /* offset 116: 0 */
	char extra_cmdline[256];     /* offset 120: boot-args the slot adds to the payload's own, NUL-terminated */
	uint8_t pad[136];            /* offset 376: zero, to 512 */
};

/* The block's first 512 bytes, with no padding on any compiler: the layout test_hkboot.py checks too. */
_Static_assert(sizeof(struct hkboot_header) == HKBOOT_HEADER_BYTES, "struct hkboot_header is 512 bytes");

/* What a header that is right says (its own copies, so that a caller may keep it past the block's buffer) */
struct hkboot_slot_info {
	uint32_t os_kind, flags, payload_size, payload_blocks;
	uint8_t payload_sha256[32];
	char label[33];                 /* the header's, NUL-terminated */
	char part_name[17];
	char extra_cmdline[257];
};

/* 1: the two strings are the same (the loader's str_eq is declared later than this header is included) */
static int
hkboot_str_eq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* CRC-32 as GPT and this header's field use it (IEEE 802.3, reflected, 0xedb88320; the loader's ufs_crc32 too) */
static uint32_t
hkboot_crc32(const uint8_t *p, uint64_t n)
{
	uint32_t c = 0xffffffffu;

	for (uint64_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
		}
	}
	return ~c;
}

/* one 64-byte block of SHA-256's compression (FIPS 180-4), big-endian words as the standard has them */
static void
hkboot_sha256_block(uint32_t h[8], const uint8_t *p)
{
	static const uint32_t k[64] = {
		0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
		0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
		0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
		0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
		0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
		0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
		0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
	};
	uint32_t w[64], a, b, c, d, e, f, g, hh;

	for (int i = 0; i < 16; i++) {
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 |
		    (uint32_t)p[4 * i + 3];
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = (w[i - 15] >> 7 | w[i - 15] << 25) ^ (w[i - 15] >> 18 | w[i - 15] << 14) ^ (w[i - 15] >> 3);
		uint32_t s1 = (w[i - 2] >> 17 | w[i - 2] << 15) ^ (w[i - 2] >> 19 | w[i - 2] << 13) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t s1 = (e >> 6 | e << 26) ^ (e >> 11 | e << 21) ^ (e >> 25 | e << 7);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = hh + s1 + ch + k[i] + w[i];
		uint32_t s0 = (a >> 2 | a << 30) ^ (a >> 13 | a << 19) ^ (a >> 22 | a << 10);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = s0 + maj;

		hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
	}
	h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
}

/* SHA-256 of data[0..len-1], the 32 bytes into out (FIPS 180-4: the length is the bit count, big-endian, last) */
static void
hkboot_sha256(const uint8_t *data, uint64_t len, uint8_t out[32])
{
	uint32_t h[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu,
	    0x5be0cd19u };
	uint8_t tail[128];
	uint64_t full = len & ~63ULL, rest = len - full, tail_len;

	for (uint64_t off = 0; off < full; off += 64) {
		hkboot_sha256_block(h, data + off);
	}
	for (unsigned i = 0; i < sizeof(tail); i++) {
		tail[i] = 0;
	}
	for (uint64_t i = 0; i < rest; i++) {
		tail[i] = data[full + i];
	}
	tail[rest] = 0x80;
	tail_len = rest + 1 + 8 <= 64 ? 64 : 128;
	for (int i = 0; i < 8; i++) {
		tail[tail_len - 1 - (uint64_t)i] = (uint8_t)((len * 8) >> (8 * i));
	}
	hkboot_sha256_block(h, tail);
	if (tail_len == 128) {
		hkboot_sha256_block(h, tail + 64);
	}
	for (int i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(h[i] >> 8);
		out[4 * i + 3] = (uint8_t)h[i];
	}
}

/* the little-endian fields of a block, as the header has them */
static uint32_t
hkboot_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
hkboot_le64(const uint8_t *p)
{
	uint64_t v = 0;

	for (int i = 7; i >= 0; i--) {
		v = v << 8 | p[i];
	}
	return v;
}

/*
 * One block as an HKBOOT01 header, checked: its magic, its version, its CRC-32 (with the field itself zero), the
 * partition it says it is for (want_part NULL: any), and its payload's size and blocks (1 .. HKBOOT_PAYLOAD_MAX,
 * at most max_payload_blocks blocks). NULL, with *out filled, or why it is not one. Read only; the payload itself
 * is not looked at here (hkboot_load_slot: its magic and its SHA-256).
 */
static const char *
hkboot_header_parse(const uint8_t *block, const char *want_part, uint32_t max_payload_blocks,
    struct hkboot_slot_info *out)
{
	uint8_t check[HKBOOT_HEADER_BYTES];
	uint64_t blocks;
	uint32_t crc, i;

	if (hkboot_le64(block) != HKBOOT_MAGIC) {
		return "no HKBOOT01 header there";
	}
	crc = hkboot_le32(block + 20);
	for (i = 0; i < sizeof(check); i++) {
		check[i] = block[i];
	}
	check[20] = check[21] = check[22] = check[23] = 0;
	if (hkboot_crc32(check, sizeof(check)) != crc) {
		return "its CRC-32 is wrong";
	}
	if (hkboot_le32(block + 8) != HKBOOT_VERSION) {
		return "a version this loader does not know";
	}
	for (i = 0; i < 16 && block[96 + i] != 0; i++) {
		out->part_name[i] = (char)block[96 + i];
	}
	out->part_name[i] = 0;
	if (want_part != NULL && !hkboot_str_eq(out->part_name, want_part)) {
		return "it is for another partition (its part_name)";
	}
	out->os_kind = hkboot_le32(block + 12);
	out->payload_size = hkboot_le32(block + 16);
	blocks = hkboot_le64(block + 24);
	out->flags = hkboot_le32(block + 112);
	for (i = 0; i < 32; i++) {
		out->payload_sha256[i] = block[32 + i];
	}
	for (i = 0; i < 32 && block[64 + i] != 0; i++) {
		out->label[i] = (char)block[64 + i];
	}
	out->label[i] = 0;
	for (i = 0; i < 256 && block[120 + i] != 0; i++) {
		out->extra_cmdline[i] = (char)block[120 + i];
	}
	out->extra_cmdline[i] = 0;
	if (out->payload_size == 0 || out->payload_size > HKBOOT_PAYLOAD_MAX) {
		return "its payload size is none, or more than the payload's RAM";
	}
	if (blocks == 0 || blocks > max_payload_blocks || blocks * HKBOOT_BLOCK_BYTES < out->payload_size) {
		return "its payload blocks are none, more than the slot has room for, or fewer than its size needs";
	}
	out->payload_blocks = (uint32_t)blocks;
	return NULL;
}

#endif /* XNULOADER_HKBOOT_H */
