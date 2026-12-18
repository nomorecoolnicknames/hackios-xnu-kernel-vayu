/* I27-RESET: XNU debug.h v8 / PE_update_panic_crc; no memory or device writes. */
#ifndef PREVPANIC_H
#define PREVPANIC_H

#define PRAM_PANIC_MAGIC 0x46554e4bu
#define PRAM_CAL_MAGIC 0x49323743u
#define PRAM_CAL_SIZE 64u

static uint32_t
pram_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t
pram_crc32(const uint8_t *p, uint32_t n)
{
	uint32_t crc = ~0u;
	while (n--) {
		crc ^= *p++;
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
		}
	}
	return ~crc;
}

/* 0 invalid, 1 native panic, 2 calibration. XNU's CRC covers the whole region, not just used text. */
static int
pram_valid(const uint8_t *p, uint32_t n)
{
	if (n < PRAM_CAL_SIZE) {
		return 0;
	}
	if (pram_u32(p) == PRAM_CAL_MAGIC) {
		return pram_u32(p + 8) == 1 && pram_u32(p + 12) == PRAM_CAL_SIZE &&
		       pram_u32(p + 4) == pram_crc32(p + 8, PRAM_CAL_SIZE - 8) ? 2 : 0;
	}
	if (n < 225 || pram_u32(p) != PRAM_PANIC_MAGIC || pram_u32(p + 8) != 8 ||
	    pram_u32(p + 4) != pram_crc32(p + 8, n - 8)) {
		return 0;
	}
	for (unsigned off = 20; off < 44; off += 8) {
		uint32_t start = pram_u32(p + off), len = pram_u32(p + off + 4);
		if (start > n || len > n - start || (len != 0 && start < 225)) {
			return 0;
		}
	}
	return pram_u32(p + 24) != 0;
}
#endif
