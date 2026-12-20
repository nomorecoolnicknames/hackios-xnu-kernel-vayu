/*
 * vayu_replay_policy_f38.h: Round f38 pure C11 policy for libhakios-replay.f38.dylib.
 *
 * Fixes discovered during the f38 audit of f32/vayu_replay_enc.m + f33/vayu_replay_policy.h:
 *   1. Real Apple VideoToolbox kVTPropertyNotSupportedErr is -12900 (NOT -12100, which was a
 *      typo in f32/f33).  Soften BOTH -12900 and legacy -12100 ONLY on software sessions and
 *      ONLY for hardware-only / H.264-vs-HEVC-mismatch tuning keys.  NEVER soften -12902
 *      (kVTParameterErr), -12903 (kVTInvalidSessionErr), -12904 (kVTAllocationFailedErr),
 *      -12908, -12912, or legacy -12102/-12103/-12104.
 *   2. Added H264EntropyMode, BaseLayerFrameRate, Priority, PowerEfficient to the softened
 *      software-session tuning key set (prevents AVAssetWriter/replayd from aborting when an
 *      'avc1' request falls back to software 'hvc1' VCPHEVC).
 *   3. Always force EnableHardwareAcceleratedVideoEncoder = kCFBooleanFalse (even when caller
 *      passed NULL encoder_specification), capture actual listed software EncoderID (e.g.
 *      "anon-5"), and retry both 'hvc1' and 'avc1' on -12912/-12908/-12902.
 *   4. Support VTSessionSetProperties (plural batch dict) filtering so one unsupported tuning
 *      key cannot drop valid bitrate/FPS/colorimetry properties.
 *   5. Strictly opt-in f38 gate: vayu_i27_f38=1 + vayu_replay_f38=1 (default 0).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_REPLAY_POLICY_F38_H
#define VAYU_REPLAY_POLICY_F38_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VAYU_REPLAY_BOOTARGS_MAX		8192
#define VAYU_REPLAY_THREADS_DEFAULT		6
#define VAYU_REPLAY_THREADS_MIN			1
#define VAYU_REPLAY_THREADS_MAX			7

/* Real Apple <VideoToolbox/VTErrors.h> OSStatus values + legacy f32/f33 values */
#define VAYU_REPLAY_ERR_VT_PROP_NOT_SUPPORTED	(-12900)	/* real kVTPropertyNotSupportedErr */
#define VAYU_REPLAY_ERR_VT_PROP_READ_ONLY	(-12901)	/* kVTPropertyReadOnlyErr */
#define VAYU_REPLAY_ERR_VT_PARAMETER		(-12902)	/* kVTParameterErr */
#define VAYU_REPLAY_ERR_VT_INVALID_SESSION	(-12903)	/* kVTInvalidSessionErr */
#define VAYU_REPLAY_ERR_VT_ALLOC_FAILED		(-12904)	/* kVTAllocationFailedErr */
#define VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER	(-12908)	/* kVTCouldNotFindVideoEncoderErr */
#define VAYU_REPLAY_ERR_ENCODER_MALFUNCTION	(-12912)	/* kVTVideoEncoderMalfunctionErr */

/* Legacy f32/f33 typo constants preserved so existing callers/tests never regress */
#define VAYU_REPLAY_ERR_PROPERTY_NOT_SUPPORTED	(-12100)
#define VAYU_REPLAY_ERR_PARAMETER		(-12102)
#define VAYU_REPLAY_ERR_INVALID_SESSION		(-12103)
#define VAYU_REPLAY_ERR_ALLOCATION_FAILED	(-12104)
#define VAYU_REPLAY_ERR_ENCODER_UNAVAILABLE	(-12902)

#define VAYU_REPLAY_FOURCC(a, b, c, d) \
	(((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
	 ((uint32_t)(uint8_t)(c) << 8) | (uint32_t)(uint8_t)(d))
#define VAYU_REPLAY_CODEC_HEVC			VAYU_REPLAY_FOURCC('h', 'v', 'c', '1')
#define VAYU_REPLAY_CODEC_H264			VAYU_REPLAY_FOURCC('a', 'v', 'c', '1')
#define VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID	"com.apple.videotoolbox.videoencoder.hevc.vcp"

struct vayu_replay_cfg {
	int enc;		/* vayu_replay_enc=1 (or vayu_i27_f38=1 vayu_replay_f38=1) */
	int f38_on;		/* effective: 1 only when vayu_i27_f38=1 AND vayu_replay_f38=1 */
	int hevc_fallback;	/* effective: 1 only when enc=1 */
	int threads;		/* 1..7, default 6 */
	int enc_given;
	int hevc_fallback_given;
	int threads_given;
	int unknown;
	int bad_values;
};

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

static inline int
vayu_replay_casecmp_n(const char *a, size_t a_len, const char *b, size_t b_len)
{
	if (a_len != b_len) {
		return a_len < b_len ? -1 : 1;
	}
	for (size_t i = 0; i < a_len; i++) {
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

static inline bool
vayu_replay_parse_uint(const char *text, size_t length, int *out)
{
	int value = 0;

	if (text == NULL || out == NULL || length == 0 || length > 6) {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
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
	if (threads < VAYU_REPLAY_THREADS_MIN) return VAYU_REPLAY_THREADS_MIN;
	if (threads > VAYU_REPLAY_THREADS_MAX) return VAYU_REPLAY_THREADS_MAX;
	return threads;
}

static inline bool
vayu_replay_cfg_parse(const char *bootargs, struct vayu_replay_cfg *cfg)
{
	static const char prefix[] = "vayu_replay_";
	int fallback = 1;
	int umbrella = 0;
	int f38_flag = 0;
	bool seen = false;
	const char *p;

	if (cfg == NULL) {
		return false;
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->threads = VAYU_REPLAY_THREADS_DEFAULT;
	if (bootargs == NULL) {
		return false;
	}
	p = bootargs;
	while (*p != '\0') {
		const char *token, *end, *equals, *key, *value;
		size_t key_length, value_length;

		while (*p != '\0' && vayu_replay_isspace(*p)) p++;
		token = p;
		while (*p != '\0' && !vayu_replay_isspace(*p)) p++;
		end = p;
		if (end == token) continue;
		if (*token == '-') token++;

		if ((size_t)(end - token) > 13 &&
		    vayu_replay_casecmp_n(token, 13, "vayu_i27_f38=", 13) == 0) {
			int v = 0;
			if (vayu_replay_parse_uint(token + 13, (size_t)(end - (token + 13)), &v)) {
				umbrella = v != 0 ? 1 : 0;
			}
			continue;
		}
		if ((size_t)(end - token) <= sizeof(prefix) - 1 ||
		    vayu_replay_casecmp_n(token, sizeof(prefix) - 1, prefix, sizeof(prefix) - 1) != 0) {
			continue;
		}
		key = token + (sizeof(prefix) - 1);
		equals = (const char *)memchr(key, '=', (size_t)(end - key));
		if (equals == NULL) {
			cfg->bad_values++;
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
		} else if (vayu_replay_casecmp_n(key, key_length, "f38", 3) == 0) {
			if (value_length == 1 && (value[0] == '0' || value[0] == '1')) {
				f38_flag = value[0] - '0';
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
		} else if (vayu_replay_casecmp_n(key, key_length, "dirs", 4) == 0) {
			/* handled by vayu_preboot.c, not an error here */
			continue;
		} else {
			cfg->unknown++;
		}
	}
	cfg->f38_on = (umbrella != 0 && f38_flag != 0) ? 1 : 0;
	if (cfg->f38_on && !cfg->enc_given) {
		cfg->enc = 1;
	}
	cfg->hevc_fallback = cfg->enc != 0 ? fallback : 0;
	return seen;
}

static inline bool
vayu_replay_is_hw_only_prop(const char *prop_key)
{
	static const char *const hardware_only[] = {
		"RequireHardwareAcceleratedVideoEncoder",
		"EnableHardwareAcceleratedVideoEncoder",
		"UsingHardwareAcceleratedVideoEncoder",
		"RealTime",
		"ProfileLevel",
		"MaxFrameDelayCount",
		"AverageNonDroppableFrameRate",
		"H264EntropyMode",
		"BaseLayerFrameRate",
		"Priority",
		"PowerEfficient",
	};

	if (prop_key == NULL || prop_key[0] == '\0') {
		return false;
	}
	for (size_t i = 0; i < sizeof(hardware_only) / sizeof(hardware_only[0]); i++) {
		if (vayu_replay_casecmp(prop_key, hardware_only[i]) == 0) {
			return true;
		}
	}
	return false;
}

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
		return VAYU_REPLAY_SPEC_SET_FALSE;
	}
	if (vayu_replay_casecmp(key, "RequireHardwareAcceleratedVideoEncoder") == 0) {
		return VAYU_REPLAY_SPEC_REMOVE;
	}
	if (vayu_replay_is_hw_only_prop(key)) {
		return VAYU_REPLAY_SPEC_REMOVE;
	}
	return VAYU_REPLAY_SPEC_KEEP;
}

enum vayu_replay_retry_action {
	VAYU_REPLAY_RETRY_NONE = 0,
	VAYU_REPLAY_RETRY_SAME_CODEC_WITH_SOFTWARE_ENCODER = 1,
	VAYU_REPLAY_RETRY_HEVC_WITH_SOFTWARE_ENCODER = 2
};

struct vayu_replay_retry_plan {
	enum vayu_replay_retry_action action;
	uint32_t codec_type;
	int force_enable_false;
	int force_require_false;
	int set_encoder_id;
	const char *encoder_id;
};

static inline bool
vayu_replay_status_is_encoder_creation_failure(int32_t osstatus)
{
	switch (osstatus) {
	case VAYU_REPLAY_ERR_ENCODER_MALFUNCTION:	/* -12912 */
	case VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER:	/* -12908 */
	case VAYU_REPLAY_ERR_ENCODER_UNAVAILABLE:	/* -12902 */
	case VAYU_REPLAY_ERR_VT_PROP_NOT_SUPPORTED:	/* -12900 */
		return true;
	default:
		return false;
	}
}

static inline const char *
vayu_replay_software_encoder_id(const char *captured_encoder_id)
{
	if (captured_encoder_id != NULL && captured_encoder_id[0] != '\0') {
		return captured_encoder_id;
	}
	return VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID;
}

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

/*
 * Soften ONLY real kVTPropertyNotSupportedErr (-12900) and legacy (-12100) on a software session.
 * Fatal errors (-12902, -12903, -12904, -12908, -12912, -12102, -12103, -12104, 0, >0) are NEVER softened.
 */
static inline bool
vayu_replay_should_soften_status(int32_t osstatus, int is_sw_session)
{
	if (is_sw_session == 0) {
		return false;
	}
	return osstatus == VAYU_REPLAY_ERR_VT_PROP_NOT_SUPPORTED ||
	    osstatus == VAYU_REPLAY_ERR_PROPERTY_NOT_SUPPORTED;
}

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
	for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
		if (strcmp(base, targets[i]) == 0) {
			return true;
		}
	}
	return false;
}

#endif /* VAYU_REPLAY_POLICY_F38_H */
