/*
 * vayu_mac13_wallpaper_f46_logic.h -- Freestanding C11/C++17 host-testable policy logic
 * for Task F46-07 (macOS 13.4 Black Wallpaper & Metal VTMTSComputeFunction 202 > 64 Fix).
 *
 * Root Cause (proven from mac13_f45_5140.log vs aq60 HakiosMetal-Dock-196.log):
 *   f10-mac-ul-f45/userland/src/HakiosMetalCA.m had T5+T6 consumers checking
 *   getenv("HAKIOS_METAL_CC") (hm_full_function_constants(), hm_function_argument_encoder(),
 *   compiler.cpp compilerSwitches()) and render.cpp checking getenv("HAKIOS_METAL_RT_BARRIER"),
 *   but NEVER parsed metal_cc= or metal_rt_barrier= from kern.bootargs or called setenv().
 *   Consequently HAKIOS_METAL_CC was always NULL even with metal_cc=255 in cmdline:
 *     - hm_full_function_constants() returned NO -> hm_constants_capacity() capped at 64
 *     - VTMTSComputeFunction (202 declared FCs) was truncated to 64 -> compiled with 53 resources
 *       instead of 14/13/9/11 and wrote all zeros into Dock's wallpaper IOSurface (black desktop).
 *     - WindowServer also missed kCcScratchSsa (0x04), running ~13.7x slower on fixed_frag_lpf_cpf.
 *     - metal_rt_barrier=1 was also never forwarded to HAKIOS_METAL_RT_BARRIER.
 *
 * Zero OS/SDK dependencies; compiles cleanly under C11 and C++17 with -Wall -Wextra -Werror.
 */
#ifndef VAYU_MAC13_WALLPAPER_F46_LOGIC_H
#define VAYU_MAC13_WALLPAPER_F46_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * 1. Metal Compiler Switch Bits (metal_cc=N -> HAKIOS_METAL_CC)
 * ========================================================================= */

#define VAYU_F46_CC_NULL_SAMPLE        (1u << 0) /* 0x01: fold null-texture samples to 0 */
#define VAYU_F46_CC_DEAD_SCRATCH       (1u << 1) /* 0x02: drop stores to never-loaded scratch */
#define VAYU_F46_CC_SCRATCH_SSA        (1u << 2) /* 0x04: T1 scratch -> SSA (13.7x faster WS) */
#define VAYU_F46_CC_FULL_FC            (1u << 3) /* 0x08: T5 1024-entry FC extractor (VTMTS 202 FCs) */
#define VAYU_F46_CC_SCRATCH_OBJECTS    (1u << 4) /* 0x10: T6 per-object scratch -> SSA (compute) */
#define VAYU_F46_CC_COMPUTE_DOUBLE     (1u << 5) /* 0x20: T6 compute wave128 when safe */
#define VAYU_F46_CC_RESOURCE_CONSTANTS (1u << 6) /* 0x40: T5 conditional resource folding */
#define VAYU_F46_CC_FC_DEFINED_CAST    (1u << 7) /* 0x80: T5 cast-aware fc_defined */

#define VAYU_F46_CC_KNOWN_MASK         0xFFu

/* Minimum mask enabling VTMTSComputeFunction 202-FC wallpaper decode (T5: 0xC8 = 200) */
#define VAYU_F46_CC_WALLPAPER_MIN \
	(VAYU_F46_CC_FULL_FC | VAYU_F46_CC_RESOURCE_CONSTANTS | VAYU_F46_CC_FC_DEFINED_CAST)

/* Phone-proven aq49a/aq60 Ventura wallpaper + Dock + WindowServer mask (0xDC = 220) */
#define VAYU_F46_CC_AQ60_PROVEN \
	(VAYU_F46_CC_SCRATCH_SSA | VAYU_F46_CC_WALLPAPER_MIN | VAYU_F46_CC_SCRATCH_OBJECTS)

/* Full Ventura mask currently in mac13_f45_cmdline.txt (0xFF = 255) */
#define VAYU_F46_CC_VENTURA_FULL       0xFFu

#define VAYU_F46_FC_LEGACY_CAP         64u
#define VAYU_F46_FC_FULL_CAP           1024u
#define VAYU_F46_VTMTS_DECLARED_FC     202u

/* =========================================================================
 * 2. Whole-Token, Last-Token-Wins Boot-Arg Parser (kern.bootargs + .args)
 * ========================================================================= */

typedef struct {
	bool has_metal_cc;
	uint32_t metal_cc;
	bool has_rt_barrier;
	bool rt_barrier;
	bool has_fb_fetch_null;
	uint32_t fb_fetch_null;
} vayu_f46_metal_bootargs_t;

typedef enum {
	VAYU_F46_ENV_KEEP = 0,   /* boot-arg absent: preserve existing process env (default-0 safe) */
	VAYU_F46_ENV_SET  = 1,   /* boot-arg present and non-zero: setenv(..., overwrite=1) */
	VAYU_F46_ENV_UNSET = 2   /* boot-arg explicitly 0: unsetenv(...) (e.g. HakiosMetal.args override) */
} vayu_f46_env_action_t;

static inline bool
vayu_f46_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Strictly parses a non-negative uint32 token in decimal or 0x/0X hex with no trailing junk. */
static inline bool
vayu_f46_parse_u32_slice(const char *s, size_t len, uint32_t *out)
{
	if (s == NULL || out == NULL || len == 0) {
		return false;
	}
	uint32_t base = 10u;
	size_t i = 0;
	if (len >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16u;
		i = 2;
		if (i == len) {
			return false;
		}
	}
	uint64_t acc = 0;
	for (; i < len; i++) {
		unsigned char ch = (unsigned char)s[i];
		uint32_t digit = 0;
		if (ch >= '0' && ch <= '9') {
			digit = (uint32_t)(ch - '0');
		} else if (base == 16u && ch >= 'a' && ch <= 'f') {
			digit = 10u + (uint32_t)(ch - 'a');
		} else if (base == 16u && ch >= 'A' && ch <= 'F') {
			digit = 10u + (uint32_t)(ch - 'A');
		} else {
			return false;
		}
		if (digit >= base) {
			return false;
		}
		acc = acc * base + digit;
		if (acc > 0xFFFFFFFFull) {
			return false;
		}
	}
	*out = (uint32_t)acc;
	return true;
}

static inline void
vayu_f46_parse_metal_bootargs(const char *args, vayu_f46_metal_bootargs_t *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	if (args == NULL) {
		return;
	}
	const char *p = args;
	while (*p != '\0') {
		while (*p != '\0' && vayu_f46_is_space(*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *s = p;
		while (*p != '\0' && !vayu_f46_is_space(*p)) {
			p++;
		}
		const size_t n = (size_t)(p - s);

		/* metal_cc=<dec|hex> (last-token-wins so /private/var/tmp/HakiosMetal.args overrides kern.bootargs) */
		if (n > 9u && memcmp(s, "metal_cc=", 9u) == 0) {
			uint32_t v = 0;
			if (vayu_f46_parse_u32_slice(s + 9u, n - 9u, &v)) {
				out->has_metal_cc = true;
				out->metal_cc = v;
			}
		} else if (n == 16u && memcmp(s, "metal_rt_barrier", 16u) == 0) {
			out->has_rt_barrier = true;
			out->rt_barrier = true;
		} else if (n > 17u && memcmp(s, "metal_rt_barrier=", 17u) == 0) {
			uint32_t v = 0;
			if (vayu_f46_parse_u32_slice(s + 17u, n - 17u, &v) && (v == 0u || v == 1u)) {
				out->has_rt_barrier = true;
				out->rt_barrier = (v != 0u);
			}
		} else if ((n == 19u && memcmp(s, "macos_fb_fetch_null", 19u) == 0) ||
			   (n == 13u && memcmp(s, "metal_fb_null", 13u) == 0)) {
			out->has_fb_fetch_null = true;
			out->fb_fetch_null = 1u;
		} else if (n > 20u && memcmp(s, "macos_fb_fetch_null=", 20u) == 0) {
			uint32_t v = 0;
			if (vayu_f46_parse_u32_slice(s + 20u, n - 20u, &v)) {
				out->has_fb_fetch_null = true;
				out->fb_fetch_null = v;
			}
		} else if (n > 14u && memcmp(s, "metal_fb_null=", 14u) == 0) {
			uint32_t v = 0;
			if (vayu_f46_parse_u32_slice(s + 14u, n - 14u, &v)) {
				out->has_fb_fetch_null = true;
				out->fb_fetch_null = v;
			}
		}
	}
}

static inline vayu_f46_env_action_t
vayu_f46_resolve_metal_cc_env(const vayu_f46_metal_bootargs_t *ba, uint32_t *out_value)
{
	if (ba == NULL || !ba->has_metal_cc) {
		return VAYU_F46_ENV_KEEP;
	}
	if (ba->metal_cc == 0u) {
		if (out_value != NULL) {
			*out_value = 0u;
		}
		return VAYU_F46_ENV_UNSET;
	}
	if (out_value != NULL) {
		*out_value = ba->metal_cc;
	}
	return VAYU_F46_ENV_SET;
}

static inline vayu_f46_env_action_t
vayu_f46_resolve_rt_barrier_env(const vayu_f46_metal_bootargs_t *ba)
{
	if (ba == NULL || !ba->has_rt_barrier) {
		return VAYU_F46_ENV_KEEP;
	}
	return ba->rt_barrier ? VAYU_F46_ENV_SET : VAYU_F46_ENV_UNSET;
}

/* =========================================================================
 * 3. Function-Constant Capacity, Validation & Truncation Guard
 * ========================================================================= */

static inline bool
vayu_f46_full_fc_enabled(uint32_t metal_cc)
{
	return (metal_cc & VAYU_F46_CC_FULL_FC) != 0u;
}

static inline bool
vayu_f46_wallpaper_cc_ready(uint32_t metal_cc)
{
	return (metal_cc & VAYU_F46_CC_WALLPAPER_MIN) == VAYU_F46_CC_WALLPAPER_MIN;
}

static inline uint32_t
vayu_f46_fc_capacity(uint32_t metal_cc, uint32_t declared_count, bool has_air_script)
{
	if (!vayu_f46_full_fc_enabled(metal_cc)) {
		return VAYU_F46_FC_LEGACY_CAP;
	}
	if (has_air_script) {
		return VAYU_F46_FC_FULL_CAP;
	}
	return declared_count < VAYU_F46_FC_FULL_CAP ? declared_count : VAYU_F46_FC_FULL_CAP;
}

static inline bool
vayu_f46_fc_truncation_detected(uint32_t declared_count, uint32_t extracted_count, uint32_t capacity)
{
	return declared_count > capacity && extracted_count == capacity;
}

/* Validates sorted function-constant indices for uniqueness and capacity bounds. */
static inline bool
vayu_f46_fc_validate_sorted(const uint32_t *indices, uint32_t count, uint32_t capacity)
{
	if (count > capacity) {
		return false;
	}
	if (count == 0u) {
		return true;
	}
	if (indices == NULL) {
		return false;
	}
	for (uint32_t i = 1u; i < count; i++) {
		if (indices[i - 1u] >= indices[i]) {
			return false;
		}
	}
	return true;
}

/* Byte width for Metal MTLDataType scalar/short-vector function constants fitting in uint64_t. */
static inline uint32_t
vayu_f46_mtl_data_type_bytes(uint32_t mtl_data_type)
{
	switch (mtl_data_type) {
	/* Bool(53), Char(45), UChar(49) */
	case 53u: case 45u: case 49u:
		return 1u;
	/* Bool2(54), Char2(46), UChar2(50), Short(37), UShort(41), Half(16) */
	case 54u: case 46u: case 50u: case 37u: case 41u: case 16u:
		return 2u;
	/* Bool3(55), Char3(47), UChar3(51) */
	case 55u: case 47u: case 51u:
		return 3u;
	/* Bool4(56), Char4(48), UChar4(52), Short2(38), UShort2(42), Half2(17), Int(29), UInt(33), Float(3) */
	case 56u: case 48u: case 52u: case 38u: case 42u: case 17u: case 29u: case 33u: case 3u:
		return 4u;
	/* Short3(39), UShort3(43), Half3(18) */
	case 39u: case 43u: case 18u:
		return 6u;
	/* Short4(40), UShort4(44), Half4(19), Int2(30), UInt2(34), Float2(4), Long(103), ULong(107) */
	case 40u: case 44u: case 19u: case 30u: case 34u: case 4u: case 103u: case 107u:
		return 8u;
	default:
		return 0u;
	}
}

/* =========================================================================
 * 4. Wallpaper Pixel Format & IOSurface Pipeline Matrix Verification
 * ========================================================================= */

/*
 * Verifies every MTLPixelFormat used by macOS 13.4 Dock / VideoToolbox / WindowServer
 * during DefaultDesktop.heic decode -> VTMTSComputeFunction -> CoreAnimation composite:
 *   10 (R8Unorm, NV12 Y), 30 (RG8Unorm, NV12 UV), 25 (R16Float), 65 (RG16Float),
 *   53 (R32Uint), 70 (RGBA8Unorm), 71 (RGBA8Unorm_sRGB), 80 (BGRA8Unorm),
 *   81 (BGRA8Unorm_sRGB), 90 (RGB10A2Unorm), 115 (RGBA16Float),
 *   123 (RGBA32Uint, 4x BGRA packed write view), 125 (RGBA32Float, LUT).
 */
static inline bool
vayu_f46_wallpaper_pixel_format_supported(uint32_t mtl_pixel_format)
{
	switch (mtl_pixel_format) {
	case 10u:  /* R8Unorm (420f plane 0) */
	case 20u:  /* R16Unorm */
	case 25u:  /* R16Float (intermediate luma) */
	case 30u:  /* RG8Unorm (420f plane 1) */
	case 53u:  /* R32Uint (tile blit view) */
	case 65u:  /* RG16Float (intermediate chroma) */
	case 70u:  /* RGBA8Unorm */
	case 71u:  /* RGBA8Unorm_sRGB */
	case 80u:  /* BGRA8Unorm (wallpaper + WindowServer FB) */
	case 81u:  /* BGRA8Unorm_sRGB */
	case 90u:  /* RGB10A2Unorm */
	case 115u: /* RGBA16Float (2408x2400 intermediate) */
	case 123u: /* RGBA32Uint (600x2400 over 'BGRA' IOSurface) */
	case 125u: /* RGBA32Float (4x64 / 2x64 color LUT) */
		return true;
	default:
		return false;
	}
}

/*
 * Formats human-readable active metal_cc bit names into dst[0..dst_cap-1].
 * Always NUL-terminates when dst_cap > 0; returns bytes that would be written (like snprintf).
 */
static inline size_t
vayu_f46_format_metal_cc_bits(uint32_t metal_cc, char *dst, size_t dst_cap)
{
	static const struct {
		uint32_t bit;
		const char *name;
	} kBits[] = {
		{ VAYU_F46_CC_NULL_SAMPLE,        "null_sample" },
		{ VAYU_F46_CC_DEAD_SCRATCH,       "dead_scratch" },
		{ VAYU_F46_CC_SCRATCH_SSA,        "scratch_ssa" },
		{ VAYU_F46_CC_FULL_FC,            "full_fc_1024" },
		{ VAYU_F46_CC_SCRATCH_OBJECTS,    "scratch_objects" },
		{ VAYU_F46_CC_COMPUTE_DOUBLE,     "compute_wave128" },
		{ VAYU_F46_CC_RESOURCE_CONSTANTS, "resource_constants" },
		{ VAYU_F46_CC_FC_DEFINED_CAST,    "fc_defined_cast" },
	};
	size_t pos = 0;
	bool first = true;
	for (size_t i = 0; i < sizeof(kBits) / sizeof(kBits[0]); i++) {
		if ((metal_cc & kBits[i].bit) == 0u) {
			continue;
		}
		if (!first) {
			if (dst != NULL && pos + 1u < dst_cap) {
				dst[pos] = ',';
			}
			pos++;
		}
		first = false;
		const char *nm = kBits[i].name;
		size_t nlen = strlen(nm);
		for (size_t j = 0; j < nlen; j++) {
			if (dst != NULL && pos + 1u < dst_cap) {
				dst[pos] = nm[j];
			}
			pos++;
		}
	}
	if (first) {
		const char *none = "none";
		for (size_t j = 0; j < 4u; j++) {
			if (dst != NULL && pos + 1u < dst_cap) {
				dst[pos] = none[j];
			}
			pos++;
		}
	}
	if (dst != NULL && dst_cap > 0u) {
		dst[pos < dst_cap ? pos : dst_cap - 1u] = '\0';
	}
	return pos;
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_MAC13_WALLPAPER_F46_LOGIC_H */
