/*
 * camera_hdrplus.h — HakiOS Round f40 (N05) GCam HDR+ Burst Align/Merge,
 * Fast Guided Filter Local Tone Mapping, RWCISP03 Profile Loader, and
 * 0.5x <-> 1x DualWide State Machine.
 *
 * Pure C11 with ARM64 NEON + bit-exact scalar fallback (#ifdef CAMERA_ISP_NO_NEON).
 * Every stage is strictly opt-in behind default-off (=0) boot arguments:
 *   vayu_gcam_hdrplus=1, vayu_gcam_ltm=1, vayu_portrait_bokeh=1, vayu_cam_05x_harden=1.
 */
#ifndef CAMERA_HDRPLUS_H
#define CAMERA_HDRPLUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Boot-argument configuration (ALL default 0 / opt-in) -------------------------------------- */

struct vayu_cam_f40_boot_cfg {
	bool gcam_hdrplus;     /* vayu_gcam_hdrplus=1  (default 0) */
	bool gcam_ltm;         /* vayu_gcam_ltm=1      (default 0) */
	bool portrait_bokeh;   /* vayu_portrait_bokeh=1 (default 0) */
	bool cam_05x_harden;   /* vayu_cam_05x_harden=1 (default 0) */
	int  gcam_lut_index;   /* cam_gcam_lut=N (-1 if unset; fixes Bug 1 at+13 offset) */
	float gcam_lut_amount; /* cam_style_amount=F (default 1.0f) */
};

void vayu_cam_f40_boot_parse(const char *bootargs, struct vayu_cam_f40_boot_cfg *cfg);

/* ---- RWCISP02 / RWCISP03 Sensor Noise & Calibration Profile ------------------------------------ */

#define HDRPLUS_MAGIC_V2       "RWCISP02"
#define HDRPLUS_MAGIC_V3       "RWCISP03"
#define HDRPLUS_PROFILE_MAGIC  "HP03"
#define HDRPLUS_PROFILE_VER    3u
#define HDRPLUS_PROFILE_BYTES  236u

#define HDRPLUS_SENSOR_GENERIC 0u
#define HDRPLUS_SENSOR_IMX582  1u /* Main 1x: Sony IMX582, RGGB */
#define HDRPLUS_SENSOR_S5K3T2  2u /* Front: Samsung S5K3T2, GRBG */
#define HDRPLUS_SENSOR_OV8856  3u /* Ultrawide 0.5x: OmniVision OV8856, BGGR */

#define HDRPLUS_BAYER_RGGB     0u
#define HDRPLUS_BAYER_GRBG     1u
#define HDRPLUS_BAYER_GBRG     2u
#define HDRPLUS_BAYER_BGGR     3u

#define HDRPLUS_PROF_FLAG_VENDOR_NOISE (1u << 0)
#define HDRPLUS_PROF_FLAG_VENDOR_BLC   (1u << 1)
#define HDRPLUS_PROF_FLAG_DNG_MATRICES (1u << 2)

struct hdrplus_sensor_profile {
	uint32_t version;              /* HDRPLUS_PROFILE_VER (3) */
	uint32_t sensor_id;            /* 1=IMX582, 2=S5K3T2, 3=OV8856 */
	uint32_t bayer;                /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */
	uint32_t black_level[4];       /* 10-bit per-channel black pedestal (default 64) */
	uint32_t white_level;          /* 10-bit white level (default 1023) */
	uint32_t flags;                /* HDRPLUS_PROF_FLAG_* */
	float    noise_alpha[4];       /* shot noise slope (DN^2 / DN at 1x gain) */
	float    noise_beta[4];        /* read noise variance (DN^2 at 1x gain) */
	float    color_matrix_d65[9];  /* CIE XYZ -> camera RGB (D65) */
	float    color_matrix_a[9];    /* CIE XYZ -> camera RGB (Illuminant A) */
	float    forward_matrix_d65[9];
	float    forward_matrix_a[9];
	float    ltm_strength;         /* default 0.45f */
	float    ltm_eps;              /* default 0.02f */
	float    ltm_shadow_floor;     /* default 24.0f */
};

struct hdrplus_tuning_meta {
	uint32_t format_version;       /* 2 for RWCISP02, 3 for RWCISP03 */
	uint32_t ccm_lights;
	uint32_t lsc_lights;
	uint32_t refs;
	bool     has_v3_profile;
	struct hdrplus_sensor_profile profile;
};

/* Populate exact vayu per-sensor defaults (IMX582 / S5K3T2 / OV8856). */
void hdrplus_profile_defaults(uint32_t sensor_id, struct hdrplus_sensor_profile *out);

/* Serialize/deserialize the 236-byte RWCISP03 profile trailer (little-endian). */
bool hdrplus_profile_pack(const struct hdrplus_sensor_profile *p, uint8_t out[HDRPLUS_PROFILE_BYTES]);
bool hdrplus_profile_unpack(const uint8_t in[HDRPLUS_PROFILE_BYTES], struct hdrplus_sensor_profile *out);

/* Load RWCISP02 (backwards-compatible, fills sensor defaults) or RWCISP03 from memory or file. */
bool hdrplus_load_tuning_mem(const uint8_t *buf, size_t len, uint32_t sensor_id,
    struct hdrplus_tuning_meta *out);
bool hdrplus_load_tuning_file(const char *path, uint32_t sensor_id,
    struct hdrplus_tuning_meta *out);

/* ---- RAW10 Burst Frame Descriptor & 3-Level Green/Luma Pyramid --------------------------------- */

#define HDRPLUS_MAX_BURST 8u
#define HDRPLUS_TILE_L0   16u /* 16x16 L0 cells = 32x32 Bayer pixels */

struct hdrplus_raw_frame {
	const uint8_t *raw;            /* MIPI RAW10 bytes (4 pixels in 5 bytes) */
	uint32_t       width;          /* pixels (even >= 32) */
	uint32_t       height;         /* pixels (even >= 32) */
	uint32_t       stride;         /* row stride in bytes (>= width*5/4) */
	uint32_t       bayer;          /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */
	uint32_t       black;          /* 10-bit black level (e.g. 64) */
	uint32_t       exposure_lines;
	uint32_t       line_ns;
	uint32_t       gain;           /* sensor analog gain register */
	uint32_t       gain_unity;     /* gain register for 1.0x (0 -> treat as 1.0x) */
};

struct hdrplus_pyramid {
	uint8_t *l0; /* (w/2) x (h/2) */
	uint8_t *l1; /* (w/4) x (h/4) */
	uint8_t *l2; /* (w/8) x (h/8) */
	uint32_t w0, h0;
	uint32_t w1, h1;
	uint32_t w2, h2;
};

struct hdrplus_tile_shift {
	int16_t dx; /* EVEN Bayer pixel shift (2 * dx_l0): guarantees Bayer phase preservation */
	int16_t dy; /* EVEN Bayer pixel shift (2 * dy_l0) */
	uint32_t sad;
};

struct hdrplus_align_grid {
	uint32_t tiles_x;
	uint32_t tiles_y;
	struct hdrplus_tile_shift *shifts; /* tiles_x * tiles_y */
};

struct hdrplus_merge_params {
	uint32_t ref_index;            /* reference frame index in burst [0..n-1] */
	bool     enable_spatial_wiener; /* intra-channel 3x3 Bayer Wiener shrinkage (default true) */
};

struct hdrplus_merge_stats {
	uint32_t frames_merged;
	uint32_t tiles_total;
	uint32_t tiles_rejected;
	uint64_t pixels_rejected;
};

/* Exact 2x2 downsample: dst[y,x] = (a + b + c + d + 2) >> 2 (NEON == scalar bit-exact). */
void hdrplus_downsample_2x2(const uint8_t *src, uint32_t src_w, uint32_t src_h, size_t src_stride,
    uint8_t *dst, uint32_t dst_w, uint32_t dst_h, size_t dst_stride);

/* Build 3-level quarter-res Green/Luma pyramid from MIPI RAW10 frame. */
bool hdrplus_pyramid_build(const struct hdrplus_raw_frame *f, struct hdrplus_pyramid *pyr);
void hdrplus_pyramid_free(struct hdrplus_pyramid *pyr);

/* Coarse-to-fine 16x16 tile SAD alignment (L2 +-4 -> L1 +-4 -> L0 +-2); stores even (2*dx, 2*dy). */
bool hdrplus_align_tiles(const struct hdrplus_pyramid *ref, const struct hdrplus_pyramid *alt,
    struct hdrplus_align_grid *out);
void hdrplus_align_grid_free(struct hdrplus_align_grid *grid);

/*
 * 4-channel Bayer Wiener / robust temporal merge (fixed-point Q8 integer math; NEON == scalar).
 * Returns newly allocated uint16_t[width * height] with values (m << 6), plugging directly into
 * debayer_mhc_plane() in camera_isp.c:1880. Caller frees with free().
 */
uint16_t *hdrplus_burst_merge(const struct hdrplus_raw_frame *frames, uint32_t count,
    const struct hdrplus_sensor_profile *profile, const struct hdrplus_merge_params *params,
    struct hdrplus_merge_stats *stats_out);

/* ---- Edge-Preserving Fast Guided Filter Local Tone Mapping (vayu_gcam_ltm=1) ------------------- */

struct hdrplus_ltm_params {
	uint32_t radius;       /* box filter radius at 1/4-res (default 8) */
	float    eps;          /* regularization epsilon in [0..1]^2 units (default 0.02f) */
	float    strength;     /* detail boost strength (default 0.45f) */
	uint8_t  shadow_floor; /* Y <= shadow_floor gets zero detail boost (default 24) */
};

/*
 * In-place edge-preserving Fast Guided Filter LTM on NV12 luminance plane Y.
 * 1/4-res separable O(1) box filter (r=8, eps), a = var_I / (var_I + eps),
 * b = mean_I - a * mean_I, bilinear upsample to full-res Y, shadow-masked detail boost (Y > 24).
 */
bool hdrplus_fgf_ltm(uint8_t *y, size_t y_stride, uint32_t width, uint32_t height,
    const struct hdrplus_ltm_params *params);

/* ---- Bug 2/3/4: Hardened 0.5x <-> 1x DualWide Target-Stream & rear_running State Machine ------- */

struct vayu_05x_f40_stream_slot {
	int   sensor;        /* 1=IMX582 Wide, 3=OV8856 UW, 2=Front */
	float zoom;          /* normalized digital zoom applied to this stream */
	bool  running;       /* worker thread running */
	bool  graph_running; /* stream_start called by capture graph */
};

struct vayu_05x_f40_ctrl {
	bool     dualwide_session;
	int      desired_sensor;       /* 1 or 3 */
	bool     rear_running;         /* tracked under switch_lock */
	uint64_t last_switch_ms;
	uint32_t switches;
	struct vayu_05x_f40_stream_slot wide; /* sensor 1 */
	struct vayu_05x_f40_stream_slot uw;   /* sensor 3 */
};

void vayu_05x_f40_init(struct vayu_05x_f40_ctrl *c, bool dualwide, int initial_sensor);
bool vayu_05x_f40_rear_running(const struct vayu_05x_f40_ctrl *c);
void vayu_05x_f40_stream_start(struct vayu_05x_f40_ctrl *c, int sensor, bool graph);
void vayu_05x_f40_stream_stop(struct vayu_05x_f40_ctrl *c, int sensor);
/* Bug 2 fix: on switch 0.5x <-> 1x, reset old sensor zoom=1.0f and apply dig to NEW active stream! */
int  vayu_05x_f40_on_zoom(struct vayu_05x_f40_ctrl *c, int caller_sensor, float device_zoom,
    uint64_t now_ms, float *applied_dig_out);
/* Bug 3 fix: MasterConfiguration passes rear_running (never premature worker start before stream_start!) */
bool vayu_05x_f40_on_master_cfg(struct vayu_05x_f40_ctrl *c, int master_sensor, uint64_t now_ms);
/* Bug 4 fix: ZoomFactorByPortTypeAndOutput per-port normalized zoom update */
bool vayu_05x_f40_on_zoom_by_port(struct vayu_05x_f40_ctrl *c, bool has_wide, float wide_zoom,
    bool has_uw, float uw_zoom, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_HDRPLUS_H */
