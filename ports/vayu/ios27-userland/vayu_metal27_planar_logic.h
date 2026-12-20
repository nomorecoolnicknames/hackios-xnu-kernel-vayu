/*
 * vayu_metal27_planar_logic.h -- Pure C11 validation, layout math, and row-by-row
 * readback/refresh helpers for bi-planar NV12 ('420f'/'420v') and 10-bit bi-planar
 * ('x420'/'xf20'/'p420') IOSurface textures on iOS 27 (Round f38).
 *
 * Strictly opt-in behind default-off (=0) boot-args:
 *   vayu_i27_f38=1          umbrella gate for Round f38 iOS 27 fixes
 *   vayu_metal27_planar=1   enable plane-aware shadow + GPU->CPU writeback on commit
 *   vayu_metal27_planar=2   try direct 64B-aligned GPU plane wrap first, shadow fallback
 *   vayu_metal27_ui_clean=1 enable blit/resolve shadow sync, BT.2020 YCbCr, descriptor swizzle
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_METAL27_PLANAR_LOGIC_H
#define VAYU_METAL27_PLANAR_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* FourCCs for bi-planar YCbCr IOSurfaces (big-endian ASCII) */
#define VAYU_FOURCC_420F	0x34323066u	/* '420f' NV12 full-range 8-bit */
#define VAYU_FOURCC_420V	0x34323076u	/* '420v' NV12 video-range 8-bit */
#define VAYU_FOURCC_X420	0x78343230u	/* 'x420' bi-planar 10-bit video */
#define VAYU_FOURCC_XF20	0x78663230u	/* 'xf20' bi-planar 10-bit full */
#define VAYU_FOURCC_P420	0x70343230u	/* 'p420' bi-planar 10-bit */

/* Metal MTLPixelFormat numeric constants (MTLPixelFormat.h) */
#define VAYU_MTL_FMT_A8_UNORM		1u
#define VAYU_MTL_FMT_R8_UNORM		10u
#define VAYU_MTL_FMT_R8_SNORM		12u
#define VAYU_MTL_FMT_R8_UINT		13u
#define VAYU_MTL_FMT_R8_SINT		14u
#define VAYU_MTL_FMT_R16_UNORM		20u
#define VAYU_MTL_FMT_R16_UINT		23u
#define VAYU_MTL_FMT_R16_FLOAT		25u
#define VAYU_MTL_FMT_RG8_UNORM		30u
#define VAYU_MTL_FMT_RG8_SNORM		32u
#define VAYU_MTL_FMT_RG8_UINT		33u
#define VAYU_MTL_FMT_RG8_SINT		34u
#define VAYU_MTL_FMT_RG16_UNORM		60u
#define VAYU_MTL_FMT_RG16_UINT		63u
#define VAYU_MTL_FMT_RG16_FLOAT		65u

/* Metal MTLTextureUsage bitmask */
#define VAYU_MTL_USAGE_UNKNOWN		0u
#define VAYU_MTL_USAGE_SHADER_READ	1u
#define VAYU_MTL_USAGE_SHADER_WRITE	2u
#define VAYU_MTL_USAGE_RENDER_TARGET	4u
#define VAYU_MTL_USAGE_PIXEL_FMT_VIEW	16u

/* Adreno 640 (a6xx) linear texture base & pitch alignment in bytes */
#define VAYU_A6XX_LINEAR_ALIGN		64u

struct vayu_planar_cfg {
	int umbrella;		/* vayu_i27_f38=1 */
	int planar_mode;	/* 0=off, 1=shadow+writeback, 2=direct-if-aligned else shadow */
	int ui_clean;		/* vayu_metal27_ui_clean=1 */
};

struct vayu_planar_spec {
	uint32_t fourcc;
	uint32_t plane_count;
	uint32_t plane_index;
	uint32_t pixel_format;
	uint32_t tex_width;
	uint32_t tex_height;
	uint32_t usage;
	uint32_t surface_width;
	uint32_t surface_height;
	uint64_t surface_alloc_size;
	uint64_t surface_base_offset;	/* kernel s->offset from BO start */
	uint32_t plane_width;
	uint32_t plane_height;
	uint64_t plane_offset;		/* baseOfPlane(p) - base(surface) */
	uint32_t plane_row_bytes;
};

struct vayu_planar_plan {
	uint32_t bpp;
	uint32_t copy_width;
	uint32_t copy_height;
	uint64_t row_copy_bytes;
	uint64_t gpu_buffer_offset;	/* surface_base_offset + plane_offset */
	uint64_t plane_span_bytes;	/* (copy_height - 1) * plane_row_bytes + row_copy_bytes */
	uint32_t pitch_align;		/* a6xx TEX_CONST_2.PITCHALIGN (0..log2(bpp)) */
	uint32_t effective_usage;	/* sanitized usage bits for backing texture */
	bool writable;			/* needs writeback if shadow-backed */
	bool can_direct_wrap;		/* 64B aligned offset & rowBytes inside allocSize */
};

enum vayu_planar_err {
	VAYU_PLANAR_OK = 0,
	VAYU_PLANAR_ERR_ARG = -1,
	VAYU_PLANAR_ERR_FOURCC = -2,
	VAYU_PLANAR_ERR_PLANE = -3,
	VAYU_PLANAR_ERR_FORMAT = -4,
	VAYU_PLANAR_ERR_DIMS = -5,
	VAYU_PLANAR_ERR_STRIDE = -6,
	VAYU_PLANAR_ERR_BOUNDS = -7,
	VAYU_PLANAR_ERR_USAGE = -8
};

/* ---- Boot-arg parser (whitespace-delimited exact token match, default 0) ---- */

static inline bool
vayu_planar_isspace(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static inline bool
vayu_planar_bootarg_int(const char *args, const char *key, int *out)
{
	size_t klen;
	const char *p;
	bool found = false;

	if (out != NULL) {
		*out = 0;
	}
	if (args == NULL || key == NULL || *key == '\0' || out == NULL) {
		return false;
	}
	klen = strlen(key);
	p = args;
	while (*p != '\0') {
		const char *tok, *end;

		while (*p != '\0' && vayu_planar_isspace(*p)) {
			p++;
		}
		tok = p;
		while (*p != '\0' && !vayu_planar_isspace(*p)) {
			p++;
		}
		end = p;
		if (end == tok) {
			continue;
		}
		if (*tok == '-') {
			tok++;
		}
		if ((size_t)(end - tok) > klen + 1 &&
		    memcmp(tok, key, klen) == 0 && tok[klen] == '=') {
			const char *val = tok + klen + 1;
			size_t vlen = (size_t)(end - val);
			int acc = 0;
			bool ok = (vlen > 0 && vlen <= 6);

			for (size_t i = 0; ok && i < vlen; i++) {
				if (val[i] < '0' || val[i] > '9') {
					ok = false;
				} else {
					acc = acc * 10 + (val[i] - '0');
				}
			}
			if (ok) {
				*out = acc;
				found = true;
			}
		}
	}
	return found;
}

static inline void
vayu_planar_cfg_parse(const char *bootargs, struct vayu_planar_cfg *cfg)
{
	int umb = 0, pmode = 0, uic = 0;

	if (cfg == NULL) {
		return;
	}
	cfg->umbrella = 0;
	cfg->planar_mode = 0;
	cfg->ui_clean = 0;
	if (bootargs == NULL) {
		return;
	}
	if (!vayu_planar_bootarg_int(bootargs, "vayu_i27_f38", &umb) || umb == 0) {
		return;
	}
	cfg->umbrella = 1;
	if (vayu_planar_bootarg_int(bootargs, "vayu_metal27_planar", &pmode) && pmode > 0) {
		cfg->planar_mode = (pmode >= 2) ? 2 : 1;
	}
	if (vayu_planar_bootarg_int(bootargs, "vayu_metal27_ui_clean", &uic) && uic != 0) {
		cfg->ui_clean = 1;
	}
}

/* ---- Bi-planar format & layout math ---- */

static inline bool
vayu_planar_fourcc_is_biplanar(uint32_t fourcc)
{
	return fourcc == VAYU_FOURCC_420F || fourcc == VAYU_FOURCC_420V ||
	    fourcc == VAYU_FOURCC_X420 || fourcc == VAYU_FOURCC_XF20 ||
	    fourcc == VAYU_FOURCC_P420;
}

/* Expected bytes-per-pixel for plane 0 (Y) or plane 1 (CbCr) of a bi-planar FourCC; 0 if invalid. */
static inline uint32_t
vayu_planar_expected_bpp(uint32_t fourcc, uint32_t plane_index)
{
	if (fourcc == VAYU_FOURCC_420F || fourcc == VAYU_FOURCC_420V) {
		if (plane_index == 0) return 1u;	/* Y: R8Unorm */
		if (plane_index == 1) return 2u;	/* UV: RG8Unorm */
		return 0u;
	}
	if (fourcc == VAYU_FOURCC_X420 || fourcc == VAYU_FOURCC_XF20 || fourcc == VAYU_FOURCC_P420) {
		if (plane_index == 0) return 2u;	/* Y16: R16Unorm */
		if (plane_index == 1) return 4u;	/* UV16: RG16Unorm */
		return 0u;
	}
	return 0u;
}

/* Bytes-per-pixel for plain single/two-channel MTLPixelFormats accepted on bi-planar planes. */
static inline uint32_t
vayu_planar_mtl_format_bpp(uint32_t pixel_format)
{
	switch (pixel_format) {
	case VAYU_MTL_FMT_A8_UNORM:
	case VAYU_MTL_FMT_R8_UNORM:
	case VAYU_MTL_FMT_R8_SNORM:
	case VAYU_MTL_FMT_R8_UINT:
	case VAYU_MTL_FMT_R8_SINT:
		return 1u;
	case VAYU_MTL_FMT_R16_UNORM:
	case VAYU_MTL_FMT_R16_UINT:
	case VAYU_MTL_FMT_R16_FLOAT:
	case VAYU_MTL_FMT_RG8_UNORM:
	case VAYU_MTL_FMT_RG8_SNORM:
	case VAYU_MTL_FMT_RG8_UINT:
	case VAYU_MTL_FMT_RG8_SINT:
		return 2u;
	case VAYU_MTL_FMT_RG16_UNORM:
	case VAYU_MTL_FMT_RG16_UINT:
	case VAYU_MTL_FMT_RG16_FLOAT:
		return 4u;
	default:
		return 0u;
	}
}

/* Whether MTLPixelFormat channel count matches the plane (1-channel for Y plane 0, 2-channel for UV plane 1). */
static inline bool
vayu_planar_format_matches_plane(uint32_t fourcc, uint32_t plane_index, uint32_t pixel_format)
{
	uint32_t want_bpp = vayu_planar_expected_bpp(fourcc, plane_index);
	uint32_t fmt_bpp = vayu_planar_mtl_format_bpp(pixel_format);

	if (want_bpp == 0u || fmt_bpp != want_bpp) {
		return false;
	}
	/* Disallow confusing R16Unorm (1-ch 2B) with RG8Unorm (2-ch 2B) on 8-bit plane 1 or 10-bit plane 0. */
	if (fourcc == VAYU_FOURCC_420F || fourcc == VAYU_FOURCC_420V) {
		if (plane_index == 0) {
			return pixel_format == VAYU_MTL_FMT_R8_UNORM ||
			    pixel_format == VAYU_MTL_FMT_R8_UINT ||
			    pixel_format == VAYU_MTL_FMT_R8_SINT ||
			    pixel_format == VAYU_MTL_FMT_R8_SNORM ||
			    pixel_format == VAYU_MTL_FMT_A8_UNORM;
		}
		if (plane_index == 1) {
			return pixel_format == VAYU_MTL_FMT_RG8_UNORM ||
			    pixel_format == VAYU_MTL_FMT_RG8_UINT ||
			    pixel_format == VAYU_MTL_FMT_RG8_SINT ||
			    pixel_format == VAYU_MTL_FMT_RG8_SNORM;
		}
	} else if (vayu_planar_fourcc_is_biplanar(fourcc)) {
		if (plane_index == 0) {
			return pixel_format == VAYU_MTL_FMT_R16_UNORM ||
			    pixel_format == VAYU_MTL_FMT_R16_UINT ||
			    pixel_format == VAYU_MTL_FMT_R16_FLOAT;
		}
		if (plane_index == 1) {
			return pixel_format == VAYU_MTL_FMT_RG16_UNORM ||
			    pixel_format == VAYU_MTL_FMT_RG16_UINT ||
			    pixel_format == VAYU_MTL_FMT_RG16_FLOAT;
		}
	}
	return false;
}

/* Overflow-safe validation & layout computation for one plane of a bi-planar IOSurface. */
static inline enum vayu_planar_err
vayu_planar_validate(const struct vayu_planar_spec *s, struct vayu_planar_plan *out)
{
	uint32_t bpp;
	uint64_t row_bytes_needed;
	uint64_t gpu_off;
	uint64_t plane_span;
	uint32_t clean_usage;
	uint32_t log2_bpp = 0;
	uint32_t pitch_align = 0;

	if (s == NULL || out == NULL) {
		return VAYU_PLANAR_ERR_ARG;
	}
	memset(out, 0, sizeof(*out));
	if (!vayu_planar_fourcc_is_biplanar(s->fourcc)) {
		return VAYU_PLANAR_ERR_FOURCC;
	}
	if (s->plane_count != 2u || s->plane_index >= s->plane_count) {
		return VAYU_PLANAR_ERR_PLANE;
	}
	if (!vayu_planar_format_matches_plane(s->fourcc, s->plane_index, s->pixel_format)) {
		return VAYU_PLANAR_ERR_FORMAT;
	}
	bpp = vayu_planar_expected_bpp(s->fourcc, s->plane_index);
	if (s->tex_width == 0u || s->tex_height == 0u ||
	    s->tex_width > 32767u || s->tex_height > 32767u ||
	    s->plane_width == 0u || s->plane_height == 0u ||
	    s->tex_width > s->plane_width || s->tex_height > s->plane_height) {
		return VAYU_PLANAR_ERR_DIMS;
	}
	/* Reject unknown/unsupported usage bits (PixelFormatView is harmless and stripped). */
	clean_usage = s->usage & ~VAYU_MTL_USAGE_PIXEL_FMT_VIEW;
	if ((clean_usage & ~(VAYU_MTL_USAGE_SHADER_READ | VAYU_MTL_USAGE_SHADER_WRITE |
	    VAYU_MTL_USAGE_RENDER_TARGET)) != 0u) {
		return VAYU_PLANAR_ERR_USAGE;
	}
	if (clean_usage == VAYU_MTL_USAGE_UNKNOWN) {
		clean_usage = VAYU_MTL_USAGE_SHADER_READ | VAYU_MTL_USAGE_SHADER_WRITE |
		    VAYU_MTL_USAGE_RENDER_TARGET;
	}
	row_bytes_needed = (uint64_t)s->tex_width * (uint64_t)bpp;
	if ((uint64_t)s->plane_row_bytes < row_bytes_needed) {
		return VAYU_PLANAR_ERR_STRIDE;
	}
	/* Overflow-safe bounds check inside the surface allocation. */
	if (s->surface_base_offset > UINT64_MAX - s->plane_offset) {
		return VAYU_PLANAR_ERR_BOUNDS;
	}
	gpu_off = s->surface_base_offset + s->plane_offset;
	if (s->tex_height > 1u &&
	    (uint64_t)(s->tex_height - 1u) > UINT64_MAX / (uint64_t)s->plane_row_bytes) {
		return VAYU_PLANAR_ERR_BOUNDS;
	}
	plane_span = (uint64_t)(s->tex_height - 1u) * (uint64_t)s->plane_row_bytes;
	if (plane_span > UINT64_MAX - row_bytes_needed) {
		return VAYU_PLANAR_ERR_BOUNDS;
	}
	plane_span += row_bytes_needed;
	if (s->surface_alloc_size != 0u) {
		if (gpu_off > s->surface_alloc_size ||
		    plane_span > s->surface_alloc_size - gpu_off) {
			return VAYU_PLANAR_ERR_BOUNDS;
		}
	}
	while ((1u << (log2_bpp + 1u)) <= bpp) {
		log2_bpp++;
	}
	while (pitch_align < log2_bpp &&
	    (s->plane_row_bytes % (VAYU_A6XX_LINEAR_ALIGN << (pitch_align + 1u))) == 0u) {
		pitch_align++;
	}
	out->bpp = bpp;
	out->copy_width = s->tex_width;
	out->copy_height = s->tex_height;
	out->row_copy_bytes = row_bytes_needed;
	out->gpu_buffer_offset = gpu_off;
	out->plane_span_bytes = plane_span;
	out->pitch_align = pitch_align;
	/* Always include ShaderRead so the GPU texture can also be sampled or blitted cleanly. */
	out->effective_usage = clean_usage | VAYU_MTL_USAGE_SHADER_READ;
	out->writable = (clean_usage & (VAYU_MTL_USAGE_SHADER_WRITE |
	    VAYU_MTL_USAGE_RENDER_TARGET)) != 0u;
	/* Direct GPU wrap requires 64-byte aligned base offset & pitch AND whole-row tail fit. */
	out->can_direct_wrap =
	    (gpu_off % VAYU_A6XX_LINEAR_ALIGN == 0u) &&
	    (s->plane_row_bytes % VAYU_A6XX_LINEAR_ALIGN == 0u) &&
	    (s->surface_alloc_size == 0u ||
	     ((uint64_t)s->plane_row_bytes <= (s->surface_alloc_size - gpu_off) / s->tex_height));
	return VAYU_PLANAR_OK;
}

/*
 * Row-by-row copy between a GPU linear texture (pitch = gpu_pitch) and a locked IOSurface plane
 * (pitch = plane_row_bytes).  Copies exactly `height` rows of `width * bpp` bytes, never writing
 * into row-padding bytes or past the plane boundary.
 */
static inline bool
vayu_planar_copy_rows(uint8_t *dst, uint64_t dst_pitch, const uint8_t *src, uint64_t src_pitch,
    uint32_t width, uint32_t height, uint32_t bpp)
{
	uint64_t row_bytes;

	if (dst == NULL || src == NULL || width == 0u || height == 0u || bpp == 0u) {
		return false;
	}
	row_bytes = (uint64_t)width * (uint64_t)bpp;
	if (dst_pitch < row_bytes || src_pitch < row_bytes) {
		return false;
	}
	for (uint32_t y = 0; y < height; y++) {
		memcpy(dst + (uint64_t)y * dst_pitch, src + (uint64_t)y * src_pitch,
		    (size_t)row_bytes);
	}
	return true;
}

/* Convenience: GPU shadow texture -> locked IOSurface plane (writeback on CB completion). */
static inline bool
vayu_planar_writeback_plane(uint8_t *plane_base, uint64_t plane_row_bytes,
    uint32_t plane_width, uint32_t plane_height,
    const uint8_t *gpu_base, uint64_t gpu_pitch,
    uint32_t tex_width, uint32_t tex_height, uint32_t bpp)
{
	uint32_t cw = tex_width < plane_width ? tex_width : plane_width;
	uint32_t ch = tex_height < plane_height ? tex_height : plane_height;

	return vayu_planar_copy_rows(plane_base, plane_row_bytes, gpu_base, gpu_pitch, cw, ch, bpp);
}

/* Convenience: locked IOSurface plane -> GPU shadow texture (refresh before Load / read). */
static inline bool
vayu_planar_refresh_plane(uint8_t *gpu_base, uint64_t gpu_pitch,
    uint32_t tex_width, uint32_t tex_height,
    const uint8_t *plane_base, uint64_t plane_row_bytes,
    uint32_t plane_width, uint32_t plane_height, uint32_t bpp)
{
	uint32_t cw = tex_width < plane_width ? tex_width : plane_width;
	uint32_t ch = tex_height < plane_height ? tex_height : plane_height;

	return vayu_planar_copy_rows(gpu_base, gpu_pitch, plane_base, plane_row_bytes, cw, ch, bpp);
}

/* Adreno 640 linear texture pitch formula matching hakios-metal texturePitch(): align(w*bpp, 64*bpp). */
static inline uint64_t
vayu_planar_a6xx_pitch(uint32_t width, uint32_t bpp)
{
	uint64_t unit = (uint64_t)VAYU_A6XX_LINEAR_ALIGN * (uint64_t)bpp;
	uint64_t raw = (uint64_t)width * (uint64_t)bpp;

	if (unit == 0u) {
		return 0u;
	}
	return (raw + unit - 1u) / unit * unit;
}

/* Packed swizzle key for CoreAnimation pipeline/texture cache (4x 8-bit channels). */
static inline uint32_t
vayu_metal_swizzle_key(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	if (r == 2u && g == 3u && b == 4u && a == 5u) {
		return 0u;	/* identity matches Metal's 0 key */
	}
	return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

#endif /* VAYU_METAL27_PLANAR_LOGIC_H */
