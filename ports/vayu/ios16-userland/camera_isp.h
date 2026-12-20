/*
 * What the phone's ISP would do with the cameras' RAW10 frames, done by the processor instead
 * (src/camera_isp.c): the levels of a frame, the exposure for the next ones (AE), the white balance
 * (AWB), and a picture: each 2x2 Bayer cell one pixel of colour, scaled to the size asked for, or
 * every pixel (bilinear demosaic) at the sensor's own size; lens shading (a grid of gains per
 * colour), the white balance's and AE's gains, a colour matrix, a gamma; as 8-bit YCbCr 4:2:0 (NV12,
 * full range: CoreVideo's 420f, or video range: 420v) or BGRA. The preview is demosaiced at half
 * resolution -- one pixel per cell, scaled up -- and its inner loops are NEON where the processor has
 * it (isp_render_nv12_half(), struct isp_fast); the photographs get the stills' look (struct isp_look:
 * noise reduction, sharpening, local contrast, vibrance, a highlight roll-off), off by default.
 *
 * Two more pipelines, each behind its own boot argument and off by default (cam_beauty=, cam_hdr=,
 * camera_device.c sets them): the beauty one (isp_set_beauty(): the skin-aware white balance, the
 * exposure that settles instead of breathing, the edge-preserving skin smoothing, the halo-free
 * sharpening and the colour denoise the skin wants), and the photographs' multi-frame HDR
 * (isp_set_hdr(), the isp_hdr_stack: exposures of one still merged in linear light, aligned on the
 * green of their cells, tone-mapped). isp_exif_app1() writes the photograph's Exif and MakerNote out
 * of the same state the picture was made with.
 *
 * f31 adds two, each behind its own boot argument and off by default (isp_f31_boot(), the arithmetic
 * in camera_isp_f31.h): vayu_cam_antiband=50|60, the indoor light's bands gone -- the exposure AE
 * chose snapped to a whole multiple of the light's half period, so that every row of the frame is
 * exposed over the same number of them (bright daylight is under one and is left alone) -- and
 * vayu_cam_scurve=1, a film's S-curve with a soft toe over the codes the gamma table made, the
 * natural contrast an iPhone's photographs have. Neither on, and every picture is byte for byte the
 * one it was.
 */
#ifndef CAMERA_ISP_H
#define CAMERA_ISP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hakios.camera.h"
#include "camera_style.h"

struct isp_stats {
	double          mean[3];        /* R, G, B above black, in 10-bit steps */
	double          bright;         /* the level of green that 1 % of the cells are above */
	uint32_t        hist[64];       /* green above black, 16 steps a bin */
	uint32_t        cells;
	/*
	 * Red over green and blue over green, lens-shaded, each cell's counted once however bright it is:
	 * the mean of the cells none of whose colours is near white or near black, and of those of them
	 * that are grey or nearly with the white balance as it is.
	 */
	double          grey[2], neutral[2];
	uint32_t        grey_cells, neutral_cells;
	/*
	 * The skin cells' red over green and blue over green -- red above green, blue at or under it --
	 * counted only with cam_beauty=1: the white balance anchors to them so a face keeps its warmth
	 * instead of taking the colour of the light around it.
	 */
	double          skin[2];
	uint32_t        skin_cells;
};

/*
 * Lens shading: a gain for each colour at each point of a grid laid over the sensor (corners on its
 * corners), between the points bilinear. Off until it is given one (isp_lsc_from_flat(), isp_tune()).
 */
#define LSC_W           17
#define LSC_H           13
struct isp_lsc {
	bool            on;
	float           gain[3][LSC_H][LSC_W];
};

/*
 * A camera's colour tuning, as tools/camtuning.py makes it out of the camera's tuning file of Android's
 * camera stack: colour matrices and lens shading grids, each per range of the scene's light (a lux
 * index, Qualcomm's measure: higher is darker) and within that per range of the light's colour
 * temperature.
 */
#define TUNE_LIGHTS     6
#define TUNE_CCTS       6
struct isp_tune_set {
	uint32_t        lights;
	struct {
		float           lux_from, lux_to;
		uint32_t        ccts;
		float           cct_from[TUNE_CCTS], cct_to[TUNE_CCTS];
		const float     *v[TUNE_CCTS];  /* a matrix by rows (9), or R, Gr, Gb and B grids (4 x 13 x 17) */
	} light[TUNE_LIGHTS];
};
struct isp_tuning {
	struct isp_tune_set ccm, lsc;
	/*
	 * The white balance's reference lights, from the bluest to the reddest: each as the sensor sees a
	 * grey under it (red over green, blue over green), and the colour temperature its tables are
	 * picked by (tools/camtuning.py). Between them, the line the white balance keeps to.
	 */
	uint32_t        refs;
	float           ref[16][3];
	void            *file;
};

/*
 * The "iPhone look" of the photographs (spec L): every field is off at 0, where the picture is exactly
 * what it was before; camera_device.c turns them on for vayu in the same place it sets the tone
 * (cam_tone=0 turns them off), and cam_nr=, cam_sharp=, cam_lcon= and cam_vib= are a tester's knobs.
 * The preview gets none of it but the sharpening (preview_sharp), and that one across the line only, to
 * keep the preview as cheap as it is: the rest is the stills' (isp_render_still_nv12) alone.
 */
struct isp_look {
	/* 0 none; 1: edge-preserving noise reduction on the stills' Y, sigma 3 codes * sqrt(gain) -- 3x3,
	 * 5x5 from 8x gain -- and a 5x5 box on the chroma at half resolution (look.nr scales the sigma) */
	float           nr;
	/* 0 none; 1: unsharp mask on the stills' Y, 0.6 at 1x gain falling to 0.25 at 16x, threshold 2.5 codes,
	 * the delta limited to +-24 (look.sharpen scales the amount) */
	float           sharpen;
	/* 0 none; 0.15: Y += lcon * (Y - the mean of the 1/32 of the width around it) (look.lcon is the amount) */
	float           lcon;
	/* 0 none; 0.25: saturation 1 + vibrance * (1 - the pixel's own chroma), so that what is already
	 * coloured is left alone; the colour matrix's folded saturation is off for the stills when this is on */
	float           vibrance;
	/* 0 none; 1: the last 10 % of the stills' gamma table rolled off, white landing at 97.5 % (249)
	 * instead of clipping, and flat where the shoulder ends (on vayu) */
	float           rolloff;
	/* 0 none; the preview's unsharp mask on Y, across the line only (0.3 on vayu) */
	float           preview_sharp;
};

/*
 * The fast paths (camera_device.c sets them from the boot arguments; isp_init() has them on): the
 * preview's debayer at half resolution (one pixel per 2x2 cell, then scaled), and the NEON code of the
 * inner loops where the processor has it. The NEON loops are the scalar ones' arithmetic exactly; the
 * half-resolution preview is the same cells interpolated again, a code or two from the old picture.
 * cam_preview_half=0 and cam_neon=0 put the old paths back.
 *
 * still_fixed (cam_fast_still=1, default 0: off, the photographs are the ones the float code makes):
 * the photograph's rescale between the demosaiced sensor lines and the picture's columns done in 16.16
 * fixed point, on a table of the sensor columns and the weights that is worked out once for a picture
 * and not once per pixel -- the float loop worked out the same six conversions and six multiplies for
 * every one of the picture's 12 Mpx x 3 channels, for a ratio (4032 x 3024 of 4000 x 3000) within 1 %
 * of 1.0. A code or two from the float path; about four times the pixels a second.
 */
struct isp_fast {
	bool            preview_half;
	bool            neon;
	bool            still_fixed;
};

struct isp;                             /* (the functions below take one; its fields are further down) */

/*
 * The photographs' multi-frame HDR (cam_hdr=1, default 0; isp_set_hdr()): up to ISP_HDR_FRAMES frames
 * of one still -- the exposures the stills mode gives, each with its own lines, gain and line time in
 * the frame's header -- aligned on the green of their cells, brought to one exposure's light, merged
 * pixel by pixel by how well each of them holds that pixel, and tone-mapped: the shadow lifted, the
 * highlight rolled off, both by the merged light rather than by a frame's codes, so that a sky keeps
 * its clouds and a face its shading.
 *
 * The stack is the caller's (camera_device.c collects the frames and frees it after the picture):
 * isp_hdr_stack_add() copies each frame's bytes, isp_hdr_stack_align() works out the shifts, the
 * exposures' ratios and the tone curve's white, and the render (isp_render_still_nv12()) then reads it
 * through isp->hdr_stack. A stack of one frame, or of frames of one exposure, is a plain average of
 * them: less noise, nothing changed.
 */
#define ISP_HDR_FRAMES  3
struct isp_hdr_frame {
	struct hakios_camera_frame f;
	uint8_t        *raw;
	float           scale;          /* its light over the reference frame's: how much of the reference's white its white is */
	int32_t         dx, dy;         /* where a pixel of the reference is in it, in its own pixels */
	float           mean;           /* the mean green of the middle of the frame, above black (for the alignment) */
};
struct isp_hdr_stack {
	uint32_t        n;
	uint32_t        ref;            /* the frame the others are aligned to and brought to (the middle exposure) */
	bool            aligned;
	float           white;          /* the light the tone curve takes for white, in the reference's codes */
	uint8_t         tone[4096];     /* the tone curve: linear light of the reference's (8x white at the top) to 8 bits */
	struct isp_hdr_frame frame[ISP_HDR_FRAMES];
};
struct isp_hdr {
	bool            on;
	float           tone;           /* 0 to 1: how far the highlight recovery goes (0.8) */
	float           shadows;        /* 0 to 1: how much the shadows are lifted (0.35) */
	float           highlights;     /* 0 to 1: how early the shoulder starts (0.7) */
};

struct isp_hdr_stack *isp_hdr_stack_new(void);
void isp_hdr_stack_free(struct isp_hdr_stack *stack);
/* a frame of the bracket (its bytes are copied): false when the stack is full or the frame is another sensor's, mode's or size's */
bool isp_hdr_stack_add(struct isp_hdr_stack *stack, const struct hakios_camera_frame *f, const uint8_t *raw);
/* the shifts, the exposures' ratios and the tone curve, once per photograph and before the render's pieces */
void isp_hdr_stack_align(struct isp *isp, struct isp_hdr_stack *stack);
/* the HDR of the photographs (hdr NULL: off, and every picture is the one it was) */
void isp_set_hdr(struct isp *isp, const struct isp_hdr *hdr);

/*
 * The beauty pipeline (cam_beauty=1, default 0; isp_set_beauty()): AE's steps taken towards the target
 * with a dead band and kept from breathing, the white balance anchored to skin and kept from swinging
 * from frame to frame, skin smoothed with a bilateral (edge-preserving) filter where the colour says it
 * is skin, the chroma denoised 5x5 with the same edge-preserving weights, the sharpening limited to the
 * range of its neighbourhood (no halos), the vibrance leaving skin hues alone, and the stills' roll-off
 * starting at 0.85 rather than 0.9. Off, every one of them is the code it was: the same bytes.
 */
struct isp_beauty {
	float           skin;           /* 0 to 1: the strength of the skin smoothing (0.6) */
	float           range;          /* the Y difference, in codes, the skin smoothing's weights fall to nothing at (14) */
	float           chroma_range;   /* the same for the colour's, in Cb/Cr steps, of the 5x5 colour denoise (12) */
};
/*
 * The photograph's Exif: the APP1 segment's payload (TIFF header, IFD0, the Exif IFD and a MakerNote of
 * the ISP's own values), which the encoder that writes the file -- JPEG's APP1, HEIF's Exif item --
 * takes as it is. It is filled from the isp, the frame's header and the levels the frame was measured
 * at: nothing in it is a guess but the ISO, which is the tree's convention (ISOBase 32 times the gains).
 */
struct isp_exif {
	const char     *make;           /* "HakiOS" */
	const char     *model;          /* the sensor's name as the tree has it ("imx582") */
	double          focal_length;   /* mm */
	double          f_number;
	double          pixel_size;     /* micrometres */
	uint32_t        width, height;  /* the picture's, in pixels */
	float           lux_index;      /* the scene's, as the tuning measures it (camera_device.c: lux_index()) */
	float           cct;            /* the light's colour temperature (camera_device.c: colour_temperature()) */
};
struct isp_exif_blob {          /* (zero it before the first isp_exif_app1(): it is the caller's buffer) */
	uint8_t        *data;
	size_t          size, cap;
	bool            ok;
};
bool isp_exif_app1(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st,
    const struct isp_exif *info, const struct isp_hdr_stack *stack, struct isp_exif_blob *blob);
void isp_exif_blob_free(struct isp_exif_blob *blob);

struct isp_raw_dpc {
	float           hot;            /* 1.0: the bright outliers' clamp (0: off) */
	float           dead;           /* 1.0: the dark ones' (0: off) */
	float           grgb;           /* 1.0: how far Gb is brought to Gr (0: none) */
	float           sigma;          /* the clamp's width over the noise's, in sigmas (3.0) */
};
struct isp_merge {
	uint32_t        frames;         /* 3 or 4 (the stack's own count is what is merged, up to ISP_HDR_FRAMES) */
	float           ghost;          /* 0 to 0.5: the weight every frame keeps, so that nothing is frozen (0.125) */
	bool            align;          /* true: the frames' shifts are searched for (false: they are one place) */
};
#define ISP_GCAM_STYLE_COUNT 9
struct isp_gcam_style {
	bool            on;
	int             which;          /* 0..8, ISP_GCAM_STYLE_COUNT for none */
	float           amount;         /* 0 to 1.5 */
	int             built;          /* (the preset the cube holds: -1 none yet) */
	long            mtime;          /* (the preference file's, as last read) */
	uint8_t         lut[3][17 * 17 * 17];
};

struct isp {
	float           wb[3];          /* the white balance's gains, green 1 */
	float           digital;        /* more gain, for what AE cannot reach with the sensor's */
	float           zoom;           /* the picture is the middle 1/zoom of the sensor each way (1: the whole of it) */
	bool            turned;         /* the picture turned half round (a sensor mounted the other way up) */
	float           ccm[3][3];      /* the colour matrix, camera RGB (white balanced) to linear sRGB; rows sum to 1 */
	float           ccm_plain[3][3];        /* the same without the folded saturation (the stills' with vibrance) */
	struct isp_lsc  lsc;
	uint8_t         gamma[4096];    /* linear (959 above black is 3836) to 8 bits, sRGB's curve */
	uint8_t         gamma_still[4096];      /* the same with the look's highlight roll-off (stills only) */
	struct isp_look look;           /* the stills' look, and the preview's sharpening (all off by default) */
	uint32_t        asked_lines, asked_gain, asked_frame_lines;     /* what AE asked for last */
	bool            asked;
	bool            mode_jump;      /* the mode (or the sensor) changed: the next AE request may step as far as the
	                                 * measurement says, and is not damped -- the vendor block's exposure is a guess */
	bool            fixed_frame;    /* the sensor's frame length is the mode's own (the kernel's stills mode writes no
	                                 * 0x0340): AE must not ask for a longer frame, only for lines and gain */
	uint32_t        last_frame_lines, last_line_ns;  /* the frame the last AE step was made from (a change of either is a
	                                 * mode change: isp_ae() takes the next step undamped) */
	uint32_t        max_frame_lines;        /* the longest frame AE may ask for (0: twice the shortest) */
	struct isp_tuning *tuning;              /* isp_load_tuning()'s, or none */
	float           saturation;     /* applied to every colour matrix set (1: none) */
	float           contrast;       /* the S-curve folded into the gamma table (0: none) */
	struct isp_fast fast;           /* the preview's half-resolution debayer, the NEON loops */
	bool            beauty;         /* cam_beauty=1 (isp_set_beauty): the AE, AWB, skin and chroma stages below */
	bool            natural_look;   /* vayu_cam_look=1: natural iPhone/GCam stills + gentler highlight AE */
	struct isp_beauty beauty_knobs; /* the beauty stages' amounts (isp_set_beauty() puts the defaults in) */
	/* (cam_beauty=1: AE's step smoothed, its dead band wider once it has settled, the top of the histogram watched) */
	double          ae_want;        /* the exposure the last step asked for, before the smoothing */
	bool            ae_want_set;
	uint32_t        ae_settled;     /* frames the exposure has been where AE wanted it */
	/* (cam_beauty=1: the white balance's step, kept small and never a swing) */
	float           awb_r, awb_b;   /* the last white balance the loop settled on (0: none yet) */
	uint32_t        awb_settled;
	struct isp_hdr  hdr;            /* cam_hdr=1 (isp_set_hdr): the photographs' multi-frame merge */
	struct isp_hdr_stack *hdr_stack;        /* the photograph's frames: the caller's (NULL: one frame, as before) */
	/* f15s GCam/iPhone ISP + exposure-first AE + bracket controls (all default 0) */
	uint32_t        ae_stall;               /* consecutive frames where exposure didn't match asked (clamped) */
	uint32_t        ae_ceiling;             /* max still exposure lines when ae_mode/still_long active */
	float           ae_gain_pref;           /* gain preference before extending exposure (default 16, ae_mode=1 -> 4) */
	bool            ae_mode;                /* cam_ae_mode=1: exposure-first ladder */
	bool            mhc;                    /* cam_mhc=1: 5x5 Malvar-He-Cutler gradient-corrected demosaic */
	bool            knee;                   /* cam_knee=1: linear-light C1 highlight shoulder before sRGB */
	bool            signed_black;           /* cam_signed_black=1: signed black subtraction before demosaic */
	bool            cnr;                    /* cam_cnr=1: edge-preserving chroma NR + halo-free sharpen on all stills */
	bool            warm_awb;               /* cam_warm_awb=1: retain 12% ambient warmth in AWB */
	bool            bracket_on;             /* cam_hdr_bracket=1: exposure bracket active */
	uint32_t        bracket_n, bracket_i, bracket_lines, bracket_gain;
	/* f15u: the GCam/iPhone stages (bsd/dev/camera_isp_gcam.c), every one of them off by default */
	struct isp_raw_dpc raw_knobs;           /* cam_raw=1: the hot pixels' clamp and the Gr/Gb balance */
	struct isp_merge merge;                 /* cam_merge=1: the burst's frames merged before the demosaic */
	struct isp_gcam_style gcam_style;       /* cam_gcam_lut=N: optional post-NV12 LUT17 */
	struct isp_style *style;                /* cam_style=1..9: 9 universal photographic styles */
	bool            mhc_still;              /* cam_mhc_still=1: debayer_mhc_neon() for the stills */
	bool            lsc_iso;                /* cam_lsc_iso=1: isp_lsc_and_ccm_high_iso() as the gain moves */
	bool            nr_fast;                /* cam_nr_fast=1: the banded NEON luma NR in place of the look's */
	struct isp_lsc  lsc_clean;              /* (the corners the tuning gave, before the damping) */
	bool            lsc_clean_set;
	float           ccm_clean[9];           /* (the matrix the tuning gave, before the pull to the identity) */
	bool            ccm_clean_set;
	/* f15x: tuning generation counter + RAW burst plane + handheld shutter ceiling */
	uint32_t        tune_gen;
	uint32_t        lsc_clean_gen, ccm_clean_gen;
	const uint16_t *merge_plane;            /* (10 bits above black << 6, merge_w x merge_h) */
	uint32_t        merge_w, merge_h;
	uint32_t        still_max_ms;           /* (0: no ceiling; default 33 ms for stills) */
	/* f31: the indoor light's ant-banding and the tone's S-curve (camera_isp_f31.h; both off at 0) */
	int             antiband_hz;            /* vayu_cam_antiband=50|60 (default 0: the exposure as it was) */
	uint32_t        antiband_us;            /* the half period's multiple last asked for, in us (0: none) */
	bool            scurve;                 /* vayu_cam_scurve=1 (default 0: the gamma table as it was) */
	uint8_t         scurve_lut[256];        /* the S-curve over the gamma table's codes (cam_scurve_lut_build()) */
	/* f38_n02_isp_livephoto */
	bool            pro_isp;                /* vayu_cam_pro_isp=1 (default 0): f38 Pro ISP pipeline */
	uint32_t        pro_sensor;             /* active sensor ID (1=IMX582, 2=S5K3T2, 3=OV8856) */
	float           pro_gain;               /* last frame analog gain for ISO-adaptive tone curve */
	bool            pro_lcon_ready;         /* precomputed local contrast map (avoids 8x redundant scan) */
	uint8_t         pro_lcon_map[25][33];   /* shared 33x25 local contrast grid for still_job_render */
};

void isp_init(struct isp *isp);
/* the fast paths (look NULL: the defaults -- both on) */
void isp_set_fast(struct isp *isp, const struct isp_fast *fast);
/* the tone of the picture: an S-curve of contrast c (0 none, ~0.3 gentle) into the gamma table, and saturation s
 * (1 none) applied to the colour matrix from now on */
void isp_set_tone(struct isp *isp, float contrast, float saturation);
/* the stills' look and the preview's sharpening (look NULL: none of it, today's pictures) */
void isp_set_look(struct isp *isp, const struct isp_look *look);
/*
 * The photographic style: preset -1 (or 0 with the strength 0) is none, 0 to 8 the presets above at
 * the strength given (1: the preset's own). The cube and the tables are made once per change.
 */
void isp_set_style(struct isp *isp, int preset, float strength, bool cube);
/*
 * The beauty pipeline on (cam_beauty=1) or off (default: off, and every stage of it is the code it
 * was). The look's values come from isp_set_look() as the boot arguments set them; beauty takes what
 * the skin needs on top of them.
 */
void isp_set_beauty(struct isp *isp, bool on);
void isp_set_natural_look(struct isp *isp, bool on);
/*
 * f31: the indoor light's ant-banding (antiband_hz 0: off, 50 or 60: the exposure snapped to the
 * light's half period) and the tone's S-curve (scurve: 0.48 of contrast over the gamma table's codes,
 * with a soft toe). Off, both, and every picture is byte for byte the one it was.
 */
void isp_set_f31(struct isp *isp, int antiband_hz, bool scurve);
/* the same out of the boot arguments: vayu_cam_antiband=50|60 and vayu_cam_scurve=1, each default 0 */
void isp_f31_boot(struct isp *isp, const char *arguments);
/* f38: Pro ISP + umbrella boot-arg wiring (vayu_f38=1, vayu_cam_pro_isp=1, antiband, scurve) */
void isp_set_pro(struct isp *isp, bool on, uint32_t sensor);
void isp_f38_boot(struct isp *isp, const char *arguments, uint32_t sensor);
void isp_pro_prepare_lcon(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw);
void isp_pro_still_postprocess(uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride,
    uint32_t width, uint32_t height, float gain, void *queue);
/* how the last photograph's time went, in ms (0 when the look was off); the counters are emptied */
struct isp_still_timing {
	double          nr_ms, sharpen_ms, lcon_ms, conv_ms, skin_ms;
	unsigned        threads;
};
void isp_take_still_timing(struct isp_still_timing *timing);
void isp_set_gcam(struct isp *isp, bool mhc, bool knee, bool signed_black, bool cnr, bool warm_awb);
bool isp_bracket_step(struct isp *isp, const struct hakios_camera_frame *f, struct hakios_camera_command *c);
/*
 * How sharp the picture is in a part of the frame (fractions of it, x0 < x1, y0 < y1): the squares of
 * green's steps between neighbouring blocks of 4x4 cells, over green's level squared -- higher is sharper,
 * the same scene at any exposure the same; and green's mean level there (level, may be NULL).
 */
float isp_sharpness(const struct hakios_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level);
/* the levels, from every 4th cell of every 4th pair of lines (with the processor's lens shading and white balance, if isp) */
void isp_measure(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, struct isp_stats *s);
/* the exposure for the frames to come: true, and the command filled in, when it should change */
bool isp_ae(struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *s, struct hakios_camera_command *c);
/*
 * The frames now come from another mode of the sensor (or another sensor): the exposure the sensor has
 * is not the one AE asked for (the stills mode starts from the vendor block's own), so the next request
 * is made from the measurement alone and may step as far as it says (no damping, no "the last change is
 * not in the frames yet"). isp_ae() calls it itself for a frame whose frame length or line time changed;
 * camera_device.c calls it when the kernel's mode changes.
 */
void isp_mode_changed(struct isp *isp);
/*
 * The white balance: grey world -- of the nearly grey, when enough is -- kept to the line of the
 * tuning's reference lights when there is one, a little of the way at a time.
 */
void isp_awb(struct isp *isp, const struct isp_stats *s);
/*
 * A picture of the frame, width x height, of the sensor's middle part with the picture's proportions
 * (rows from first_row to end_row only, for doing it in pieces). NV12: y and uv planes, full range (420f) or video
 * range (420v); BGRA: y only.
 */
void isp_render_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range);
/*
 * The moving pictures' preview, by the fast path when isp->fast.preview_half is on: the frame demosaiced
 * once per 2x2 cell (half the picture's width and height), and that cell picture scaled up to width x
 * height. A quarter of the demosaic, the colour matrix and the curve work; the same NV12 conversion
 * (isp_render_nv12, whose path it falls back to when the picture is smaller than the cell one).
 */
void isp_render_nv12_half(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y,
    size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row,
    bool video_range);
void isp_render_bgra(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row);
/*
 * Every pixel at the sensor's own size (f->width x f->height): the two colours a site does not have
 * from the same colour's sites around it (bilinear); rows from first_row to end_row (even), NV12.
 */
/*
 * A photograph, width x height: every pixel of the sensor's part the picture shows (the zoom's, turned as the
 * moving pictures are) demosaiced as isp_render_full_nv12() does, and scaled to the picture between the
 * two nearest lines and pixels; rows from first_row to end_row (even), NV12.
 */
void isp_render_still_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y,
    size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row,
    bool video_range);
void isp_render_full_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range);
/*
 * Lens shading measured from a frame of a flat field (a white sheet held over the lens, evenly lit):
 * each colour's level at each grid point (a block's mean) over the brightest of its own; false if
 * the frame is too dark or clipped for it. min_ratio: the darkest point's level over the brightest's.
 */
bool isp_lsc_from_flat(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, float *min_ratio);
void isp_set_ccm(struct isp *isp, const float m[9]);
/* the tuning in PATH (tools/camtuning.py's) in place of the one there was: false, and none, if it is not one */
bool isp_load_tuning(struct isp *isp, const char *path);
/* the colour matrix and lens shading for a scene of this lux index and colour temperature, from the tuning */
void isp_tune(struct isp *isp, float lux_index, float cct);
/* the colour temperature the white balance is at, by the tuning's reference lights (0: there are none) */
float isp_cct(const struct isp *isp);

/*
 * ---- f15u: the GCam/iPhone ISP stages (bsd/dev/camera_isp_gcam.c) --------------------------------
 *
 * Every one of them is off by default and behind its own boot argument, which camera_device.c reads:
 * cam_raw=1, cam_merge=1, cam_mhc_still=1, cam_lsc_iso=1, cam_nr_fast=1, cam_style=N (and
 * cam_style_live=1 for nothing but the live preference file). Without them the tree's pictures are
 * the ones camera_isp.c made.
 */

/* the hot pixels and the two greens' balance of a RAW10 frame, in place (cam_raw=1) */
void raw_dpc_and_grgb(const struct hakios_camera_frame *f, uint8_t *raw, const struct isp_raw_dpc *knobs);

/* the burst's frames aligned on their green and merged in RAW into one 16-bit plane above black (cam_merge=1) */
/* width and height are the plane's; NULL when the stack has fewer than two frames or the memory is gone */
uint16_t *isp_raw_burst_merge(const struct isp_hdr_stack *stack, const struct isp_merge *knobs, uint32_t *width,
    uint32_t *height);
void isp_raw_burst_free(uint16_t *plane);

/*
 * One line of the stills' 5x5 Malvar-He-Cutler demosaic, rows y-2..y+2 of the frame (mirrored) into rgb:
 * three int32 a pixel, above black, signed, f->width of them. All four Bayer orders.
 */
void debayer_mhc_neon(const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t y, int32_t *rgb);
void debayer_mhc_plane(const struct hakios_camera_frame *f, const uint16_t *plane, uint32_t y, int32_t *rgb);

/*
 * The lens shading's corners damped and the colour matrix pulled towards the identity for the gain the
 * frames are taken at (cam_lsc_iso=1): 4x and up, worked from the tuning's own values kept aside the
 * first time, so that it may be called for every photograph.
 */
void isp_lsc_and_ccm_high_iso(struct isp *isp, float gain);

/*
 * The chroma's noise reduction on NV12's 4:2:0 plane: seven pairs across, edge-aware (ramp: the Cb+Cr
 * difference its weight falls to nothing at), then seven rows down. cw and ch are the plane's own width
 * and height (the picture's half of each).
 */
void look_chroma_nr_fast_neon(uint8_t *uv, size_t uv_stride, uint32_t cw, uint32_t ch, int ramp, int strength);

/*
 * The luma's noise reduction and the halo-free sharpening on NV12's Y, in bands of rows on all of the
 * cores (queue: a dispatch queue, or NULL for the global one): five across, five down, the mean held to
 * +-thresh of the pixel, then the noise-cored difference added by amount.
 */
void look_luma_nr_fast_neon(uint8_t *y, size_t y_stride, uint32_t width, uint32_t height, float amount, float thresh,
    void *queue);

/* the styles: the 17x17x17 cube over Y, Cb and Cr, nine presets, and the live preference file (cam_style=) */
const char *isp_gcam_style_name(int which);
/* the boot argument: cam_style=N (and cam_style_live=1: nothing but the preference file) */
void isp_gcam_style_boot(struct isp *isp, const char *arguments);
/* the preference file again when its mtime moved; the style in force */
int isp_gcam_style_refresh(struct isp *isp);
/* the style over the picture, blended by its amount (NV12: y and uv) */
void isp_gcam_style_apply_lut17(struct isp *isp, uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width,
    uint32_t height);


#endif
