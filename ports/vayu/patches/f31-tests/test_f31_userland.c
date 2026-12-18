/*
 * test_f31_userland.c: the host's tests of the two pure-C pieces of f31 --
 *
 *   camera_isp_f31.h     cam_quantize_antiband_us() and cam_scurve_lut_build()
 *   vayu_mg27_prologue.h vmg_decode(), vmg_encode_branch(), vmg_restore()
 *
 * built and run with
 *
 *     gcc -Wall -Wextra -Werror -O2 -o test_f31_userland test_f31_userland.c -lm
 *     ./test_f31_userland
 *
 * Nothing here touches a phone: the two headers are pure arithmetic on purpose, so that what the
 * ISP does to an exposure and what the patch writes over a prologue are decided -- and can be
 * wrong -- on a laptop, before a boot argument puts them on the device.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "camera_isp_f31.h"
#include "vayu_mg27_prologue.h"

static int failures;
static int checks;

#define CHECK(cond, ...)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failures++;                                                                \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);                                \
			printf(__VA_ARGS__);                                                       \
			printf("\n");                                                              \
		}                                                                                  \
	} while (0)

#define CHECK_EQ(got, want, name)                                                                  \
	do {                                                                                       \
		unsigned long long g_ = (unsigned long long)(got), w_ = (unsigned long long)(want); \
		checks++;                                                                          \
		if (g_ != w_) {                                                                    \
			failures++;                                                                \
			printf("FAIL %s:%d: %s: got %llu, want %llu\n", __FILE__, __LINE__, name,  \
			    g_, w_);                                                               \
		}                                                                                  \
	} while (0)

/* ---------------------------------------------------------------------------------------------
 * the antibanding quantizer
 * ------------------------------------------------------------------------------------------- */

static void
test_antiband_50(void)
{
	/* (a 50 Hz light's half period is 10 000 us: every accepted exposure is a multiple of it) */
	CHECK_EQ(cam_quantize_antiband_us(10000, 50, 0, 0), 10000, "50: one half period");
	CHECK_EQ(cam_quantize_antiband_us(12000, 50, 0, 0), 10000, "50: 12 ms -> 10 ms");
	CHECK_EQ(cam_quantize_antiband_us(14999, 50, 0, 0), 10000, "50: 14.999 ms -> 10 ms");
	CHECK_EQ(cam_quantize_antiband_us(15000, 50, 0, 0), 20000, "50: 15 ms (a tie) -> 20 ms");
	CHECK_EQ(cam_quantize_antiband_us(16000, 50, 0, 0), 20000, "50: 16 ms -> 20 ms");
	CHECK_EQ(cam_quantize_antiband_us(20000, 50, 0, 0), 20000, "50: two half periods");
	CHECK_EQ(cam_quantize_antiband_us(27000, 50, 0, 0), 30000, "50: the dark room's 27 ms -> 30 ms");
	CHECK_EQ(cam_quantize_antiband_us(33000, 50, 0, 0), 30000, "50: the stills' ceiling 33 ms -> 30 ms");
	CHECK_EQ(cam_quantize_antiband_us(40000, 50, 0, 0), 40000, "50: four half periods");
	CHECK_EQ(cam_quantize_antiband_us(123456, 50, 0, 0), 120000, "50: 123.456 ms -> 120 ms");
	/*
	 * Every answer of the 50 Hz grid is a multiple of 10 000 us, and the quantizer never goes
	 * backwards as the exposure it is given grows (the AE ladder leans on both).
	 */
	{
		uint32_t prev = 0;

		for (uint32_t us = 10000; us <= 200000; us++) {
			uint32_t q = cam_quantize_antiband_us(us, 50, 0, 0);

			CHECK(q % 10000u == 0, "50: %u us is not a multiple of the half period (%u)", us, q);
			CHECK(q >= prev, "50: not monotone at %u us (%u after %u)", us, q, prev);
			CHECK(q + 5000 >= us && q <= us + 5000, "50: %u us snapped too far (%u)", us, q);
			prev = q;
		}
	}
}

static void
test_antiband_60(void)
{
	/* (a 60 Hz light's half period is 8 333 us: 1/120 s) */
	CHECK_EQ(cam_quantize_antiband_us(8333, 60, 0, 0), 8333, "60: one half period");
	CHECK_EQ(cam_quantize_antiband_us(9000, 60, 0, 0), 8333, "60: 9 ms -> 8.333 ms");
	CHECK_EQ(cam_quantize_antiband_us(12000, 60, 0, 0), 8333, "60: 12 ms -> 8.333 ms");
	CHECK_EQ(cam_quantize_antiband_us(12500, 60, 0, 0), 16666, "60: 12.5 ms (a tie) -> 16.666 ms");
	CHECK_EQ(cam_quantize_antiband_us(15000, 60, 0, 0), 16666, "60: 15 ms -> 16.666 ms");
	CHECK_EQ(cam_quantize_antiband_us(16666, 60, 0, 0), 16666, "60: two half periods");
	CHECK_EQ(cam_quantize_antiband_us(27000, 60, 0, 0), 24999, "60: the dark room's 27 ms -> 24.999 ms");
	CHECK_EQ(cam_quantize_antiband_us(33000, 60, 0, 0), 33332, "60: the stills' 33 ms -> 33.332 ms");
	{
		uint32_t prev = 0;

		for (uint32_t us = 8333; us <= 150000; us++) {
			uint32_t q = cam_quantize_antiband_us(us, 60, 0, 0);

			CHECK(q % 8333u == 0, "60: %u us is not a multiple of the half period (%u)", us, q);
			CHECK(q >= prev, "60: not monotone at %u us (%u after %u)", us, q, prev);
			CHECK(q + 8333 >= us && q <= us + 8333, "60: %u us snapped too far (%u)", us, q);
			prev = q;
		}
	}
}

static void
test_antiband_off_and_daylight(void)
{
	/* 0 (and any frequency that is not the mains') is off: the exposure is handed back as it came */
	CHECK_EQ(cam_quantize_antiband_us(12345, 0, 0, 0), 12345, "off (hz 0)");
	CHECK_EQ(cam_quantize_antiband_us(27000, 0, 0, 0), 27000, "off (hz 0), dark room");
	CHECK_EQ(cam_quantize_antiband_us(27000, 100, 0, 0), 27000, "off (hz 100)");
	CHECK_EQ(cam_quantize_antiband_us(27000, -50, 0, 0), 27000, "off (hz negative)");
	CHECK_EQ(cam_quantize_antiband_us(0, 50, 0, 0), 0, "0 us stays 0");
	/*
	 * Bright daylight: under a half period the frame is inside one half of the lamp's cycle, so
	 * there are no bands to remove and the exposure is left alone (a 1/500 s in the sun).
	 */
	CHECK_EQ(cam_quantize_antiband_us(2000, 50, 0, 0), 2000, "daylight 2 ms, 50 Hz: untouched");
	CHECK_EQ(cam_quantize_antiband_us(7999, 50, 0, 0), 7999, "daylight 7.999 ms, 50 Hz: untouched");
	CHECK_EQ(cam_quantize_antiband_us(9999, 50, 0, 0), 9999, "daylight 9.999 ms, 50 Hz: untouched");
	CHECK_EQ(cam_quantize_antiband_us(8332, 60, 0, 0), 8332, "daylight 8.332 ms, 60 Hz: untouched");
	CHECK_EQ(cam_quantize_antiband_us(5000, 60, 0, 0), 5000, "daylight 5 ms, 60 Hz: untouched");
}

static void
test_antiband_clamp(void)
{
	/* the mode's limits: a snapped exposure past them is held to them */
	CHECK_EQ(cam_quantize_antiband_us(27000, 50, 10000, 25000), 25000, "clamp max");
	CHECK_EQ(cam_quantize_antiband_us(27000, 50, 10000, 4096), 4096, "clamp max, far");
	CHECK_EQ(cam_quantize_antiband_us(27000, 50, 31000, 40000), 31000, "clamp min");
	CHECK_EQ(cam_quantize_antiband_us(11000, 50, 21000, 0), 21000, "clamp min only");
	CHECK_EQ(cam_quantize_antiband_us(11000, 50, 0, 9000), 9000, "clamp max only");
	CHECK_EQ(cam_quantize_antiband_us(20000, 50, 10000, 30000), 20000, "inside the limits");
	CHECK_EQ(cam_quantize_antiband_us(25500, 50, 0, 26000), 26000, "held to the max that was given");
	/* a limit that lands between the grid's steps is a limit: the bands are given up for it */
	CHECK_EQ(cam_quantize_antiband_us(30000, 50, 1234, 23456), 23456, "off-grid but inside the limits");
}

static void
test_antiband_hold(void)
{
	/*
	 * Nothing held is the plain quantizer, everywhere -- the hold is an addition, not a variant of
	 * the rule the AE ladder depends on.
	 */
	for (uint32_t us = 0; us <= 60000; us += 7) {
		for (int hz = 0; hz <= 60; hz += 30) {
			CHECK_EQ(cam_quantize_antiband_us(us, hz, 0, 0),
			    cam_quantize_antiband_hold_us(us, hz, 0, 0, 0), "the hold with none is the quantizer");
		}
	}
	/*
	 * The multiple in place is held while AE's step stays within 0.6 of a half period of it, from
	 * either side -- 15 ms at 50 Hz is halfway between 10 and 20, and it must not swing.
	 */
	CHECK_EQ(cam_quantize_antiband_hold_us(15000, 50, 0, 0, 10000), 10000, "held from below");
	CHECK_EQ(cam_quantize_antiband_hold_us(15000, 50, 0, 0, 20000), 20000, "held from above");
	CHECK_EQ(cam_quantize_antiband_hold_us(15900, 50, 0, 0, 10000), 10000, "the edge of the window");
	CHECK_EQ(cam_quantize_antiband_hold_us(14100, 50, 0, 0, 20000), 20000, "the edge from above");
	CHECK_EQ(cam_quantize_antiband_hold_us(10000, 50, 0, 0, 10000), 10000, "no step at all");
	/* (and past 0.6 of a period it re-snaps to the nearest whole multiple) */
	CHECK_EQ(cam_quantize_antiband_hold_us(17000, 50, 0, 0, 10000), 20000, "past the window, up");
	CHECK_EQ(cam_quantize_antiband_hold_us(13000, 50, 0, 0, 20000), 10000, "past the window, down");
	CHECK_EQ(cam_quantize_antiband_hold_us(27000, 60, 0, 0, 16666), 24999, "60 Hz, past the window");
	CHECK_EQ(cam_quantize_antiband_hold_us(20000, 60, 0, 0, 16666), 16666, "60 Hz, held");
	/* a held value that is not a whole multiple, or that the limits no longer allow, is no hold */
	CHECK_EQ(cam_quantize_antiband_hold_us(15000, 50, 0, 0, 12345), 20000, "a held 12.345 ms is not a multiple");
	CHECK_EQ(cam_quantize_antiband_hold_us(15000, 50, 0, 9000, 10000), 9000, "a held 10 ms the max forbids");
	CHECK_EQ(cam_quantize_antiband_hold_us(15000, 50, 11000, 0, 10000), 20000, "a held 10 ms the min forbids");
	/* daylight has no multiple to hold, and neither has a frequency that is not the mains' */
	CHECK_EQ(cam_quantize_antiband_hold_us(5000, 50, 0, 0, 10000), 5000, "daylight is not held");
	CHECK_EQ(cam_quantize_antiband_hold_us(15000, 0, 0, 0, 10000), 15000, "off holds nothing");
	/* the swing the hold exists to stop: AE's step wanders about halfway between 10 and 20 ms */
	{
		uint32_t held = 0;

		for (int i = 0; i < 64; i++) {
			uint32_t want = (i % 2) ? 15300 : 14700;
			uint32_t q = cam_quantize_antiband_hold_us(want, 50, 0, 0, held);

			if (held == 0) {
				held = q;
			}
			CHECK_EQ(q, held, "the exposure stayed on one multiple through the swing");
			CHECK(q % 10000u == 0, "the held exposure is on the grid (%u)", q);
		}
	}
}

/* ---------------------------------------------------------------------------------------------
 * the tone's S-curve
 * ------------------------------------------------------------------------------------------- */

/* (the longest run of one code: a curve that shelves is a curve that has lost a stretch of the picture) */
static int
longest_flat(const uint8_t lut[256])
{
	int run = 1, best = 1;

	for (int i = 1; i < 256; i++) {
		if (lut[i] == lut[i - 1]) {
			if (++run > best) {
				best = run;
			}
		} else {
			run = 1;
		}
	}
	return best;
}

static void
test_scurve_ends_and_monotone(void)
{
	/* what the ISP is given: its own 0.48/0.03, and what a tester's knobs may pass */
	static const float sane_c[] = { 0.0f, 0.24f, 0.48f };
	static const float sane_t[] = { 0.0f, 0.03f, 0.10f, 0.18f };
	/* and past them, where a caller has no business being: held to the range, still monotone, still 0 and 255 */
	static const float wild_c[] = { 0.75f, 1.0f, 1.7f, -1.0f };
	static const float wild_t[] = { 0.35f, 0.5f, 0.9f, -1.0f };
	uint8_t lut[256];

	for (size_t i = 0; i < sizeof(sane_c) / sizeof(sane_c[0]); i++) {
		for (size_t j = 0; j < sizeof(sane_t) / sizeof(sane_t[0]); j++) {
			memset(lut, 0xA5, sizeof(lut));
			cam_scurve_lut_build(lut, sane_c[i], sane_t[j]);
			CHECK_EQ(lut[0], 0, "the curve's black");
			CHECK_EQ(lut[255], 255, "the curve's white");
			for (int k = 1; k < 256; k++) {
				CHECK(lut[k] >= lut[k - 1],
				    "not monotone: contrast %.2f toe %.2f at %d (%u after %u)",
				    (double)sane_c[i], (double)sane_t[j], k, lut[k], lut[k - 1]);
			}
			CHECK(longest_flat(lut) <= 3, "a shelf of %d codes: contrast %.2f toe %.2f",
			    longest_flat(lut), (double)sane_c[i], (double)sane_t[j]);
		}
	}
	for (size_t i = 0; i < sizeof(wild_c) / sizeof(wild_c[0]); i++) {
		for (size_t j = 0; j < sizeof(wild_t) / sizeof(wild_t[0]); j++) {
			memset(lut, 0xA5, sizeof(lut));
			cam_scurve_lut_build(lut, wild_c[i], wild_t[j]);
			CHECK_EQ(lut[0], 0, "the wild curve's black");
			CHECK_EQ(lut[255], 255, "the wild curve's white");
			for (int k = 1; k < 256; k++) {
				CHECK(lut[k] >= lut[k - 1],
				    "not monotone: contrast %.2f toe %.2f at %d (%u after %u)",
				    (double)wild_c[i], (double)wild_t[j], k, lut[k], lut[k - 1]);
			}
		}
	}
	/* a NULL table is nothing at all, not a crash */
	cam_scurve_lut_build(NULL, 0.48f, 0.03f);
}

static void
test_scurve_shape(void)
{
	uint8_t lut[256];

	/* the curve vayu's stills ask for: 0.48 with a soft toe (0.03) */
	cam_scurve_lut_build(lut, 0.48f, 0.03f);
	CHECK_EQ(lut[0], 0, "0 -> 0");
	CHECK_EQ(lut[255], 255, "255 -> 255");
	CHECK(lut[51] < 51, "the darks are darker than a straight line (%d at 51)", lut[51]);
	CHECK(lut[204] > 204, "the lights are brighter than a straight line (%d at 204)", lut[204]);
	CHECK(lut[128] >= 124 && lut[128] <= 140, "the middle stays near where it was (%d at 128)",
	    lut[128]);
	/* (the toe: the bottom of the curve is no crushed black -- 13 of the first 16 codes hold their own) */
	CHECK(lut[16] >= 10, "the toe does not crush the deep shadows (%d over the first 16 codes)", lut[16]);
	/* (and the top: white is not clipped early, so a sky keeps its shape) */
	CHECK(lut[242] <= 250, "the top of the range is not clipped early (%d at 242)", lut[242]);
	CHECK(lut[255] - lut[240] <= 20, "the top is not lifted away from white (%d over the last 16)",
	    lut[255] - lut[240]);

	/* contrast 0 with no toe is the straight line the gamma table made (no tone at all) */
	cam_scurve_lut_build(lut, 0.0f, 0.0f);
	for (int i = 0; i < 256; i++) {
		CHECK_EQ(lut[i], (unsigned)i, "contrast 0, toe 0 is the identity");
	}
	/* and the greater the contrast, the further the points move from it */
	{
		uint8_t more[256];

		cam_scurve_lut_build(lut, 0.24f, 0.03f);
		cam_scurve_lut_build(more, 0.60f, 0.03f);
		CHECK(more[51] < lut[51], "more contrast darkens the darks further (%u against %u)",
		    more[51], lut[51]);
		CHECK(more[204] > lut[204], "more contrast brightens the lights further (%u against %u)",
		    more[204], lut[204]);
	}
}

/* ---------------------------------------------------------------------------------------------
 * the ARM64 prologue
 * ------------------------------------------------------------------------------------------- */

static void
test_prologue_shapes(void)
{
	struct vmg_prologue pro;
	const char *why = NULL;
	/* stp x29, x30, [sp, #-16]!; mov x29, sp; ... (what a bool function's entry looks like) */
	uint32_t stp[4] = { 0xA9BF7BFD, 0x910003FD, 0xAA0103E0, 0xD503201F };
	uint32_t sub[4] = { 0xD10243FF, 0xA9BF7BFD, 0x910003FD, 0xB90023E0 };
	/* arm64e: pacibsp; stp x29, x30, [sp, #-16]!; mov x29, sp; nop */
	uint32_t pac[4] = { 0xD503237F, 0xA9BF7BFD, 0x910003FD, 0xD503201F };
	uint32_t bti[4] = { 0xD503245F, 0xD503237F, 0xA9BF7BFD, 0x910003FD };

	memset(&pro, 0, sizeof(pro));
	CHECK(vmg_decode(stp, &pro, &why), "stp prologue refused: %s", why);
	CHECK_EQ(pro.kind, VMG_STP_FP_LR, "stp recognised");
	CHECK_EQ(pro.pac, 0, "stp is not PAC'd");
	for (int i = 0; i < 4; i++) {
		CHECK_EQ(pro.saved[i], stp[i], "the stp prologue's words saved");
	}
	CHECK(vmg_decode(sub, &pro, &why), "sub sp prologue refused: %s", why);
	CHECK_EQ(pro.kind, VMG_SUB_SP, "sub sp recognised");
	CHECK(vmg_decode(pac, &pro, &why), "pacibsp prologue refused: %s", why);
	CHECK_EQ(pro.kind, VMG_PAC, "pacibsp recognised");
	CHECK_EQ(pro.pac, 1, "pacibsp is PAC'd");
	CHECK(vmg_decode(bti, &pro, &why), "bti prologue refused: %s", why);
	CHECK_EQ(pro.kind, VMG_BTI, "bti recognised");
	CHECK_EQ(pro.pac, 1, "bti then pacibsp is PAC'd");
}

static void
test_prologue_refusals(void)
{
	struct vmg_prologue pro;
	const char *why = NULL;
	/* an instruction this patch has no business being put over */
	uint32_t odd[4] = { 0x394003E0, 0xA9BF7BFD, 0x910003FD, 0xD503201F };
	/* a function shorter than the patch: its ret is inside the 16 bytes */
	uint32_t short_ret[4] = { 0xD503201F, 0xD65F03C0, 0x00000000, 0x00000000 };
	uint32_t short_br[4] = { 0xA9BF7BFD, 0xD61F0200, 0x910003FD, 0xD503201F };
	uint32_t short_b[4] = { 0xD10243FF, 0x14000002, 0x910003FD, 0xD503201F };
	/* our own branch, already there */
	uint32_t patched[4] = { VMG_BRANCH_LDR_X16, VMG_BRANCH_BR_X16, 0x12345678, 0x00000001 };
	/* a 32-bit stp, a 32-bit sub sp, and the rd of a sub that is not sp */
	uint32_t stp32[4] = { 0x297BFFFD, 0x910003FD, 0xAA0103E0, 0xD503201F };
	uint32_t sub32[4] = { 0x510003FF, 0xA9BF7BFD, 0x910003FD, 0xB90023E0 };
	uint32_t sub_rd[4] = { 0xD10043E0, 0xA9BF7BFD, 0x910003FD, 0xB90023E0 };
	uint32_t zero4[4] = { 0x00000000, 0x00000000, 0x00000000, 0x00000000 };

	memset(&pro, 0, sizeof(pro));
	pro.kind = 77;
	CHECK(!vmg_decode(odd, &pro, &why), "an unknown instruction was patched");
	CHECK(why != NULL && strstr(why, "not a prologue") != NULL, "the refusal says why (%s)", why);
	CHECK_EQ(pro.kind, 77, "a refusal leaves the prologue's kind alone");
	for (int i = 0; i < 4; i++) {
		CHECK_EQ(pro.saved[i], 0, "a refusal saves nothing");
	}
	CHECK(!vmg_decode(short_ret, &pro, &why), "a function ending in ret inside the patch was patched");
	CHECK(why != NULL && strstr(why, "ends inside") != NULL, "the short-ret refusal says why (%s)", why);
	CHECK(!vmg_decode(short_br, &pro, &why), "a function ending in br inside the patch was patched");
	CHECK(!vmg_decode(short_b, &pro, &why), "a function ending in b inside the patch was patched");
	CHECK(!vmg_decode(patched, &pro, &why), "a patch that is already there was patched again");
	CHECK(why != NULL && strcmp(why, "already patched") == 0, "the second patch is named (%s)", why);
	CHECK(!vmg_decode(stp32, &pro, &why), "a 32-bit stp was patched");
	CHECK(!vmg_decode(sub32, &pro, &why), "a 32-bit sub was patched");
	CHECK(!vmg_decode(sub_rd, &pro, &why), "a sub sp into another register was patched");
	CHECK(!vmg_decode(zero4, &pro, &why), "zeroed code was patched");
	CHECK(!vmg_decode(NULL, &pro, &why), "no code was patched");
	CHECK(!vmg_decode(odd, NULL, &why), "a NULL destination was written");
}

static void
test_prologue_patch_round_trip(void)
{
	struct vmg_prologue pro;
	const char *why = NULL;
	uint32_t code[4] = { 0xA9BF7BFD, 0x910003FD, 0xAA0103E0, 0xD503201F };
	uint32_t want[4];
	uintptr_t target = (uintptr_t)0x0000000102A3B4C8ull;	/* (a pointer with both halves set) */

	CHECK(vmg_decode(code, &pro, &why), "the prologue refused: %s", why);
	vmg_encode_branch((uint64_t)target, want);
	CHECK_EQ(want[0], 0x58000050, "ldr x16, #8");
	CHECK_EQ(want[1], 0xD61F0200, "br x16");
	CHECK_EQ(want[2], 0x02A3B4C8, "the address's low half");
	CHECK_EQ(want[3], 0x00000001, "the address's high half");
	CHECK(vmg_is_patched(want), "the encoded patch does not read back as one");
	CHECK(!vmg_is_patched(code), "the untouched prologue reads back as patched");

	/* the patch is put there, then taken back: the four words are the four words again */
	memcpy(code, want, sizeof(want));
	{
		const char *why2 = NULL;

		CHECK(!vmg_decode(code, &pro, &why2), "a patched entry decoded as patchable");
	}
	vmg_restore(&pro, code);
	CHECK_EQ(code[0], 0xA9BF7BFD, "the stp is back");
	CHECK_EQ(code[1], 0x910003FD, "mov x29, sp is back");
	CHECK_EQ(code[2], 0xAA0103E0, "the third word is back");
	CHECK_EQ(code[3], 0xD503201F, "the fourth word is back");
	/* (and the branch is 16 bytes: it must not be one word short of the words it overwrites) */
	CHECK_EQ(VMG_PATCH_BYTES, 4u * 4u, "the patch is 16 bytes");
	CHECK_EQ(sizeof(((struct vmg_prologue *)0)->saved), VMG_PATCH_BYTES, "four words are saved");
}

int
main(void)
{
	printf("f31 userland: the antibanding quantizer, the S-curve, the ARM64 prologue\n");
	test_antiband_50();
	test_antiband_60();
	test_antiband_off_and_daylight();
	test_antiband_clamp();
	test_antiband_hold();
	test_scurve_ends_and_monotone();
	test_scurve_shape();
	test_prologue_shapes();
	test_prologue_refusals();
	test_prologue_patch_round_trip();
	printf("%d checks, %d failures\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
