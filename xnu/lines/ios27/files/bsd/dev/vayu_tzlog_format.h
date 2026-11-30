/* I27-RESET: wire layout from vayu-r-oss drivers/firmware/qcom/tz_log.c. */
#ifndef VAYU_TZLOG_FORMAT_H
#define VAYU_TZLOG_FORMAT_H

struct vayu_diag_ring {
	uint32_t off, len;
	uint16_t wrap, pos;
};

static inline uint32_t
vayu_diag_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline bool
vayu_diag_span(uint32_t off, uint32_t len, uint32_t size)
{
	return off <= size && len <= size - off;
}

static inline bool
vayu_diag_ring(const uint8_t *p, uint32_t size, bool hyp, struct vayu_diag_ring *r)
{
	uint32_t pos;
	if (size < 40) {
		return false;
	}
	if (hyp) {
		if (vayu_diag_u32(p + 4) > 8) {
			return false;
		}
		r->off = vayu_diag_u32(p + 8);
		r->len = vayu_diag_u32(p + 16);
		pos = vayu_diag_u32(p + 12);
	} else {
		if ((vayu_diag_u32(p + 4) >> 16) <= 2 || vayu_diag_u32(p + 8) > 8) {
			return false;       /* legacy TZ logs have no wrap/position header */
		}
		r->off = vayu_diag_u32(p + 28);
		r->len = vayu_diag_u32(p + 32);
		if (r->off < 44 || !vayu_diag_span(r->off - 4, 4, size)) {
			return false;
		}
		pos = vayu_diag_u32(p + r->off - 4);
	}
	if (r->off < 40 || (r->off & 3) || r->len == 0 || r->len > 65535 || !vayu_diag_span(r->off, r->len, size)) {
		return false;
	}
	r->wrap = pos & 0xffff;
	r->pos = pos >> 16;
	return r->pos < r->len;
}

/* The producer is sampled with a 16-bit wrap counter. A reset/overrun yields at most one ring. */
static inline uint32_t
vayu_diag_new_bytes(const struct vayu_diag_ring *r, uint16_t wrap, uint16_t pos)
{
	uint16_t laps = (uint16_t)(r->wrap - wrap);
	if (laps == 0 && r->pos >= pos) {
		return r->pos - pos;
	}
	if (laps == 1 && r->pos < pos) {
		return r->len - pos + r->pos;
	}
	return r->len;
}
#endif
