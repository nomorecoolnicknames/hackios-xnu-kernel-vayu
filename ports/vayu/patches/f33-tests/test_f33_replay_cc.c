/*
 * test_f33_replay_cc.c: the host test for round f33 -- the policy that makes native tap-to-record
 * work on vayu (SM8150, iOS 27 24A446 and iOS 16.5 20F66), and the Control Center module
 * configuration that makes the Screen Recording tile exist at all.
 *
 * What it proves, and why each one is here:
 *
 *  - boot-arg gating: with vayu_replay_enc absent, =0 or unparsable the whole feature is off, and
 *    a 1024-byte boot-arg truncation (the f32 bug) loses the switch on iOS 27, where kern.bootargs
 *    is ~3.9 KB. The switch must survive being 3.9 KB in.
 *
 *  - the encoder-specification matrix: EnableHardwareAcceleratedVideoEncoder is ALWAYS set to false
 *    and NEVER removed (with the key absent, iOS 27 VideoToolbox tried the non-existent hardware
 *    encoder and answered -12912, kVTVideoEncoderMalfunctionErr);
 *    RequireHardwareAcceleratedVideoEncoder is stripped, because a caller's true must not veto the
 *    software encoder, and the retry sets it false explicitly.
 *
 *  - the retry decision matrix: after -12912 / -12908 / -12902 the create is retried as 'hvc1'
 *    (also when the caller asked for 'avc1', which needs vayu_replay_hevc_fallback) with
 *    kVTVideoEncoderSpecification_EncoderID set to the EncoderID captured from
 *    VTCopyVideoEncoderList ("anon-5" on iOS 27) and both hardware flags explicitly false. Once
 *    only: a retry of a retry is refused.
 *
 *  - vayu_cc_config.h: fresh generation, the module-identifiers array patch, byte-identical
 *    idempotence (patching an already-patched file changes nothing and never duplicates the
 *    module), the nested-container case, and every error path (binary plist, no root dict, a
 *    module-identifiers whose value is not an array, a short buffer, overlapping buffers).
 *
 * Build and run (host):
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 -I out out/test_f33_replay_cc.c -o test_f33_replay_cc
 *   ./test_f33_replay_cc
 *
 * Nothing here needs an Apple framework: the policy header and the Control Center header are pure
 * C11, which is the point (the dylib and this test compile the same code).
 */
#include "vayu_cc_config.h"
#include "vayu_replay_policy.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- the smallest test harness that still says which check failed ------------------------------ */

static struct {
	const char *test;
	int checks;
	int failures;
	const char *first_what;
	const char *first_file;
	int first_line;
} run_state;

static void
vayu_check(bool condition, const char *what, const char *file, int line)
{
	run_state.checks++;
	if (condition) {
		return;
	}
	run_state.failures++;
	if (run_state.first_what == NULL) {
		run_state.first_what = what;
		run_state.first_file = file;
		run_state.first_line = line;
	}
}

#define CHECK(condition) \
	vayu_check((condition) != 0, #condition, __FILE__, __LINE__)

/* a helper for "this string is what I expect", so a failure prints both sides */
static void
vayu_check_string(const char *actual, const char *expected, const char *what, const char *file,
    int line)
{
	bool same = actual != NULL && expected != NULL && strcmp(actual, expected) == 0;

	vayu_check(same, what, file, line);
	if (!same) {
		printf("      expected \"%s\", got \"%s\"\n", expected != NULL ? expected : "(null)",
		    actual != NULL ? actual : "(null)");
	}
}

#define CHECK_STRING(actual, expected) \
	vayu_check_string((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)

/* how many times NEEDLE appears in HAYSTACK (non-overlapping) */
static int
vayu_count_of(const char *haystack, const char *needle)
{
	size_t needle_length = strlen(needle);
	const char *at = haystack;
	int count = 0;

	if (needle_length == 0) {
		return 0;
	}
	while ((at = strstr(at, needle)) != NULL) {
		count++;
		at += needle_length;
	}
	return count;
}

/* ---- fixtures ---------------------------------------------------------------------------------- */

/* the shape iOS 16.5 ships: one module-identifiers array with the user's tiles */
static const char plist_with_tiles[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>module-identifiers</key>\n"
    "\t<array>\n"
    "\t\t<string>com.apple.control-center.Camera</string>\n"
    "\t\t<string>com.apple.control-center.Flashlight</string>\n"
    "\t</array>\n"
    "</dict>\n"
    "</plist>\n";

/* a plist that has no module-identifiers key at all */
static const char plist_without_key[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>some-other-key</key>\n"
    "\t<string>and its value</string>\n"
    "</dict>\n"
    "</plist>\n";

/* an empty array: <array/> has to become <array><string>...</string></array> in place */
static const char plist_empty_array[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>module-identifiers</key>\n"
    "\t<array/>\n"
    "</dict>\n"
    "</plist>\n";

/* the module already there, among others, with whitespace inside the string element */
static const char plist_already_present[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>module-identifiers</key>\n"
    "\t<array>\n"
    "\t\t<string>com.apple.control-center.Camera</string>\n"
    "\t\t<string>\n\t\t\tcom.apple.replaykit.controlcenter.screencapture\n\t\t</string>\n"
    "\t</array>\n"
    "</dict>\n"
    "</plist>\n";

/*
 * The case the f33 review found in the patcher: a nested dict that holds its own module-identifiers,
 * and a scalar element before it. The patcher must not mistake that nested array for the root one:
 * the root <key>module-identifiers</key> it adds carries one tab, the nested one two.
 */
static const char plist_nested[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>page1</key>\n"
    "\t<dict>\n"
    "\t\t<key>grid-size</key>\n"
    "\t\t<string>4x6</string>\n"
    "\t\t<key>module-identifiers</key>\n"
    "\t\t<array>\n"
    "\t\t\t<string>com.apple.control-center.wifi</string>\n"
    "\t\t</array>\n"
    "\t</dict>\n"
    "</dict>\n"
    "</plist>\n";

static const char plist_key_with_dict[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>module-identifiers</key>\n"
    "\t<dict><key>a</key><string>b</string></dict>\n"
    "</dict>\n"
    "</plist>\n";

static const char plist_no_dict[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<plist version=\"1.0\">\n"
    "<array>\n"
    "\t<string>com.apple.control-center.Camera</string>\n"
    "</array>\n"
    "</plist>\n";

/* ---- 1: boot-arg gating (default off) --------------------------------------------------------- */

static void
test_bootarg_default_off(void)
{
	struct vayu_replay_cfg cfg;

	/* nothing at all: the feature is off, the fallback is not armed, 6 threads */
	CHECK(!vayu_replay_cfg_parse(NULL, &cfg));
	CHECK(cfg.enc == 0);
	CHECK(cfg.hevc_fallback == 0);
	CHECK(cfg.threads == VAYU_REPLAY_THREADS_DEFAULT);
	CHECK(cfg.enc_given == 0);
	CHECK(cfg.unknown == 0 && cfg.bad_values == 0);

	/* an empty bootargs line is exactly the same */
	CHECK(!vayu_replay_cfg_parse("", &cfg));
	CHECK(cfg.enc == 0 && cfg.hevc_fallback == 0);

	/* and so is a bootargs line of somebody else's arguments */
	CHECK(!vayu_replay_cfg_parse("kext=1 debug=0x144 -v csr-active-config=0", &cfg));
	CHECK(cfg.enc == 0 && cfg.unknown == 0 && cfg.bad_values == 0);

	/* vayu_replay_enc=0: given, valid, still off -- and it must not arm the fallback */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=0", &cfg));
	CHECK(cfg.enc == 0);
	CHECK(cfg.enc_given == 1);
	CHECK(cfg.hevc_fallback == 0);

	/* hevc_fallback=1 alone must not turn the feature on */
	CHECK(vayu_replay_cfg_parse("vayu_replay_hevc_fallback=1", &cfg));
	CHECK(cfg.enc == 0);
	CHECK(cfg.hevc_fallback == 0);
	CHECK(cfg.hevc_fallback_given == 1);

	/* the switch on: the fallback defaults to armed, exactly as iOS 16.5 ran it */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1", &cfg));
	CHECK(cfg.enc == 1);
	CHECK(cfg.hevc_fallback == 1);
	CHECK(cfg.hevc_fallback_given == 0);

	/* the switch on with the fallback off */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_hevc_fallback=0", &cfg));
	CHECK(cfg.enc == 1 && cfg.hevc_fallback == 0 && cfg.hevc_fallback_given == 1);

	/* order does not matter: the fallback is gated at the end, not while reading */
	CHECK(vayu_replay_cfg_parse("vayu_replay_hevc_fallback=0 vayu_replay_enc=1", &cfg));
	CHECK(cfg.enc == 1 && cfg.hevc_fallback == 0);
}

static void
test_bootarg_syntax(void)
{
	struct vayu_replay_cfg cfg;

	/* the kernel's own spelling, with the dash */
	CHECK(vayu_replay_cfg_parse("-vayu_replay_enc=1", &cfg));
	CHECK(cfg.enc == 1);

	/* case-insensitive, like every other boot-arg */
	CHECK(vayu_replay_cfg_parse("VAYU_REPLAY_ENC=1", &cfg));
	CHECK(cfg.enc == 1);

	/* a leading key that is not ours, a trailing newline (sysctl always has one) */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1\n", &cfg));
	CHECK(cfg.enc == 1);
	CHECK(vayu_replay_cfg_parse("  \t vayu_replay_enc=1 \t ", &cfg));
	CHECK(cfg.enc == 1);

	/* the last occurrence wins */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_enc=0", &cfg));
	CHECK(cfg.enc == 0);
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=0 vayu_replay_enc=1", &cfg));
	CHECK(cfg.enc == 1);

	/* a bad value keeps the default, is counted, and does not count as "seen" */
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc=2", &cfg));
	CHECK(cfg.enc == 0);
	CHECK(cfg.bad_values == 1);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc=yes", &cfg));
	CHECK(cfg.enc == 0 && cfg.bad_values == 1);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc", &cfg));
	CHECK(cfg.enc == 0 && cfg.bad_values == 1);

	/* a key we do not know is counted as unknown and changes nothing */
	CHECK(!vayu_replay_cfg_parse("vayu_replay_frobnicate=1", &cfg));
	CHECK(cfg.unknown == 1 && cfg.enc == 0);
	/* ... and a key that is not whole is not the switch */
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc2=1", &cfg));
	CHECK(cfg.enc == 0 && cfg.unknown == 1);
	CHECK(!vayu_replay_cfg_parse("xvayu_replay_enc=1", &cfg));
	CHECK(cfg.enc == 0 && cfg.unknown == 0);

	/* threads: clamped into 1..7, and a non-number is a bad value */
	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=4", &cfg));
	CHECK(cfg.threads == 4 && cfg.threads_given == 1);
	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=0", &cfg));
	CHECK(cfg.threads == VAYU_REPLAY_THREADS_MIN);
	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=99", &cfg));
	CHECK(cfg.threads == VAYU_REPLAY_THREADS_MAX);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_threads=seven", &cfg));
	CHECK(cfg.threads == VAYU_REPLAY_THREADS_DEFAULT && cfg.bad_values == 1);
}

/* the f32 bug: the switch sat past the 1024th byte of iOS 27's ~3.9 KB kern.bootargs */
static void
test_bootarg_long_buffer(void)
{
	char bootargs[4096];
	char truncated[1025];
	struct vayu_replay_cfg cfg;
	size_t used = 0;

	CHECK(VAYU_REPLAY_BOOTARGS_MAX >= 4096);
	memset(bootargs, 0, sizeof(bootargs));
	while (used < 1100) {
		const char token[] = "debug=0x144 ";

		if (used + sizeof(token) >= sizeof(bootargs)) {
			break;
		}
		memcpy(bootargs + used, token, sizeof(token) - 1);
		used += sizeof(token) - 1;
	}
	CHECK(used >= 1024);
	memcpy(bootargs + used, "vayu_replay_enc=1\n", sizeof("vayu_replay_enc=1\n"));
	used += sizeof("vayu_replay_enc=1\n") - 1;
	CHECK(used < sizeof(bootargs));

	/* whole buffer: the switch is found, which is what char args[8192] buys */
	CHECK(vayu_replay_cfg_parse(bootargs, &cfg));
	CHECK(cfg.enc == 1);

	/* the same arguments cut at 1024 bytes: the switch is gone, and the feature stays off */
	memcpy(truncated, bootargs, sizeof(truncated) - 1);
	truncated[sizeof(truncated) - 1] = '\0';
	CHECK(strstr(truncated, "vayu_replay_enc") == NULL);
	vayu_replay_cfg_parse(truncated, &cfg);
	CHECK(cfg.enc == 0);
}

/* ---- 2: the encoder-specification matrix ------------------------------------------------------- */

static void
test_encoder_specification_matrix(void)
{
	/* EnableHardwareAcceleratedVideoEncoder: explicit false, never removed */
	CHECK(vayu_replay_spec_action_for_key("EnableHardwareAcceleratedVideoEncoder") ==
	    VAYU_REPLAY_SPEC_SET_FALSE);
	CHECK(vayu_replay_spec_action_for_key("EnableHardwareAcceleratedVideoEncoder") !=
	    VAYU_REPLAY_SPEC_REMOVE);
	/* the same answer whatever case the caller spells it in */
	CHECK(vayu_replay_spec_action_for_key("enablehardwareacceleratedvideoencoder") ==
	    VAYU_REPLAY_SPEC_SET_FALSE);
	CHECK(vayu_replay_spec_action_for_key("ENABLEHARDWAREACCELERATEDVIDEOENCODER") ==
	    VAYU_REPLAY_SPEC_SET_FALSE);

	/* RequireHardwareAcceleratedVideoEncoder: stripped (a caller's true must not veto us) */
	CHECK(vayu_replay_spec_action_for_key("RequireHardwareAcceleratedVideoEncoder") ==
	    VAYU_REPLAY_SPEC_REMOVE);
	CHECK(vayu_replay_spec_action_for_key("requirehardwareacceleratedvideoencoder") ==
	    VAYU_REPLAY_SPEC_REMOVE);

	/* the other hardware-only tuning keys are stripped too */
	CHECK(vayu_replay_spec_action_for_key("RealTime") == VAYU_REPLAY_SPEC_REMOVE);
	CHECK(vayu_replay_spec_action_for_key("ProfileLevel") == VAYU_REPLAY_SPEC_REMOVE);
	CHECK(vayu_replay_spec_action_for_key("MaxFrameDelayCount") == VAYU_REPLAY_SPEC_REMOVE);
	CHECK(vayu_replay_spec_action_for_key("AverageNonDroppableFrameRate") ==
	    VAYU_REPLAY_SPEC_REMOVE);
	CHECK(vayu_replay_spec_action_for_key("UsingHardwareAcceleratedVideoEncoder") ==
	    VAYU_REPLAY_SPEC_REMOVE);

	/* everything that changes what the output is stays exactly as the caller wrote it */
	CHECK(vayu_replay_spec_action_for_key("EncoderID") == VAYU_REPLAY_SPEC_KEEP);
	CHECK(vayu_replay_spec_action_for_key("AverageBitRate") == VAYU_REPLAY_SPEC_KEEP);
	CHECK(vayu_replay_spec_action_for_key("ExpectedFrameRate") == VAYU_REPLAY_SPEC_KEEP);
	CHECK(vayu_replay_spec_action_for_key("MaxKeyFrameInterval") == VAYU_REPLAY_SPEC_KEEP);
	CHECK(vayu_replay_spec_action_for_key("AllowFrameReordering") == VAYU_REPLAY_SPEC_KEEP);
	CHECK(vayu_replay_spec_action_for_key("Quality") == VAYU_REPLAY_SPEC_KEEP);
	CHECK(vayu_replay_spec_action_for_key("") == VAYU_REPLAY_SPEC_KEEP);
	CHECK(vayu_replay_spec_action_for_key(NULL) == VAYU_REPLAY_SPEC_KEEP);

	/* the hardware-only predicate itself */
	CHECK(vayu_replay_is_hw_only_prop("EnableHardwareAcceleratedVideoEncoder"));
	CHECK(vayu_replay_is_hw_only_prop("RequireHardwareAcceleratedVideoEncoder"));
	CHECK(!vayu_replay_is_hw_only_prop("EncoderID"));
	CHECK(!vayu_replay_is_hw_only_prop("AverageBitRate"));
	CHECK(!vayu_replay_is_hw_only_prop(NULL));
	CHECK(!vayu_replay_is_hw_only_prop(""));
}

static void
test_encoder_specification_plan(void)
{
	static const char *const keys[] = {
		"EnableHardwareAcceleratedVideoEncoder",	/* set false */
		"RequireHardwareAcceleratedVideoEncoder",	/* removed */
		"RealTime",					/* removed */
		"EncoderID",					/* kept */
		"AverageBitRate",				/* kept */
	};
	struct vayu_replay_spec_plan plan;

	memset(&plan, 0xAA, sizeof(plan));
	vayu_replay_spec_plan_keys(keys, sizeof(keys) / sizeof(keys[0]), &plan);
	CHECK(plan.set_enable_false == 1);
	CHECK(plan.remove_count == 2);		/* Require + RealTime, never Enable */
	CHECK(plan.keep_count == 2);

	/* an empty specification still gets the explicit false inserted */
	vayu_replay_spec_plan_keys(NULL, 0, &plan);
	CHECK(plan.set_enable_false == 1);
	CHECK(plan.remove_count == 0);
	CHECK(plan.keep_count == 0);

	/* a plan with Enable only: removed count stays zero, which is the whole f33 lesson */
	{
		static const char *const enable_only[] = {
			"EnableHardwareAcceleratedVideoEncoder",
		};

		vayu_replay_spec_plan_keys(enable_only, 1, &plan);
		CHECK(plan.set_enable_false == 1);
		CHECK(plan.remove_count == 0);
	}

	/* a NULL plan is not a crash */
	vayu_replay_spec_plan_keys(keys, sizeof(keys) / sizeof(keys[0]), NULL);
}

/* ---- 3: the retry decision matrix -------------------------------------------------------------- */

static void
test_retry_matrix(void)
{
	static const int32_t statuses[] = { -12912, -12908, -12902 };
	struct vayu_replay_cfg cfg;
	struct vayu_replay_retry_plan plan;
	size_t i;

	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1", &cfg));
	CHECK(cfg.enc == 1 && cfg.hevc_fallback == 1);

	for (i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
		int32_t status = statuses[i];

		CHECK(vayu_replay_status_is_encoder_creation_failure(status));

		/* 'hvc1' failed: retry 'hvc1' with the captured software EncoderID */
		memset(&plan, 0xAA, sizeof(plan));
		CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, status, 0,
		    "anon-5", &plan));
		CHECK(plan.action == VAYU_REPLAY_RETRY_SAME_CODEC_WITH_SOFTWARE_ENCODER);
		CHECK(plan.codec_type == VAYU_REPLAY_CODEC_HEVC);
		CHECK(plan.force_enable_false == 1);
		CHECK(plan.force_require_false == 1);
		CHECK(plan.set_encoder_id == 1);
		CHECK_STRING(plan.encoder_id, "anon-5");

		/* 'avc1' failed and the fallback is armed: retry as 'hvc1' with the same ID */
		memset(&plan, 0, sizeof(plan));
		CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_H264, status, 0,
		    "anon-5", &plan));
		CHECK(plan.action == VAYU_REPLAY_RETRY_HEVC_WITH_SOFTWARE_ENCODER);
		CHECK(plan.codec_type == VAYU_REPLAY_CODEC_HEVC);
		CHECK(plan.force_enable_false == 1);
		CHECK(plan.force_require_false == 1);
		CHECK(plan.set_encoder_id == 1);
		CHECK_STRING(plan.encoder_id, "anon-5");

		/* a capture that failed: the registered ID string is the fallback */
		memset(&plan, 0, sizeof(plan));
		CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, status, 0,
		    NULL, &plan));
		CHECK_STRING(plan.encoder_id, VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID);
		memset(&plan, 0, sizeof(plan));
		CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, status, 0,
		    "", &plan));
		CHECK_STRING(plan.encoder_id, VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID);

		/* no second retry, ever */
		memset(&plan, 0, sizeof(plan));
		CHECK(!vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, status, 1,
		    "anon-5", &plan));
		CHECK(plan.action == VAYU_REPLAY_RETRY_NONE);
	}

	/* 'avc1' without vayu_replay_hevc_fallback: no codec conversion */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_hevc_fallback=0", &cfg));
	memset(&plan, 0, sizeof(plan));
	CHECK(!vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_H264, -12912, 0,
	    "anon-5", &plan));
	CHECK(plan.action == VAYU_REPLAY_RETRY_NONE);
	/* ... but the ID retry for 'hvc1' is always allowed: that is the iOS 27 fix */
	memset(&plan, 0, sizeof(plan));
	CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, -12912, 0,
	    "anon-5", &plan));
	CHECK(plan.action == VAYU_REPLAY_RETRY_SAME_CODEC_WITH_SOFTWARE_ENCODER);

	/* the master switch off: nothing is retried, and the plan is zeroed */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=0", &cfg));
	memset(&plan, 0xAA, sizeof(plan));
	CHECK(!vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, -12912, 0,
	    "anon-5", &plan));
	CHECK(plan.action == VAYU_REPLAY_RETRY_NONE);
	CHECK(plan.set_encoder_id == 0);

	/* the statuses that are not an encoder-creation failure are never retried */
	{
		static const int32_t other[] = { 0, -12100, -12102, -12103, -12104, -12903, 1 };

		CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1", &cfg));
		for (i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
			CHECK(!vayu_replay_status_is_encoder_creation_failure(other[i]));
			memset(&plan, 0xAA, sizeof(plan));
			CHECK(!vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC,
			    other[i], 0, "anon-5", &plan));
			CHECK(plan.action == VAYU_REPLAY_RETRY_NONE);
		}
	}

	/* a codec this library has no software encoder for is not converted */
	memset(&plan, 0, sizeof(plan));
	CHECK(!vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_FOURCC('h', '2', '6', '3'),
	    -12912, 0, "anon-5", &plan));

	/* a NULL configuration or a NULL plan is refused, not dereferenced */
	CHECK(!vayu_replay_retry_plan_for_failure(NULL, VAYU_REPLAY_CODEC_HEVC, -12912, 0, "anon-5",
	    &plan));
	CHECK(!vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, -12912, 0, "anon-5",
	    NULL));

	/* the id helper itself */
	CHECK_STRING(vayu_replay_software_encoder_id("anon-5"), "anon-5");
	CHECK_STRING(vayu_replay_software_encoder_id(NULL), VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID);
	CHECK_STRING(vayu_replay_software_encoder_id(""), VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID);
}

static void
test_soften_and_legacy_predicate(void)
{
	struct vayu_replay_cfg cfg;
	struct vayu_replay_retry_plan plan;

	/* -12100 on a software session for a hardware-only key is the only thing softened */
	CHECK(vayu_replay_should_soften_status(-12100, 1));
	CHECK(!vayu_replay_should_soften_status(-12100, 0));
	CHECK(!vayu_replay_should_soften_status(-12102, 1));
	CHECK(!vayu_replay_should_soften_status(-12103, 1));
	CHECK(!vayu_replay_should_soften_status(-12104, 1));
	CHECK(!vayu_replay_should_soften_status(-12912, 1));
	CHECK(!vayu_replay_should_soften_status(-12908, 1));
	CHECK(!vayu_replay_should_soften_status(-12902, 1));
	CHECK(!vayu_replay_should_soften_status(0, 1));

	/* the legacy 'avc1' -> 'hvc1' predicate still answers the same question */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1", &cfg));
	CHECK(vayu_replay_should_fallback_codec(-12912, 1, &cfg));
	CHECK(vayu_replay_should_fallback_codec(-12908, 1, &cfg));
	CHECK(vayu_replay_should_fallback_codec(-12902, 1, &cfg));
	CHECK(vayu_replay_should_fallback_codec(-12100, 1, &cfg));
	CHECK(!vayu_replay_should_fallback_codec(-12912, 0, &cfg));	/* already HEVC */
	CHECK(!vayu_replay_should_fallback_codec(-12104, 1, &cfg));
	CHECK(!vayu_replay_should_fallback_codec(-12912, 1, NULL));

	/* and the f33 plan agrees with it */
	CHECK(vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_H264, -12912, 0, NULL,
	    &plan));
	CHECK(plan.action == VAYU_REPLAY_RETRY_HEVC_WITH_SOFTWARE_ENCODER);
}

static void
test_constant_values(void)
{
	/* the numbers the policy reasons about are VideoToolbox's own */
	CHECK(VAYU_REPLAY_ERR_ENCODER_MALFUNCTION == -12912);
	CHECK(VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER == -12908);
	CHECK(VAYU_REPLAY_ERR_ENCODER_UNAVAILABLE == -12902);
	CHECK(VAYU_REPLAY_ERR_PROPERTY_NOT_SUPPORTED == -12100);

	/* the four-character codes come out in the byte order CoreMedia uses */
	CHECK(VAYU_REPLAY_CODEC_HEVC == 0x68766331u);
	CHECK(VAYU_REPLAY_CODEC_H264 == 0x61766331u);
	CHECK(VAYU_REPLAY_FOURCC('h', 'v', 'c', '1') == VAYU_REPLAY_CODEC_HEVC);
	CHECK_STRING(VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID,
	    "com.apple.videotoolbox.videoencoder.hevc.vcp");

	/* the thread range the codec's own plist ships with */
	CHECK(VAYU_REPLAY_THREADS_MIN == 1);
	CHECK(VAYU_REPLAY_THREADS_MAX == 7);
	CHECK(VAYU_REPLAY_THREADS_DEFAULT >= VAYU_REPLAY_THREADS_MIN);
	CHECK(VAYU_REPLAY_THREADS_DEFAULT <= VAYU_REPLAY_THREADS_MAX);
}

/* ---- 4: the process list ----------------------------------------------------------------------- */

static void
test_target_processes(void)
{
	static const char *const admitted[] = {
		"replayd",
		"/usr/libexec/replayd",
		"videocodecd",
		"mediaserverd",
		"mediaplaybackd",
		"ReplayKitAngel",
		"SpringBoard",
		"vayu_screenrec",
		"VTEncoderXPCService",
		"VTDecoderXPCService",
		"cameracaptured",
	};
	static const char *const refused[] = {
		"notreplayd",
		"replayd2",
		"replay",
		"",
		"/",
		"/usr/libexec/",
		"bash",
	};
	size_t i;

	for (i = 0; i < sizeof(admitted) / sizeof(admitted[0]); i++) {
		CHECK(vayu_replay_target_process(admitted[i], 0));
	}
	for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		CHECK(!vayu_replay_target_process(refused[i], 0));
	}
	CHECK(!vayu_replay_target_process(NULL, 0));
	/* the debugging escape hatch admits any named process, but still not nothing */
	CHECK(vayu_replay_target_process("SpringBoard", 1));
	CHECK(vayu_replay_target_process("anything-at-all", 1));
	CHECK(!vayu_replay_target_process(NULL, 1));
	CHECK(!vayu_replay_target_process("", 1));
}

/* ---- 5: vayu_cc_config.h -- generation, patch, idempotence ------------------------------------- */

static void
test_cc_generate(void)
{
	char buffer[4096];
	struct vayu_cc_patch_info info, query;

	memset(buffer, 0, sizeof(buffer));
	CHECK(vayu_cc_module_config_generate(buffer, sizeof(buffer), &info) == VAYU_CC_OK);
	CHECK(info.created);
	CHECK(info.inserted);
	CHECK(info.inserted_key);
	CHECK(!info.already_present);
	CHECK(info.length == strlen(buffer));

	/* a real plist: an XML declaration, the Apple doctype, a root dict */
	CHECK(strncmp(buffer, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>", 38) == 0);
	CHECK(strstr(buffer, "-//Apple//DTD PLIST 1.0//EN") != NULL);
	CHECK(strstr(buffer, "<plist version=\"1.0\">") != NULL);
	CHECK(strstr(buffer, "<dict>") != NULL);
	CHECK(strstr(buffer, "</plist>") != NULL);

	/* and the one thing it exists for */
	CHECK(strstr(buffer, "<key>module-identifiers</key>") != NULL);
	CHECK(strstr(buffer, "<string>com.apple.replaykit.controlcenter.screencapture</string>") !=
	    NULL);
	CHECK(vayu_count_of(buffer, VAYU_CC_MODULE_ID) == 1);
	CHECK(vayu_cc_plist_mentions_module(buffer, info.length));

	/* the size query agrees with the real length, which is what vayu_preboot sizes its buffer by */
	{
		CHECK(vayu_cc_module_config_patch(NULL, 0, NULL, 0, &query) == VAYU_CC_OK);
		CHECK(query.length == info.length);
		CHECK(query.created);
	}

	/* a buffer of exactly info.length is one byte too small (the NUL is not counted) */
	{
		char tight[4096 + 1];

		CHECK(info.length + 1 <= sizeof(tight));
		CHECK(vayu_cc_module_config_patch(NULL, 0, tight, info.length, &query) ==
		    VAYU_CC_ERR_BUFFER_TOO_SMALL);
		CHECK(tight[0] == '\0');
		CHECK(query.length == info.length);
		/* one more byte and it fits */
		CHECK(vayu_cc_module_config_patch(NULL, 0, tight, info.length + 1, &query) ==
		    VAYU_CC_OK);
		CHECK(strlen(tight) == info.length);
	}
}

static void
test_cc_idempotent(void)
{
	char first[4096], second[4096];
	struct vayu_cc_patch_info one, two;

	/* generate, then patch the generated file: byte-identical, ALREADY_PRESENT, nothing inserted */
	CHECK(vayu_cc_module_config_generate(first, sizeof(first), &one) == VAYU_CC_OK);
	CHECK(vayu_cc_module_config_patch(first, one.length, second, sizeof(second), &two) ==
	    VAYU_CC_ALREADY_PRESENT);
	CHECK(two.already_present);
	CHECK(!two.inserted);
	CHECK(!two.created);
	CHECK(two.length == one.length);
	CHECK(strcmp(first, second) == 0);
	CHECK(vayu_count_of(second, VAYU_CC_MODULE_ID) == 1);

	/* a third pass changes nothing either */
	{
		char third[4096];
		struct vayu_cc_patch_info three;

		CHECK(vayu_cc_module_config_patch(second, two.length, third, sizeof(third),
		    &three) == VAYU_CC_ALREADY_PRESENT);
		CHECK(strcmp(second, third) == 0);
		CHECK(vayu_count_of(third, VAYU_CC_MODULE_ID) == 1);
	}

	/* the module-string scan is the cheap version of the same answer */
	CHECK(vayu_cc_plist_mentions_module(first, one.length));
	CHECK(!vayu_cc_plist_mentions_module("", 0));
	CHECK(!vayu_cc_plist_mentions_module(NULL, 100));
}

static void
test_cc_patch_existing_array(void)
{
	char patched[4096], again[4096];
	struct vayu_cc_patch_info info, second;
	size_t original_length = strlen(plist_with_tiles);

	CHECK(vayu_cc_module_config_patch(plist_with_tiles, original_length, patched,
	    sizeof(patched), &info) == VAYU_CC_OK);
	CHECK(info.inserted);
	CHECK(!info.inserted_key);		/* the key was already there */
	CHECK(!info.created);
	CHECK(!info.already_present);
	CHECK(info.length == strlen(patched));
	CHECK(info.length > original_length);

	/* the tiles the user had are still there, in order, and ours is added after them */
	CHECK(strstr(patched, "<string>com.apple.control-center.Camera</string>") != NULL);
	CHECK(strstr(patched, "<string>com.apple.control-center.Flashlight</string>") != NULL);
	CHECK(strstr(patched, "<string>com.apple.control-center.Camera</string>") <
	    strstr(patched, VAYU_CC_MODULE_ID));
	CHECK(strstr(patched, "<string>com.apple.control-center.Flashlight</string>") <
	    strstr(patched, VAYU_CC_MODULE_ID));
	CHECK(vayu_count_of(patched, VAYU_CC_MODULE_ID) == 1);
	CHECK(vayu_count_of(patched, "<key>module-identifiers</key>") == 1);

	/* no tile was duplicated */
	CHECK(vayu_count_of(patched, "com.apple.control-center.Camera") == 1);
	CHECK(vayu_count_of(patched, "com.apple.control-center.Flashlight") == 1);

	/* idempotent: the patched file is not patched again */
	CHECK(vayu_cc_module_config_patch(patched, info.length, again, sizeof(again), &second) ==
	    VAYU_CC_ALREADY_PRESENT);
	CHECK(strcmp(patched, again) == 0);
	CHECK(vayu_count_of(again, VAYU_CC_MODULE_ID) == 1);

	/* a file that already has the module (with whitespace around it): unchanged bytes */
	{
		char copy[4096];

		CHECK(vayu_cc_module_config_patch(plist_already_present,
		    strlen(plist_already_present), copy, sizeof(copy), &second) ==
		    VAYU_CC_ALREADY_PRESENT);
		CHECK(strcmp(copy, plist_already_present) == 0);
		CHECK(second.already_present);
	}
}

static void
test_cc_patch_missing_key(void)
{
	char patched[4096], again[4096];
	struct vayu_cc_patch_info info, second;

	CHECK(vayu_cc_module_config_patch(plist_without_key, strlen(plist_without_key), patched,
	    sizeof(patched), &info) == VAYU_CC_OK);
	CHECK(info.inserted);
	CHECK(info.inserted_key);		/* the key and the array had to be added */
	CHECK(!info.created);
	CHECK(vayu_count_of(patched, "<key>module-identifiers</key>") == 1);
	CHECK(vayu_count_of(patched, VAYU_CC_MODULE_ID) == 1);
	/* the unrelated key the file had is untouched */
	CHECK(strstr(patched, "<key>some-other-key</key>") != NULL);
	CHECK(strstr(patched, "<string>and its value</string>") != NULL);
	/* and the result is a patchable plist, i.e. still well formed */
	CHECK(vayu_cc_module_config_patch(patched, info.length, again, sizeof(again), &second) ==
	    VAYU_CC_ALREADY_PRESENT);
	CHECK(strcmp(patched, again) == 0);
}

static void
test_cc_patch_empty_array(void)
{
	char patched[4096];
	struct vayu_cc_patch_info info;

	CHECK(vayu_cc_module_config_patch(plist_empty_array, strlen(plist_empty_array), patched,
	    sizeof(patched), &info) == VAYU_CC_OK);
	CHECK(info.inserted);
	CHECK(!info.inserted_key);
	CHECK(strstr(patched, "<array/>") == NULL);
	CHECK(strstr(patched, "<array><string>") != NULL);
	CHECK(vayu_count_of(patched, VAYU_CC_MODULE_ID) == 1);

	/* the self-closing array is only replaced when it is the module-identifiers one */
	{
		static const char other_self_closing[] =
		    "<plist><dict><key>other</key><array/><key>x</key><string>y</string></dict>"
		    "</plist>";
		char out[1024];
		struct vayu_cc_patch_info again;

		CHECK(vayu_cc_module_config_patch(other_self_closing,
		    strlen(other_self_closing), out, sizeof(out), &again) == VAYU_CC_OK);
		CHECK(strstr(out, "<key>other</key><array/>") != NULL);
		CHECK(vayu_count_of(out, "<key>module-identifiers</key>") == 1);
	}
}

/*
 * The f33 review's bug: a nested dict whose own module-identifiers array follows a scalar element.
 * The root key the patcher adds carries one tab of indentation; the nested one two, so the position
 * of the module string is enough to say which array it went into.
 */
static void
test_cc_patch_nested_dict(void)
{
	char patched[4096];
	struct vayu_cc_patch_info info;
	const char *root_key, *module;

	CHECK(vayu_cc_module_config_patch(plist_nested, strlen(plist_nested), patched,
	    sizeof(patched), &info) == VAYU_CC_OK);
	CHECK(info.inserted);
	CHECK(info.inserted_key);		/* the root dict had no such key */
	CHECK(vayu_count_of(patched, VAYU_CC_MODULE_ID) == 1);
	/* the nested array keeps only the wifi tile */
	CHECK(vayu_count_of(patched, "com.apple.control-center.wifi") == 1);

	/* a newline and exactly one tab: the root key, never the nested (two-tab) one */
	root_key = strstr(patched, "\n\t<key>module-identifiers</key>");
	module = strstr(patched, VAYU_CC_MODULE_ID);
	CHECK(root_key != NULL);
	CHECK(module != NULL);
	if (root_key != NULL && module != NULL) {
		CHECK(module > root_key);	/* inserted under the root key, not the nested one */
	}
	/* the nested key is still there, untouched */
	CHECK(strstr(patched, "\t\t<key>module-identifiers</key>") != NULL);
}

static void
test_cc_errors(void)
{
	char buffer[512];
	struct vayu_cc_patch_info info;

	/* a binary plist is refused, and the caller's buffer is not written */
	{
		static const char binary[] = "bplist00\x01\x02\x03";

		memset(buffer, 0x5A, sizeof(buffer));
		CHECK(vayu_cc_module_config_patch(binary, sizeof(binary) - 1, buffer, sizeof(buffer),
		    &info) == VAYU_CC_ERR_MALFORMED);
		CHECK(buffer[0] == 0x5A);
	}

	/* XML without a root dict */
	memset(buffer, 0x5A, sizeof(buffer));
	CHECK(vayu_cc_module_config_patch(plist_no_dict, strlen(plist_no_dict), buffer,
	    sizeof(buffer), &info) == VAYU_CC_ERR_MALFORMED);

	/* a module-identifiers whose value is not an array */
	memset(buffer, 0x5A, sizeof(buffer));
	CHECK(vayu_cc_module_config_patch(plist_key_with_dict, strlen(plist_key_with_dict), buffer,
	    sizeof(buffer), &info) == VAYU_CC_ERR_MALFORMED);

	/* an unterminated tag, the classic truncated-write damage */
	{
		static const char truncated[] = "<plist><dict><key>a</key><string>b</stri";

		CHECK(vayu_cc_module_config_patch(truncated, strlen(truncated), buffer,
		    sizeof(buffer), &info) == VAYU_CC_ERR_MALFORMED);
	}

	/* NULL with a length, and overlapping buffers */
	CHECK(vayu_cc_module_config_patch(NULL, 5, buffer, sizeof(buffer), &info) ==
	    VAYU_CC_ERR_ARGUMENT);
	{
		char same[64];

		memcpy(same, plist_with_tiles, 63);
		CHECK(vayu_cc_module_config_patch(same, 63, same, sizeof(same), &info) ==
		    VAYU_CC_ERR_ARGUMENT);
	}

	/* a NULL info pointer is allowed: the answer is still in the return value */
	CHECK(vayu_cc_module_config_patch(plist_with_tiles, strlen(plist_with_tiles), buffer,
	    sizeof(buffer), NULL) == VAYU_CC_OK);

	/* a whitespace-only file is the same as no file: generate */
	{
		char generated[2048];
		struct vayu_cc_patch_info created;

		CHECK(vayu_cc_module_config_patch(" \n\t \n", 5, generated, sizeof(generated),
		    &created) == VAYU_CC_OK);
		CHECK(created.created);
		CHECK(created.inserted_key);
		CHECK(vayu_count_of(generated, VAYU_CC_MODULE_ID) == 1);
	}

	/* an empty file: generate too */
	{
		char generated[2048];
		struct vayu_cc_patch_info created;

		CHECK(vayu_cc_module_config_patch("", 0, generated, sizeof(generated), &created) ==
		    VAYU_CC_OK);
		CHECK(created.created);
	}
}

static void
test_cc_paths_and_identifiers(void)
{
	/* the identifiers iOS 16.5 through iOS 27 use, and the paths the seed writes */
	CHECK_STRING(VAYU_CC_CONTROL_CENTER_DIR, "/private/var/mobile/Library/ControlCenter");
	CHECK_STRING(VAYU_CC_MODULE_CONFIG_PATH,
	    "/private/var/mobile/Library/ControlCenter/ModuleConfiguration.plist");
	CHECK_STRING(VAYU_CC_MODULE_CONFIG_V2_PATH,
	    "/private/var/mobile/Library/ControlCenter/ModuleConfiguration_v2.plist");
	CHECK_STRING(VAYU_CC_DEFAULT_MODULE_ORDER_PATH,
	    "/private/var/mobile/Library/ControlCenter/DefaultModuleOrder~iphone.plist");
	CHECK_STRING(VAYU_CC_MODULE_KEY, "module-identifiers");
	CHECK_STRING(VAYU_CC_MODULE_ID, "com.apple.replaykit.controlcenter.screencapture");
	CHECK_STRING(VAYU_CC_MODULE_ID_ALT, "com.apple.ReplayKit.RPControlCenterModule");
	CHECK_STRING(VAYU_CC_MODULE_CLASS, "RPControlCenterModuleHQLR");
}

/* ---- the runner -------------------------------------------------------------------------------- */

struct vayu_test_case {
	const char *name;
	void (*run)(void);
};

static const struct vayu_test_case tests[] = {
	{ "bootargs: absent, =0 and unparsable leave the feature off", test_bootarg_default_off },
	{ "bootargs: spelling, case, last-wins, bad values, threads", test_bootarg_syntax },
	{ "bootargs: a ~3.9 KB iOS 27 line keeps the switch (f32's 1 KB cut does not)",
	    test_bootarg_long_buffer },
	{ "policy: Enable=false (explicit, never stripped), Require/RealTime stripped",
	    test_encoder_specification_matrix },
	{ "policy: the specification plan counts", test_encoder_specification_plan },
	{ "retry: -12912/-12908/-12902 -> hvc1 + software EncoderID, once",
	    test_retry_matrix },
	{ "policy: -12100 softening and the legacy 'avc1' predicate", test_soften_and_legacy_predicate },
	{ "policy: the OSStatus and FourCC constants", test_constant_values },
	{ "processes: replayd/videocodecd/mediaserverd/mediaplaybackd/ReplayKitAngel/SpringBoard",
	    test_target_processes },
	{ "cc: fresh ModuleConfiguration.plist generation", test_cc_generate },
	{ "cc: idempotence -- a patched file is never patched twice", test_cc_idempotent },
	{ "cc: insertion into an existing module-identifiers array", test_cc_patch_existing_array },
	{ "cc: a plist with no module-identifiers key", test_cc_patch_missing_key },
	{ "cc: an empty <array/> is filled in place", test_cc_patch_empty_array },
	{ "cc: a nested module-identifiers is not mistaken for the root one", test_cc_patch_nested_dict },
	{ "cc: binary, dict-valued and truncated input are refused untouched", test_cc_errors },
	{ "cc: the Control Center paths and identifiers", test_cc_paths_and_identifiers },
};

int
main(void)
{
	size_t i;
	int passed = 0, failed = 0;

	printf("test_f33_replay_cc: %zu case(s) over the f33 policy and the Control Center seed\n\n",
	    sizeof(tests) / sizeof(tests[0]));
	for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		memset(&run_state, 0, sizeof(run_state));
		run_state.test = tests[i].name;
		tests[i].run();
		if (run_state.failures == 0) {
			passed++;
			printf("PASS  %s (%d check%s)\n", tests[i].name, run_state.checks,
			    run_state.checks == 1 ? "" : "s");
		} else {
			failed++;
			printf("FAIL  %s: %d of %d check(s) failed, first at %s:%d: %s\n",
			    tests[i].name, run_state.failures, run_state.checks,
			    run_state.first_file != NULL ? run_state.first_file : "?",
			    run_state.first_line,
			    run_state.first_what != NULL ? run_state.first_what : "?");
		}
	}
	printf("\n%d passed, %d failed, %d case(s) total: %.0f%% PASS\n", passed, failed,
	    passed + failed,
	    passed + failed > 0 ? 100.0 * (double)passed / (double)(passed + failed) : 0.0);
	return failed == 0 ? 0 : 1;
}
