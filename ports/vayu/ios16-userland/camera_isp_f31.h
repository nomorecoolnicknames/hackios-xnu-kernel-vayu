/*
 * camera_isp_f31.h: two stages of the ISP that are pure arithmetic, so that the host can test them
 * (test_f31_userland.c) and camera_isp.c keeps the pipes and the state. Included by camera_isp.c
 * alone; camera_isp.h has the two boot arguments' fields.
 *
 *   cam_quantize_antiband_us()  the exposure snapped to a whole multiple of the half period of the
 *                              indoor light (vayu_cam_antiband=50|60, default 0: off)
 *   cam_scurve_lut_build()      a film's S-curve with a soft toe, over the gamma table's codes
 *                              (vayu_cam_scurve=1, default 0: off)
 *
 * Both are off by default and both leave the picture byte for byte what it was when off: the
 * quantizer hands an exposure it does not snap straight back, and the curve is only looked up when
 * the flag is on (build_gamma()).
 */
#ifndef CAMERA_ISP_F31_H
#define CAMERA_ISP_F31_H

#include <stdint.h>

/*
 * The mains' half period, in microseconds: a 50 Hz light is at the same brightness twice a cycle
 * (its rectified sine crosses its mean twice), so a 10 000 us exposure catches every row of the
 * sensor in the same half period; 60 Hz's is 1/120 s, 8 333 us. (The true 60 Hz period is 8 333.33
 * us: an integer 8 333 drifts 1 us per half period, a 4e-5 of one, which is far inside what
 * banishable banding needs.)
 */
#define CAM_ANTIBAND_HZ50	50
#define CAM_ANTIBAND_HZ60	60
#define CAM_ANTIBAND_HALF50_US	10000u
#define CAM_ANTIBAND_HALF60_US	8333u

/* (x(1-x)^3's peak, at x = 1/4, made 1: what the toe's parameter is measured in) */
#define CAM_SCURVE_TOE_K	(256.0 / 27.0)

/*
 * The exposure EXP_US snapped so that a lamp's light is the same for every row of the picture: a
 * whole number of half periods of the mains (HZ = 50 or 60; anything else, and 0, is off and the
 * exposure is handed back as it came).
 *
 * An exposure shorter than one half period is not touched: the whole frame is inside one half
 * period then, so there is nothing to band -- that is what bright daylight gives (under 8 ms) --
 * and lengthening it would only lose the light the day has.
 *
 * The nearest whole multiple is taken (a tie going to the longer exposure), so the picture keeps
 * the brightness AE aimed at as closely as the grid allows, and the value only ever grows with
 * EXP_US -- the AE ladder cannot turn back on itself through this. MIN_US and MAX_US are the
 * sensor's limits for the mode (0: none); the result is held inside them, which can land it off
 * the grid -- a limit wins over the bands.
 *
 * cam_quantize_antiband_hold_us() is the same with one more input, HELD_US: the multiple the exposure
 * is already at (0: none; anything that is not a whole multiple of the half period, and anything
 * outside MIN_US..MAX_US, is no multiple at all and is ignored). While what AE wants is within 0.6 of
 * a half period of it, that multiple stands -- the AE loop cannot then swing from one multiple to its neighbour and back, which is a
 * flicker of its own, twice a second: the windows of two neighbours overlap, so an exposure halfway
 * between them, where the nearest multiple is a coin toss, stays where it is.
 */
static inline uint32_t
cam_quantize_antiband_hold_us(uint32_t exp_us, int hz, uint32_t min_us, uint32_t max_us, uint32_t held_us)
{
	uint32_t half, n, out;
	uint64_t q, far;

	switch (hz) {
	case CAM_ANTIBAND_HZ50:
		half = CAM_ANTIBAND_HALF50_US;
		break;
	case CAM_ANTIBAND_HZ60:
		half = CAM_ANTIBAND_HALF60_US;
		break;
	default:
		return exp_us;			/* (off: the exposure as AE made it) */
	}
	if (exp_us < half) {
		return exp_us;			/* (shorter than a half period: no bands to remove) */
	}
	/*
	 * The multiple already in place, while the exposure AE now wants is within 0.6 of a half period
	 * of it. That is what keeps the loop off a two-frame swing between two neighbours: the windows
	 * of two adjacent multiples overlap (each is wider than half of the gap between them), so an
	 * exposure that sits between them -- 15 ms at 50 Hz, halfway between 10 and 20 -- is held where
	 * it is by whichever of them is in place, and no second command goes out. A quarter of a period
	 * would have been no help at all: the nearest multiple never flips within half a period, so the
	 * rule would never fire.
	 */
	if (held_us != 0 && held_us % half == 0 && (min_us == 0 || held_us >= min_us) &&
	    (max_us == 0 || held_us <= max_us)) {
		far = exp_us > held_us ? (uint64_t)exp_us - held_us : (uint64_t)held_us - exp_us;
		if (far * 5 <= (uint64_t)half * 3) {
			return held_us;
		}
	}
	n = (exp_us + half / 2) / half;		/* (the nearest multiple, a tie going up) */
	if (n < 1) {
		n = 1;
	}
	q = (uint64_t)n * half;
	out = q > UINT32_MAX ? UINT32_MAX : (uint32_t)q;
	if (min_us != 0 && out < min_us) {
		out = min_us;
	}
	if (max_us != 0 && out > max_us) {
		out = max_us;
	}
	return out;
}

/*
 * The same with nothing held: what the exposure becomes on the grid of the light's half periods.
 */
static inline uint32_t
cam_quantize_antiband_us(uint32_t exp_us, int hz, uint32_t min_us, uint32_t max_us)
{
	return cam_quantize_antiband_hold_us(exp_us, hz, min_us, max_us, 0);
}

/*
 * The tone, a film's S-curve with a soft toe: LUT[0..255] takes a code the gamma table has just made
 * (sRGB's curve) to the code the picture is written with. CONTRAST 0 is a straight line -- the table
 * as it was -- 0.48 the curve vayu's stills want (its middle slope 1.17, its ends 0.5), and 1 as far
 * as the shape bends. TOE lifts the deepest shadows so that the S's own compression there does not
 * crush them: an iPhone's blacks are deep but not a hole, and a bare sRGB curve plus the S makes one.
 *
 * In 0..1, y = x + c * (smoothstep(x) - x) + t * K * x(1-x)^3, K = 256/27 = 9.48, the number that
 * makes x(1-x)^3's peak (at x = 1/4) exactly 1:
 *   - both extra terms are zero at x = 0 and at x = 1, so 0 stays black and 255 stays white;
 *   - the first is the S: darker darks, brighter lights, the ends and the middle where they were
 *     (smoothstep is symmetric, so s - x is zero at 0, 1/2 and 1);
 *   - the second is the toe, and t is the lift it gives at x = 1/4 as a fraction of the whole range.
 *     It is spent under the middle: at x = 1/2 it is down to 60 % of that and at 3/4 to 12 %, so it
 *     does not flatten the picture's mids. At the default 0.03 the slope at black stays 0.8 -- soft,
 *     not a crush -- and the deepest 16 codes still hold 13 of their own.
 * With c in 0..1 and t in 0..0.5 the sum rises everywhere; a monotone pass at the end keeps that
 * true of anything a caller passes, so a curve can never invert a picture's tones.
 */
static inline void
cam_scurve_lut_build(uint8_t lut[256], float contrast, float toe)
{
	double c = contrast < 0 ? 0 : contrast > 1 ? 1 : contrast;
	double t = toe < 0 ? 0 : toe > 0.5f ? 0.5 : toe;
	int i;

	if (lut == NULL) {
		return;
	}
	for (i = 0; i < 256; i++) {
		double x = (double)i / 255.0;
		double o = 1 - x;
		double s = x * x * (3 - 2 * x);			/* (smoothstep: the S's shape) */
		double y = x + c * (s - x) + t * CAM_SCURVE_TOE_K * x * o * o * o;
		long v;

		y = y < 0 ? 0 : y > 1 ? 1 : y;
		v = (long)(y * 255.0 + 0.5);
		lut[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
	}
	lut[0] = 0;				/* (black stays black, white stays white, whatever the rounding) */
	lut[255] = 255;
	for (i = 1; i < 256; i++) {
		if (lut[i] < lut[i - 1]) {
			lut[i] = lut[i - 1];
		}
	}
}

#endif /* CAMERA_ISP_F31_H */
