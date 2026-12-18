/*
 * test_f32_replay.c: the host half of the replayd encoder work.
 *
 * Everything the dylib decides before it touches an Apple framework lives in vayu_replay_policy.h,
 * and this is where those decisions are proved on a Linux box:
 *
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 -I out out/test_f32_replay.c -o /tmp/test_f32_replay
 *   /tmp/test_f32_replay
 *
 * The boot-arg tests are not only about the grammar. The first libraries of this project read
 * kern.bootargs into `char arguments[1024]`, and iOS 27's is ~3.9 KB: a switch near the end of that
 * string was simply not there. The long-string cases below put the switch past the 4 KB mark and
 * check that a buffer of VAYU_REPLAY_BOOTARGS_MAX (8192) still sees it.
 */
#include <stdio.h>
#include <string.h>

#include "vayu_replay_policy.h"

static int checks;
static int failures;

static void
check(int ok, const char *what, int line)
{
	checks++;
	if (!ok) {
		failures++;
		printf("FAIL line %d: %s\n", line, what);
	}
}

static void
check_long(long got, long want, const char *what, int line)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL line %d: %s == %ld, want %ld\n", line, what, got, want);
	}
}

#define CHECK(expr)		check((expr) ? 1 : 0, #expr, __LINE__)
#define CHECK_LONG(expr, want)	check_long((long)(expr), (long)(want), #expr, __LINE__)

/* one string, appended with bounds, so that a test can say exactly how long a boot-arg line is */
static size_t
append_text(char *buffer, size_t capacity, size_t at, const char *text)
{
	size_t length = strlen(text);

	if (at >= capacity - 1) {
		return capacity - 1;
	}
	if (length > capacity - 1 - at) {
		length = capacity - 1 - at;
	}
	memcpy(buffer + at, text, length);
	buffer[at + length] = '\0';
	return at + length;
}

static size_t
append_unit(char *buffer, size_t capacity, size_t at, const char *unit, size_t times)
{
	size_t i;

	for (i = 0; i < times; i++) {
		at = append_text(buffer, capacity, at, unit);
	}
	return at;
}

/* ---- defaults, and the switch being off --------------------------------------------------------- */

static void
test_defaults(void)
{
	struct vayu_replay_cfg cfg;

	/* a NULL line is a call the dylib can make before it knows anything */
	CHECK(!vayu_replay_cfg_parse(NULL, &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK_LONG(cfg.hevc_fallback, 0);
	CHECK_LONG(cfg.threads, VAYU_REPLAY_THREADS_DEFAULT);
	CHECK_LONG(cfg.threads, 6);
	CHECK_LONG(cfg.enc_given, 0);
	CHECK_LONG(cfg.hevc_fallback_given, 0);
	CHECK_LONG(cfg.threads_given, 0);

	CHECK(!vayu_replay_cfg_parse("", &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK_LONG(cfg.threads, 6);

	/* somebody else's arguments are not ours, and there is nothing to count */
	CHECK(!vayu_replay_cfg_parse("kext=1 -v debug=0x144 serial=3 amfi_get_out_of_my_way=1", &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK_LONG(cfg.hevc_fallback, 0);
	CHECK_LONG(cfg.threads, 6);
	CHECK_LONG(cfg.unknown, 0);
	CHECK_LONG(cfg.bad_values, 0);

	/* a NULL config is refused rather than written through */
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc=1", NULL));
}

static void
test_master_switch(void)
{
	struct vayu_replay_cfg cfg;

	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1", &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK_LONG(cfg.enc_given, 1);
	CHECK_LONG(cfg.hevc_fallback, 1);		/* the fallback's default, only under enc */
	CHECK_LONG(cfg.hevc_fallback_given, 0);
	CHECK_LONG(cfg.threads, 6);

	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=0", &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK_LONG(cfg.enc_given, 1);
	CHECK_LONG(cfg.hevc_fallback, 0);		/* off, whatever the fallback's default is */

	/* the fallback cannot be armed on its own */
	CHECK(vayu_replay_cfg_parse("vayu_replay_hevc_fallback=1", &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK_LONG(cfg.hevc_fallback, 0);
	CHECK_LONG(cfg.hevc_fallback_given, 1);

	/* and the last occurrence of a key wins, in either order */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=0 vayu_replay_enc=1", &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_enc=0", &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK_LONG(cfg.hevc_fallback, 0);

	/* the two switches are independent of the order they are written in */
	CHECK(vayu_replay_cfg_parse("vayu_replay_hevc_fallback=0 vayu_replay_enc=1", &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK_LONG(cfg.hevc_fallback, 0);
	CHECK(vayu_replay_cfg_parse("vayu_replay_hevc_fallback=1 vayu_replay_enc=1", &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK_LONG(cfg.hevc_fallback, 1);
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_hevc_fallback=0", &cfg));
	CHECK_LONG(cfg.hevc_fallback, 0);

	/* parsing again starts from the defaults: nothing leaks from the line before */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_threads=7", &cfg));
	CHECK(!vayu_replay_cfg_parse("", &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK_LONG(cfg.threads, 6);
	CHECK_LONG(cfg.threads_given, 0);

	/* keys are matched ASCII case-insensitively, the way CFString comparisons are not, but the
	 * boot-arg is spelled once and a typo in case should not silently disable the feature */
	CHECK(vayu_replay_cfg_parse("VAYU_REPLAY_ENC=1", &cfg));
	CHECK_LONG(cfg.enc, 1);
}

static void
test_threads(void)
{
	struct vayu_replay_cfg cfg;

	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_threads=3", &cfg));
	CHECK_LONG(cfg.threads, 3);
	CHECK_LONG(cfg.threads_given, 1);

	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=1", &cfg));
	CHECK_LONG(cfg.threads, 1);
	CHECK_LONG(cfg.enc, 0);			/* the thread count does not switch anything on */

	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=7", &cfg));
	CHECK_LONG(cfg.threads, 7);

	/* clamped, not refused: 0 and 8+ are what a hand-written line gets wrong */
	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=0", &cfg));
	CHECK_LONG(cfg.threads, VAYU_REPLAY_THREADS_MIN);
	CHECK_LONG(cfg.threads, 1);
	CHECK_LONG(cfg.bad_values, 0);
	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=8", &cfg));
	CHECK_LONG(cfg.threads, VAYU_REPLAY_THREADS_MAX);
	CHECK_LONG(cfg.threads, 7);
	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=99", &cfg));
	CHECK_LONG(cfg.threads, 7);
	CHECK(vayu_replay_cfg_parse("vayu_replay_threads=100000", &cfg));
	CHECK_LONG(cfg.threads, 7);

	/* not a number, not a value: the default stands and the line is counted as bad */
	CHECK(!vayu_replay_cfg_parse("vayu_replay_threads=abc", &cfg));
	CHECK_LONG(cfg.threads, 6);
	CHECK_LONG(cfg.bad_values, 1);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_threads=", &cfg));
	CHECK_LONG(cfg.threads, 6);
	CHECK_LONG(cfg.bad_values, 1);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_threads=-1", &cfg));
	CHECK_LONG(cfg.threads, 6);
	CHECK_LONG(cfg.bad_values, 1);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_threads=+2", &cfg));
	CHECK_LONG(cfg.bad_values, 1);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_threads=3x", &cfg));
	CHECK_LONG(cfg.bad_values, 1);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_threads=9999999", &cfg));	/* seven digits */
	CHECK_LONG(cfg.threads, 6);
	CHECK_LONG(cfg.bad_values, 1);

	/* clamp_threads() on its own, both ends */
	CHECK_LONG(vayu_replay_clamp_threads(-5), 1);
	CHECK_LONG(vayu_replay_clamp_threads(0), 1);
	CHECK_LONG(vayu_replay_clamp_threads(4), 4);
	CHECK_LONG(vayu_replay_clamp_threads(7), 7);
	CHECK_LONG(vayu_replay_clamp_threads(8), 7);
}

static void
test_grammar(void)
{
	struct vayu_replay_cfg cfg;

	/* the boot-arg mangled the way a kernel line really is: tabs, newlines, padding */
	CHECK(vayu_replay_cfg_parse(" \t\n vayu_replay_enc=1     vayu_replay_threads=4 \r\n", &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK_LONG(cfg.threads, 4);

	/* a leading '-' is how the kernel's own arguments are spelled */
	CHECK(vayu_replay_cfg_parse("-vayu_replay_enc=1", &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK(!vayu_replay_cfg_parse("--vayu_replay_enc=1", &cfg));	/* only one is stripped */
	CHECK_LONG(cfg.enc, 0);

	/* a key must match whole: these are not the switch */
	CHECK(!vayu_replay_cfg_parse("xvayu_replay_enc=1", &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc2=1", &cfg));
	CHECK_LONG(cfg.enc, 0);
	CHECK_LONG(cfg.unknown, 1);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_encoder=1", &cfg));
	CHECK_LONG(cfg.unknown, 1);

	/* no '=', no value, a value that is not 0 or 1, a value with a trailing digit */
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc", &cfg));
	CHECK_LONG(cfg.bad_values, 1);
	CHECK_LONG(cfg.enc, 0);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc=", &cfg));
	CHECK_LONG(cfg.bad_values, 1);
	CHECK_LONG(cfg.enc, 0);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc=2", &cfg));
	CHECK_LONG(cfg.bad_values, 1);
	CHECK_LONG(cfg.enc, 0);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc=10", &cfg));
	CHECK_LONG(cfg.bad_values, 1);
	CHECK_LONG(cfg.enc, 0);
	CHECK(!vayu_replay_cfg_parse("vayu_replay_enc=true", &cfg));
	CHECK_LONG(cfg.bad_values, 1);
	CHECK_LONG(cfg.enc, 0);

	/* unknown keys of our own namespace are counted, and nothing else is */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_magic=1 vayu_replay_foo=2", &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK_LONG(cfg.unknown, 2);
	CHECK_LONG(cfg.bad_values, 0);
}

/*
 * The long lines. A boot-arg parser that stops at 1024 (or at 4096) bytes answers "off" on iOS 27
 * where the switch is really there; these cases are the reason the buffer is 8192.
 */
static void
test_long_bootargs(void)
{
	char bootargs[VAYU_REPLAY_BOOTARGS_MAX];
	struct vayu_replay_cfg cfg;
	size_t at, length;

	/* 800 * 7 = 5600 bytes of other people's arguments, then ours */
	bootargs[0] = '\0';
	at = append_unit(bootargs, sizeof(bootargs), 0, "kext=1 ", 800);
	at = append_text(bootargs, sizeof(bootargs), at, "vayu_replay_enc=1 vayu_replay_threads=5");
	CHECK(at > 4096);
	CHECK(strlen(bootargs) > 4096);
	CHECK(vayu_replay_cfg_parse(bootargs, &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK_LONG(cfg.threads, 5);
	CHECK_LONG(cfg.hevc_fallback, 1);

	/* a token that starts before the 4 KB mark and ends after it */
	memset(bootargs, ' ', sizeof(bootargs));
	bootargs[sizeof(bootargs) - 1] = '\0';
	memcpy(bootargs + 4088, "vayu_replay_enc=1", 17);
	bootargs[4088 + 17] = ' ';
	CHECK_LONG(strlen(bootargs), VAYU_REPLAY_BOOTARGS_MAX - 1);
	CHECK(vayu_replay_cfg_parse(bootargs, &cfg));
	CHECK_LONG(cfg.enc, 1);

	/* the switch as the very last thing in a full 8191-byte line, with no trailing space */
	length = sizeof(bootargs) - 1;
	memset(bootargs, ' ', length);
	bootargs[length] = '\0';
	memcpy(bootargs + length - 17, "vayu_replay_enc=1", 17);
	CHECK_LONG(strlen(bootargs), length);
	CHECK(vayu_replay_cfg_parse(bootargs, &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK_LONG(cfg.hevc_fallback, 1);

	/* and a full line with nothing of ours is still off */
	memset(bootargs, ' ', length);
	bootargs[length] = '\0';
	CHECK(!vayu_replay_cfg_parse(bootargs, &cfg));
	CHECK_LONG(cfg.enc, 0);

	/* a realistic iOS 27 line: ~3.9 KB of kernel and boot switches, ours in the middle */
	bootargs[0] = '\0';
	at = append_text(bootargs, sizeof(bootargs), 0,
	    "iogpu.wired_limit_mb=3072 keepsyms=1 debug=0x144 amfi_get_out_of_my_way=1 "
	    "t6050pmu=1 apple_dcp.enable=1 wdt=0 panic_on_userspace_watchdog_timeout=1 ");
	at = append_unit(bootargs, sizeof(bootargs), at, "serial=3 ", 440);	/* 3960 bytes */
	at = append_text(bootargs, sizeof(bootargs), at,
	    "vayu_replay_enc=1 vayu_replay_threads=7 vayu_replay_hevc_fallback=1 csr-active-config=0");
	CHECK(at > 3900);
	CHECK(vayu_replay_cfg_parse(bootargs, &cfg));
	CHECK_LONG(cfg.enc, 1);
	CHECK_LONG(cfg.threads, 7);
	CHECK_LONG(cfg.hevc_fallback, 1);
	CHECK_LONG(cfg.bad_values, 0);
	CHECK_LONG(cfg.unknown, 0);
}

/* ---- the hardware-only property list ------------------------------------------------------------ */

static void
test_hw_only_props(void)
{
	static const char *const hardware_only[] = {
		"RequireHardwareAcceleratedVideoEncoder",
		"EnableHardwareAcceleratedVideoEncoder",
		"UsingHardwareAcceleratedVideoEncoder",
		"RealTime",
		"ProfileLevel",
		"MaxFrameDelayCount",
		"AverageNonDroppableFrameRate",
	};
	static const char *const not_hardware_only[] = {
		"AverageBitRate",
		"ExpectedFrameRate",
		"MaxKeyFrameInterval",
		"MaxKeyFrameIntervalDuration",
		"Quality",
		"AllowFrameReordering",
		"EnableLowLatencyRateControl",
		"EnableMultiPassEncoding",
		"HDRMetadataInsertionMode",
		"ColorPrimaries",
		"TransferFunction",
		"YCbCrMatrix",
		"",
		" RequireHardwareAcceleratedVideoEncoder",
		"RequireHardwareAcceleratedVideoEncoder ",
		"RequireHardwareAcceleratedVideoEncoder2",
		"RequireHardwareAcceleration",
	};
	size_t i;

	for (i = 0; i < sizeof(hardware_only) / sizeof(hardware_only[0]); i++) {
		CHECK(vayu_replay_is_hw_only_prop(hardware_only[i]));
	}
	for (i = 0; i < sizeof(not_hardware_only) / sizeof(not_hardware_only[0]); i++) {
		CHECK(!vayu_replay_is_hw_only_prop(not_hardware_only[i]));
	}
	CHECK(!vayu_replay_is_hw_only_prop(NULL));
	/* spelling is not the thing being asked about; VideoToolbox's own keys are exact */
	CHECK(vayu_replay_is_hw_only_prop("realtime"));
	CHECK(vayu_replay_is_hw_only_prop("PROFILELEVEL"));
	CHECK(vayu_replay_is_hw_only_prop("requiReHardwareAcceleratedVideoEncoder"));
}

/* ---- what may be softened, and what must never be ----------------------------------------------- */

static void
test_softening(void)
{
	/* -12100 on a software session: the one that may be reported as success */
	CHECK(vayu_replay_should_soften_status(VAYU_REPLAY_ERR_PROPERTY_NOT_SUPPORTED, 1));
	CHECK(vayu_replay_should_soften_status(-12100, 1));
	/* the same status on a hardware session is a real answer */
	CHECK(!vayu_replay_should_soften_status(-12100, 0));
	/* any nonzero session flag is "software" */
	CHECK(vayu_replay_should_soften_status(-12100, 2));

	/* never: no encoder, the service refusing, a bad parameter, a dead session, no memory, a
	 * malfunctioning encoder, and every success code */
	CHECK(!vayu_replay_should_soften_status(VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER, 1));
	CHECK(!vayu_replay_should_soften_status(-12908, 1));
	CHECK(!vayu_replay_should_soften_status(VAYU_REPLAY_ERR_ENCODER_UNAVAILABLE, 1));
	CHECK(!vayu_replay_should_soften_status(-12902, 1));
	CHECK(!vayu_replay_should_soften_status(-12101, 1));
	CHECK(!vayu_replay_should_soften_status(VAYU_REPLAY_ERR_PARAMETER, 1));
	CHECK(!vayu_replay_should_soften_status(VAYU_REPLAY_ERR_INVALID_SESSION, 1));
	CHECK(!vayu_replay_should_soften_status(VAYU_REPLAY_ERR_ALLOCATION_FAILED, 1));
	CHECK(!vayu_replay_should_soften_status(-12104, 1));
	CHECK(!vayu_replay_should_soften_status(VAYU_REPLAY_ERR_ENCODER_MALFUNCTION, 1));
	CHECK(!vayu_replay_should_soften_status(0, 1));
	CHECK(!vayu_replay_should_soften_status(1, 1));
	CHECK(!vayu_replay_should_soften_status(-1, 1));
}

/* ---- H.264 that cannot be had, HEVC that can ---------------------------------------------------- */

static void
test_codec_fallback(void)
{
	struct vayu_replay_cfg cfg;

	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1", &cfg));
	CHECK(vayu_replay_should_fallback_codec(-12908, 1, &cfg));
	CHECK(vayu_replay_should_fallback_codec(VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER, 1, &cfg));
	CHECK(vayu_replay_should_fallback_codec(-12100, 1, &cfg));
	CHECK(vayu_replay_should_fallback_codec(-12902, 1, &cfg));
	/* a failed H.264 encode for any other reason is reported as it is */
	CHECK(!vayu_replay_should_fallback_codec(-12909, 1, &cfg));
	CHECK(!vayu_replay_should_fallback_codec(-12104, 1, &cfg));
	CHECK(!vayu_replay_should_fallback_codec(0, 1, &cfg));
	/* an HEVC request is not redirected anywhere */
	CHECK(!vayu_replay_should_fallback_codec(-12908, 0, &cfg));

	/* the fallback switch, and the master switch, both have to be on */
	CHECK(vayu_replay_cfg_parse("vayu_replay_enc=1 vayu_replay_hevc_fallback=0", &cfg));
	CHECK(!vayu_replay_should_fallback_codec(-12908, 1, &cfg));
	CHECK(vayu_replay_cfg_parse("vayu_replay_hevc_fallback=1", &cfg));
	CHECK(!vayu_replay_should_fallback_codec(-12908, 1, &cfg));
	CHECK(!vayu_replay_should_fallback_codec(-12908, 1, NULL));
}

/* ---- which processes the library belongs in ----------------------------------------------------- */

static void
test_processes(void)
{
	static const char *const targets[] = {
		"replayd",
		"mediaserverd",
		"cameracaptured",
		"vayu_screenrec",
		"SpringBoard",
		"VTDecoderXPCService",
		"VTEncoderXPCService",
	};
	static const char *const strangers[] = {
		"init",
		"launchd",
		"notreplayd",
		"replayd2",
		"replay",
		"REPLAYD",
		"Springboar",
		"replayd ",
		" replayd",
		"",
		"/",
		"/usr/libexec/replayd/",
	};
	size_t i;

	for (i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
		CHECK(vayu_replay_target_process(targets[i], 0));
	}
	for (i = 0; i < sizeof(strangers) / sizeof(strangers[0]); i++) {
		CHECK(!vayu_replay_target_process(strangers[i], 0));
	}
	CHECK(!vayu_replay_target_process(NULL, 0));
	CHECK(!vayu_replay_target_process(NULL, 1));

	/* a path is accepted: the base name is the process name */
	CHECK(vayu_replay_target_process("/usr/libexec/replayd", 0));
	CHECK(vayu_replay_target_process("/usr/sbin/mediaserverd", 0));
	CHECK(vayu_replay_target_process("/private/var/tmp/vayu_screenrec", 0));

	/* the debugging escape hatch admits a stranger, but still not nothing */
	CHECK(vayu_replay_target_process("init", 1));
	CHECK(vayu_replay_target_process("replayd", 1));
	CHECK(!vayu_replay_target_process("", 1));
}

int
main(void)
{
	printf("test_f32_replay: vayu_replay_policy.h (%d-byte boot-arg buffer)\n", VAYU_REPLAY_BOOTARGS_MAX);

	test_defaults();
	test_master_switch();
	test_threads();
	test_grammar();
	test_long_bootargs();
	test_hw_only_props();
	test_softening();
	test_codec_fallback();
	test_processes();

	printf("test_f32_replay: %d checks, %d failed\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
