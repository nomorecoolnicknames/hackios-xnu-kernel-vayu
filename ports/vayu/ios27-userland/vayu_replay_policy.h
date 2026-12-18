/*
 * vayu_replay_policy.h: what libhakios-replay.dylib is allowed to do, decided in pure C11 so that
 * the host can test every rule (test_f33_replay_cc.c) without an Apple framework in sight.
 *
 * Round f33: the iOS 27 `VTCompressionSessionCreate` failure (`-12912`, kVTVideoEncoderMalfunctionErr)
 * taught us that *removing* EnableHardwareAcceleratedVideoEncoder was the wrong answer.  With the
 * key absent, iOS 27 VideoToolbox defaults to trying a hardware AppleH16/AVE encoder that does not
 * exist on SM8150 and fails with -12912.  The policy is therefore:
 *
 *   - EnableHardwareAcceleratedVideoEncoder is ALWAYS present and explicitly kCFBooleanFalse.
 *     It is never stripped from the encoder specification.
 *   - RequireHardwareAcceleratedVideoEncoder is stripped from the first attempt (its default is
 *     false; a caller passing true must not veto the software encoder).  A retry forces both
 *     EnableHardwareAcceleratedVideoEncoder and RequireHardwareAcceleratedVideoEncoder to false.
 *   - Other hardware-only tuning keys (RealTime, ProfileLevel, MaxFrameDelayCount,
 *     AverageNonDroppableFrameRate, UsingHardwareAcceleratedVideoEncoder) are removed: a software
 *     encoder cannot answer them.
 *   - If a session creation still fails with -12912 / -12908 / -12902:
 *       * 'hvc1': retry 'hvc1' with the captured software EncoderID and both hardware flags false;
 *       * 'avc1' (only when vayu_replay_hevc_fallback is armed): retry as 'hvc1' with the captured
 *         software EncoderID and both hardware flags false.
 *     The software EncoderID is the ID VideoToolbox actually lists for our dynamically registered
 *     VCPHEVC encoder (for example "anon-5" on iOS 27, or
 *     "com.apple.videotoolbox.videoencoder.hevc.vcp"); if capture failed, the registered ID string
 *     is used as the fallback.
 *
 * Everything here is OFF unless the boot-arg says otherwise, and the boot-arg lives in a buffer of
 * VAYU_REPLAY_BOOTARGS_MAX bytes: iOS 27's kern.bootargs is already ~3.9 KB, so the old 1024-byte
 * buffer of the earlier libraries would silently truncate the switch away.  `char args[8192]` is the
 * only size that is right for both iOS 16.5 and iOS 27.
 *
 * The header is header-only (static inline, like vayu_mg27_prologue.h) because two very different
 * programs compile it: the dylib that runs on the phone and this host test.
 */
#ifndef VAYU_REPLAY_POLICY_H
#define VAYU_REPLAY_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* iOS 27 kern.bootargs is ~3.9 KB. 1024 truncates it (the old mistake); 8192 holds it whole. */
#define VAYU_REPLAY_BOOTARGS_MAX	8192

#define VAYU_REPLAY_THREADS_DEFAULT	6
#define VAYU_REPLAY_THREADS_MIN		1
#define VAYU_REPLAY_THREADS_MAX		7	/* com.apple.VideoProcessing max-threads, as shipped */

/* The OSStatus values the policy reasons about (VideoToolbox's, by number: no framework here). */
#define VAYU_REPLAY_ERR_PROPERTY_NOT_SUPPORTED	(-12100)	/* kVTPropertyNotSupportedErr */
#define VAYU_REPLAY_ERR_PARAMETER		(-12102)	/* kVTParameterErr */
#define VAYU_REPLAY_ERR_INVALID_SESSION		(-12103)	/* kVTInvalidSessionErr */
#define VAYU_REPLAY_ERR_ALLOCATION_FAILED	(-12104)	/* kVTAllocationFailedErr */
#define VAYU_REPLAY_ERR_ENCODER_UNAVAILABLE	(-12902)	/* a create the service refuses */
#define VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER	(-12908)	/* kVTCouldNotFindVideoEncoderErr */
#define VAYU_REPLAY_ERR_ENCODER_MALFUNCTION	(-12912)	/* kVTVideoEncoderMalfunctionErr */

/* Codec FourCCs and the software encoder identity (used when VTCopyVideoEncoderList capture is not
 * available).  The actual listed EncoderID is captured at registration time by the dylib. */
#define VAYU_REPLAY_FOURCC(a, b, c, d) \
	(((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
	 ((uint32_t)(uint8_t)(c) << 8) | (uint32_t)(uint8_t)(d))
#define VAYU_REPLAY_CODEC_HEVC		VAYU_REPLAY_FOURCC('h', 'v', 'c', '1')
#define VAYU_REPLAY_CODEC_H264		VAYU_REPLAY_FOURCC('a', 'v', 'c', '1')
#define VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID	"com.apple.videotoolbox.videoencoder.hevc.vcp"

/*
 * The whole state of the feature. `enc` is the master switch and the only default that matters:
 * with it at 0 the dylib does nothing at all -- no preference, no dlopen, no patch, no log line.
 *
 * `hevc_fallback` is the *effective* value: the boot-arg may say 1, but it is 0 while `enc` is 0,
 * so that turning the feature off cannot leave a fallback armed. `*_given` records whether the
 * argument was actually on the command line (for the log), and `unknown`/`bad_values` count the
 * vayu_replay_* tokens that were not understood, so the dylib can say so instead of silently
 * ignoring a typo.
 */
struct vayu_replay_cfg {
	int enc;			/* vayu_replay_enc: 0 (default) does nothing at all */
	int hevc_fallback;		/* vayu_replay_hevc_fallback: effective, 1 only when enc is 1 */
	int threads;			/* vayu_replay_threads: 1..7, default 6 */
	int enc_given;
	int hevc_fallback_given;
	int threads_given;
	int unknown;			/* vayu_replay_* tokens this parser does not know */
	int bad_values;			/* vayu_replay_* tokens whose value did not parse */
};

/* ---- ASCII, so that no locale and no libc extension is involved -------------------------------- */

static inline bool
vayu_replay_isspace(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static inline char
vayu_replay_tolower(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* strcmp() over a counted slice, ASCII case-insensitively: 0 when equal */
static inline int
vayu_replay_casecmp_n(const char *a, size_t a_len, const char *b, size_t b_len)
{
	size_t i;

	if (a_len != b_len) {
		return a_len < b_len ? -1 : 1;
	}
	for (i = 0; i < a_len; i++) {
		char x = vayu_replay_tolower(a[i]), y = vayu_replay_tolower(b[i]);

		if (x != y) {
			return x < y ? -1 : 1;
		}
	}
	return 0;
}

static inline int
vayu_replay_casecmp(const char *a, const char *b)
{
	return vayu_replay_casecmp_n(a, strlen(a), b, strlen(b));
}

/* unsigned decimal only: "0".."999999"; false for "", "+1", "-1", "1x", and for anything longer
 * than six digits (which is how the multiply below cannot overflow) */
static inline bool
vayu_replay_parse_uint(const char *text, size_t length, int *out)
{
	int value = 0;
	size_t i;

	if (text == NULL || out == NULL || length == 0 || length > 6) {
		return false;
	}
	for (i = 0; i < length; i++) {
		if (text[i] < '0' || text[i] > '9') {
			return false;
		}
		value = value * 10 + (text[i] - '0');
	}
	*out = value;
	return true;
}

static inline int
vayu_replay_clamp_threads(int threads)
{
	if (threads < VAYU_REPLAY_THREADS_MIN) {
		return VAYU_REPLAY_THREADS_MIN;
	}
	if (threads > VAYU_REPLAY_THREADS_MAX) {
		return VAYU_REPLAY_THREADS_MAX;
	}
	return threads;
}

/*
 * kern.bootargs, token by token. Everything is reset to the defaults first, so a NULL or an empty
 * string is a perfectly good call that leaves the feature off -- the dylib can call this before it
 * knows anything. True when at least one vayu_replay_* argument was understood *and usable*: a known
 * key with a value that parses. A known key with a bad value keeps its default, is counted in
 * bad_values, and does not by itself make the call true (that is how `vayu_replay_enc=2` differs
 * from `vayu_replay_enc=0`, and the dylib reports the count).
 *
 * Tokens are separated by white space (sysctl's buffer ends with a newline); a leading '-' is
 * tolerated because that is how the kernel's own arguments are spelled; the last occurrence of a
 * key wins. A key must match whole: `vayu_replay_enc2=1`, `xvayu_replay_enc=1` and `vayu_replay_enc`
 * are not the switch, they are counted as unknown (or bad) and change nothing.
 */
static inline bool
vayu_replay_cfg_parse(const char *bootargs, struct vayu_replay_cfg *cfg)
{
	static const char prefix[] = "vayu_replay_";
	int fallback = 1;		/* vayu_replay_hevc_fallback's default, before `enc` gates it */
	bool seen = false;
	const char *p;

	if (cfg == NULL) {
		return false;
	}
	cfg->enc = 0;
	cfg->hevc_fallback = 0;
	cfg->threads = VAYU_REPLAY_THREADS_DEFAULT;
	cfg->enc_given = 0;
	cfg->hevc_fallback_given = 0;
	cfg->threads_given = 0;
	cfg->unknown = 0;
	cfg->bad_values = 0;
	if (bootargs == NULL) {
		return false;
	}
	p = bootargs;
	while (*p != '\0') {
		const char *token, *end, *equals, *key, *value;
		size_t key_length, value_length;

		while (*p != '\0' && vayu_replay_isspace(*p)) {
			p++;
		}
		token = p;
		while (*p != '\0' && !vayu_replay_isspace(*p)) {
			p++;
		}
		end = p;
		if (end == token) {
			continue;
		}
		if (*token == '-') {			/* -vayu_replay_enc=1, the kernel's spelling */
			token++;
		}
		if ((size_t)(end - token) <= sizeof(prefix) - 1 ||
		    vayu_replay_casecmp_n(token, sizeof(prefix) - 1, prefix, sizeof(prefix) - 1) != 0) {
			continue;			/* not ours: kext=1, -v, ... */
		}
		key = token + (sizeof(prefix) - 1);
		equals = (const char *)memchr(key, '=', (size_t)(end - key));
		if (equals == NULL) {
			cfg->bad_values++;		/* vayu_replay_enc with no value */
			continue;
		}
		key_length = (size_t)(equals - key);
		value = equals + 1;
		value_length = (size_t)(end - value);
		if (vayu_replay_casecmp_n(key, key_length, "enc", 3) == 0) {
			if (value_length == 1 && (value[0] == '0' || value[0] == '1')) {
				cfg->enc = value[0] - '0';
				cfg->enc_given = 1;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_replay_casecmp_n(key, key_length, "hevc_fallback",
		    sizeof("hevc_fallback") - 1) == 0) {
			if (value_length == 1 && (value[0] == '0' || value[0] == '1')) {
				fallback = value[0] - '0';
				cfg->hevc_fallback_given = 1;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_replay_casecmp_n(key, key_length, "threads",
		    sizeof("threads") - 1) == 0) {
			int threads;

			if (vayu_replay_parse_uint(value, value_length, &threads)) {
				cfg->threads = vayu_replay_clamp_threads(threads);
				cfg->threads_given = 1;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else {
			cfg->unknown++;
		}
	}
	/* the fallback is armed only under the master switch, whatever order the two were given in */
	cfg->hevc_fallback = cfg->enc != 0 ? fallback : 0;
	return seen;
}

/*
 * Whether a VideoToolbox property is one of the hardware-only keys: the ones a software encoder
 * answers -12100 for although nothing about the stream needs them. The list includes the two
 * encoder-selection flags as well as the hardware-only tuning keys; the *action* for each key is
 * decided separately below (Enable is forced false, Require is stripped, the rest are stripped).
 * The list deliberately excludes everything that changes what the output *is* (bitrate, expected
 * frame rate, keyframe interval, quality, frame reordering, colour): dropping one of those would
 * change the recording, while dropping RealTime or ProfileLevel only drops a hint.
 *
 * Compared ASCII case-insensitively so that a caller spelling a key in a different case still gets
 * the same answer; VideoToolbox's own keys are exact.
 */
static inline bool
vayu_replay_is_hw_only_prop(const char *prop_key)
{
	static const char *const hardware_only[] = {
		"RequireHardwareAcceleratedVideoEncoder",
		"EnableHardwareAcceleratedVideoEncoder",
		"UsingHardwareAcceleratedVideoEncoder",		/* the read-only query of the same name */
		"RealTime",
		"ProfileLevel",
		"MaxFrameDelayCount",
		"AverageNonDroppableFrameRate",
	};
	size_t i;

	if (prop_key == NULL || prop_key[0] == '\0') {
		return false;
	}
	for (i = 0; i < sizeof(hardware_only) / sizeof(hardware_only[0]); i++) {
		if (vayu_replay_casecmp(prop_key, hardware_only[i]) == 0) {
			return true;
		}
	}
	return false;
}

/* ---- encoder-specification rewrite policy (f33) ------------------------------------------------ */

/*
 * What the session-create hook must do with one key of the caller's encoder specification:
 *
 *   KEEP       leave the key and its value exactly as the caller supplied it.
 *   SET_FALSE  explicitly set the key to kCFBooleanFalse (inserting it if it was absent).
 *              EnableHardwareAcceleratedVideoEncoder MUST be treated this way and MUST NOT be
 *              removed: with the key absent iOS 27 VideoToolbox attempts the non-existent hardware
 *              encoder and returns -12912.
 *   REMOVE     strip the key from the copy passed to VTCompressionSessionCreate.
 *              RequireHardwareAcceleratedVideoEncoder is stripped on the first attempt; the retry
 *              plan explicitly sets both Enable and Require to false.
 */
enum vayu_replay_spec_action {
	VAYU_REPLAY_SPEC_KEEP = 0,
	VAYU_REPLAY_SPEC_SET_FALSE = 1,
	VAYU_REPLAY_SPEC_REMOVE = 2
};

static inline enum vayu_replay_spec_action
vayu_replay_spec_action_for_key(const char *key)
{
	if (key == NULL || key[0] == '\0') {
		return VAYU_REPLAY_SPEC_KEEP;
	}
	if (vayu_replay_casecmp(key, "EnableHardwareAcceleratedVideoEncoder") == 0) {
		return VAYU_REPLAY_SPEC_SET_FALSE;	/* explicit false, never removed */
	}
	if (vayu_replay_casecmp(key, "RequireHardwareAcceleratedVideoEncoder") == 0) {
		return VAYU_REPLAY_SPEC_REMOVE;		/* default is false; retry sets it false */
	}
	if (vayu_replay_is_hw_only_prop(key)) {
		return VAYU_REPLAY_SPEC_REMOVE;
	}
	return VAYU_REPLAY_SPEC_KEEP;
}

/* A host-testable plan for a list of specification keys. set_enable_false is always 1: even an
 * absent EnableHardwareAcceleratedVideoEncoder must be inserted as kCFBooleanFalse. */
struct vayu_replay_spec_plan {
	int set_enable_false;	/* always 1; the hook inserts/sets the key to kCFBooleanFalse */
	int remove_count;	/* keys with action REMOVE (including RequireHardware... if present) */
	int keep_count;		/* keys left untouched */
};

static inline void
vayu_replay_spec_plan_keys(const char *const *keys, size_t key_count,
    struct vayu_replay_spec_plan *plan)
{
	size_t i;

	if (plan == NULL) {
		return;
	}
	plan->set_enable_false = 1;
	plan->remove_count = 0;
	plan->keep_count = 0;
	if (keys == NULL) {
		return;
	}
	for (i = 0; i < key_count; i++) {
		switch (vayu_replay_spec_action_for_key(keys[i])) {
		case VAYU_REPLAY_SPEC_SET_FALSE:
			plan->set_enable_false = 1;
			break;
		case VAYU_REPLAY_SPEC_REMOVE:
			plan->remove_count++;
			break;
		case VAYU_REPLAY_SPEC_KEEP:
		default:
			plan->keep_count++;
			break;
		}
	}
}

/* ---- retry policy (f33) ------------------------------------------------------------------------ */

/*
 * The retry action after a failed first VTCompressionSessionCreate:
 *
 *   NONE                         do not retry (success, unsupported status, other codec, already
 *                                retried, or the master switch is off)
 *   SAME_CODEC_WITH_SOFTWARE_ID  'hvc1' failed with -12912/-12908/-12902: try 'hvc1' again with
 *                                EncoderID = captured software encoder and both hardware flags
 *                                explicitly false.
 *   HEVC_WITH_SOFTWARE_ID        'avc1' failed with -12912/-12908/-12902 (and hevc_fallback is
 *                                armed): try 'hvc1' with the software EncoderID and both flags
 *                                explicitly false.
 */
enum vayu_replay_retry_action {
	VAYU_REPLAY_RETRY_NONE = 0,
	VAYU_REPLAY_RETRY_SAME_CODEC_WITH_SOFTWARE_ENCODER = 1,
	VAYU_REPLAY_RETRY_HEVC_WITH_SOFTWARE_ENCODER = 2
};

struct vayu_replay_retry_plan {
	enum vayu_replay_retry_action action;
	uint32_t codec_type;		/* codec to retry with (always 'hvc1') */
	int force_enable_false;		/* 1: set EnableHardwareAcceleratedVideoEncoder = false */
	int force_require_false;	/* 1: set RequireHardwareAcceleratedVideoEncoder = false */
	int set_encoder_id;		/* 1: set kVTVideoEncoderSpecification_EncoderID */
	const char *encoder_id;		/* borrowed pointer: captured ID or the default ID */
};

static inline bool
vayu_replay_status_is_encoder_creation_failure(int32_t osstatus)
{
	switch (osstatus) {
	case VAYU_REPLAY_ERR_ENCODER_MALFUNCTION:	/* -12912 */
	case VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER:	/* -12908 */
	case VAYU_REPLAY_ERR_ENCODER_UNAVAILABLE:	/* -12902 */
		return true;
	default:
		return false;
	}
}

/* The EncoderID to put in kVTVideoEncoderSpecification_EncoderID.  Prefer the ID the dylib
 * actually captured from VTCopyVideoEncoderList (for example "anon-5"); if that is unavailable,
 * use the ID string we registered with VTRegisterVideoEncoderWithInfo. */
static inline const char *
vayu_replay_software_encoder_id(const char *captured_encoder_id)
{
	if (captured_encoder_id != NULL && captured_encoder_id[0] != '\0') {
		return captured_encoder_id;
	}
	return VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID;
}

/*
 * Fill PLAN with what the retry should do after `osstatus` for `requested_codec`.  Returns true
 * when a retry is allowed, false and leaves PLAN zeroed/NONE otherwise.
 *
 * `already_retried` is non-zero when this call is itself the retry: no second retry, ever.
 * The retry is gated by the master switch (`enc`); the captured software EncoderID is used even
 * when `hevc_fallback` is 0 for an 'hvc1' request (the ID retry is the iOS 27 fix), while 'avc1'
 * conversion still requires `hevc_fallback` (vayu_replay_hevc_fallback=1).
 */
static inline bool
vayu_replay_retry_plan_for_failure(const struct vayu_replay_cfg *cfg, uint32_t requested_codec,
    int32_t osstatus, int already_retried, const char *captured_encoder_id,
    struct vayu_replay_retry_plan *plan)
{
	enum vayu_replay_retry_action action;

	if (plan == NULL) {
		return false;
	}
	memset(plan, 0, sizeof(*plan));
	plan->action = VAYU_REPLAY_RETRY_NONE;
	if (cfg == NULL || cfg->enc == 0 || already_retried != 0) {
		return false;
	}
	if (!vayu_replay_status_is_encoder_creation_failure(osstatus)) {
		return false;
	}
	if (requested_codec == VAYU_REPLAY_CODEC_HEVC) {
		action = VAYU_REPLAY_RETRY_SAME_CODEC_WITH_SOFTWARE_ENCODER;
	} else if (requested_codec == VAYU_REPLAY_CODEC_H264) {
		if (cfg->hevc_fallback == 0) {
			return false;
		}
		action = VAYU_REPLAY_RETRY_HEVC_WITH_SOFTWARE_ENCODER;
	} else {
		return false;
	}
	plan->action = action;
	plan->codec_type = VAYU_REPLAY_CODEC_HEVC;
	plan->force_enable_false = 1;
	plan->force_require_false = 1;
	plan->set_encoder_id = 1;
	plan->encoder_id = vayu_replay_software_encoder_id(captured_encoder_id);
	return true;
}

/* Whether a failed property set may be reported as success. Only -12100, only on a session that is
 * known to be software, and only for a key vayu_replay_is_hw_only_prop() names: that is the "-12100
 * because a software encoder has no hardware to tune" case, and the caller can go on.
 *
 * Never softened, whatever the session: -12104 (kVTAllocationFailedErr), -12103
 * (kVTInvalidSessionErr), -12102, -12912, -12908, -12902, and everything positive or zero. Those
 * are the errors that mean the recording is not going to happen, and a policy that hid them would
 * turn a clean failure into a corrupt file.
 */
static inline bool
vayu_replay_should_soften_status(int32_t osstatus, int is_sw_session)
{
	if (is_sw_session == 0) {
		return false;
	}
	switch (osstatus) {
	case VAYU_REPLAY_ERR_PROPERTY_NOT_SUPPORTED:
		return true;
	default:
		return false;
	}
}

/*
 * Legacy 'avc1' -> 'hvc1' fallback predicate, kept for callers that only need the codec switch.
 * New code uses vayu_replay_retry_plan_for_failure(), which covers both 'avc1' and 'hvc1' and also
 * tells the hook to force both hardware flags false and set the software EncoderID.  The three
 * statuses a missing encoder produces (-12908 no encoder, -12100 the properties, -12902 the
 * service) plus -12912 (the iOS 27 hardware-encoder malfunction) are accepted.
 */
static inline bool
vayu_replay_should_fallback_codec(int32_t osstatus, int is_h264_request,
    const struct vayu_replay_cfg *cfg)
{
	if (cfg == NULL || cfg->enc == 0 || cfg->hevc_fallback == 0 || is_h264_request == 0) {
		return false;
	}
	switch (osstatus) {
	case VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER:
	case VAYU_REPLAY_ERR_PROPERTY_NOT_SUPPORTED:
	case VAYU_REPLAY_ERR_ENCODER_UNAVAILABLE:
	case VAYU_REPLAY_ERR_ENCODER_MALFUNCTION:
		return true;
	default:
		return false;
	}
}

/*
 * The processes this library belongs in. replayd is the screen recorder itself; mediaserverd is
 * where the same registration was first done (src/inject_media.c) and still wants it for HEIC;
 * cameracaptured records through the same VideoToolbox; vayu_screenrec is our own harness, so that
 * `vayu_screenrec list` can show what the dylib registered; SpringBoard hosts Control Center's
 * RPControlCenterModuleHQLR and the ReplayKit UI; mediaplaybackd and ReplayKitAngel host iOS 27's
 * ReplayKit playback/angel paths; the two VT*XPCService processes are the encoder and decoder
 * services, where a session may be created on a client's behalf. videocodecd is where iOS 27
 * enumerates/registers codecs.
 *
 * A path is accepted (`/usr/libexec/replayd`) because getprogname() need not be the only source;
 * the base name is what is compared. Exact and case-sensitive: a process called `notreplayd` or
 * `replayd2` is not replayd. `allow_all` (a debugging aid, never set from the boot-arg) admits any
 * named process, but still not NULL or an empty name.
 */
static inline bool
vayu_replay_target_process(const char *progname, int allow_all)
{
	static const char *const targets[] = {
		"replayd",
		"mediaserverd",
		"cameracaptured",
		"vayu_screenrec",
		"SpringBoard",
		"mediaplaybackd",
		"ReplayKitAngel",
		"VTDecoderXPCService",
		"VTEncoderXPCService",
		"videocodecd",
	};
	const char *base;
	size_t i;

	if (progname == NULL) {
		return false;
	}
	base = strrchr(progname, '/');
	base = base != NULL ? base + 1 : progname;
	if (base[0] == '\0') {
		return false;
	}
	if (allow_all != 0) {
		return true;
	}
	for (i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
		if (strcmp(base, targets[i]) == 0) {
			return true;
		}
	}
	return false;
}

#endif /* VAYU_REPLAY_POLICY_H */
