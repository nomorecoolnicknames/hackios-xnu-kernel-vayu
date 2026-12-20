/*
 * camera_portrait.h — HakiOS Round f40 (N05) Real-Time Portrait Matte Refinement &
 * Variable-Radius Circular Bokeh on NV12 (vayu_portrait_bokeh=1, default 0).
 *
 * Pure C11 with ARM64 NEON + bit-exact scalar fallback (#ifdef CAMERA_ISP_NO_NEON).
 *
 * Pipeline:
 *   1. Accept external matte (w x h uint8) OR synthesize smooth elliptical subject mask
 *      from af_window[0..3] (x0, y0, x1, y1 in [0, 1]).
 *   2. Refine matte edges via 1/4-res Fast Guided Filter (r=4, eps=0.004f) against Y.
 *   3. Render 2-tier variable-radius circular bokeh (8-tap + 12-tap disc kernel at 1/2 res)
 *      on Y and UV with foreground-bleed suppression.
 *   4. Blend full-res foreground with bokeh background using exact integer Q8:
 *        out = (fg * a + bg * (255 - a) + 127) / 255.
 */
#ifndef CAMERA_PORTRAIT_H
#define CAMERA_PORTRAIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct portrait_params {
	float    af_window[4];   /* { x0, y0, x1, y1 } normalized [0..1]; default {0.3, 0.3, 0.7, 0.7} */
	uint32_t fgf_radius;     /* 1/4-res Fast Guided Filter radius (default 4) */
	float    fgf_eps;        /* Fast Guided Filter epsilon (default 0.004f) */
	uint32_t bokeh_r1;       /* 1/2-res Tier-1 8-tap disc radius (0 = auto) */
	uint32_t bokeh_r2;       /* 1/2-res Tier-2 12-tap disc radius (0 = auto = 2*r1) */
	bool     skip_fgf;       /* false (default): run 1/4-res FGF matte refinement */
};

/* Synthesize smooth elliptical subject mask from af_window[0..3] (255=subject, 0=background). */
void portrait_synth_ellipse_matte(uint8_t *matte, uint32_t width, uint32_t height,
    const float af_window[4]);

/* Refine matte edges against luminance Y via 1/4-res Fast Guided Filter (r=4, eps=0.004f). */
bool portrait_refine_matte(const uint8_t *y, size_t y_stride, const uint8_t *raw_matte,
    uint8_t *refined_out, uint32_t width, uint32_t height, uint32_t fgf_radius, float fgf_eps);

/* Exact integer Q8 blend row: dst[i] = (fg[i]*a[i] + bg[i]*(255-a[i]) + 127) / 255 (NEON == scalar). */
void portrait_blend_u8_row(uint8_t *dst, const uint8_t *fg, const uint8_t *bg,
    const uint8_t *alpha, uint32_t count);

/*
 * Full Portrait Bokeh pass in-place on NV12 (y, uv).
 * - ext_matte: optional w x h uint8 subject mask (NULL -> synthesize from params->af_window).
 * - matte_out: optional w x h uint8 buffer to receive the FGF-refined matte (may be NULL).
 */
bool portrait_apply_bokeh_nv12(uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride,
    uint32_t width, uint32_t height, const uint8_t *ext_matte,
    const struct portrait_params *params, uint8_t *matte_out);

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_PORTRAIT_H */
