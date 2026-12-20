/*
 * vayu_i16_replay_cam_logic.h — Pure C11 testable policy & state-machine header for HakiOS iOS 16.5
 * (vayu / SM8150, Round f39, M04).
 *
 * Zero Apple/iOS framework dependencies: compiled directly by the host ASan/UBSan unit test suite
 * (test_m04_i16_replay_cam.c) AND included by:
 *   - vayu_replay_enc.f39.i16.m (libhakios-replay.dylib, arm64 iOS 16.5)
 *   - init.c (Control Center ModuleConfiguration.plist seeding + DCIM/100APPLE prep)
 *   - camera_device.c / inject_media.c (0.5x <-> 1x DualWide handoff + Live Photo Iris PTS/audio pairing)
 *
 * All behavioral changes are strictly opt-in behind default-off (=0) boot-args, also enabled via
 * umbrella `vayu_f39=1` (with explicit `=0` individual boot-args always taking precedence).
 */
#ifndef VAYU_I16_REPLAY_CAM_LOGIC_H
#define VAYU_I16_REPLAY_CAM_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifndef MINI_H
#include <string.h>
#endif

/* ---- Constants --------------------------------------------------------------------------------- */

/* Safe kern.bootargs buffer size for both iOS 16.5 (~3.8 KB) and iOS 27 (~3.9 KB) */
#define VAYU_I16_BOOTARGS_MAX                  8192u

#define VAYU_I16_REPLAY_THREADS_DEFAULT        6
#define VAYU_I16_REPLAY_THREADS_MIN            1
#define VAYU_I16_REPLAY_THREADS_MAX            7

/* VideoToolbox & CoreMedia/Fig OSStatus values (by numeric value; no Apple headers needed) */
#define VAYU_VT_OK                             0
#define VAYU_FIG_ERR_PROPERTY_NOT_SUPPORTED    (-12100) /* Fig/CoreMedia property not supported */
#define VAYU_FIG_ERR_PARAMETER                 (-12102)
#define VAYU_FIG_ERR_INVALID_SESSION           (-12103)
#define VAYU_FIG_ERR_ALLOCATION_FAILED         (-12104)
#define VAYU_VT_ERR_PROPERTY_NOT_SUPPORTED     (-12900) /* kVTPropertyNotSupportedErr */
#define VAYU_VT_ERR_PROPERTY_READ_ONLY         (-12901) /* kVTPropertyReadOnlyErr */
#define VAYU_VT_ERR_PARAMETER                  (-12902) /* kVTParameterErr */
#define VAYU_VT_ERR_INVALID_SESSION            (-12903) /* kVTInvalidSessionErr */
#define VAYU_VT_ERR_ALLOCATION_FAILED          (-12904) /* kVTAllocationFailedErr */
#define VAYU_VT_ERR_COULD_NOT_CREATE_INSTANCE  (-12907) /* kVTCouldNotCreateInstanceErr */
#define VAYU_VT_ERR_COULD_NOT_FIND_ENCODER     (-12908) /* kVTCouldNotFindVideoEncoderErr */
#define VAYU_VT_ERR_ENCODER_MALFUNCTION        (-12912) /* kVTVideoEncoderMalfunctionErr */

/* FourCC constants */
#define VAYU_FOURCC_AVC1                       0x61766331u /* 'avc1' */
#define VAYU_FOURCC_HVC1                       0x68766331u /* 'hvc1' */
#define VAYU_FOURCC_JPEG                       0x6a706567u /* 'jpeg' */

/* Control Center ModuleConfiguration.plist constants */
#define VAYU_CC_PLIST_PATH                     "/private/var/mobile/Library/ControlCenter/ModuleConfiguration.plist"
#define VAYU_CC_SCREENREC_MODULE_ID            "com.apple.replaykit.controlcenter.screencapture"
#define VAYU_DCIM_100APPLE_PATH                "/private/var/mobile/Media/DCIM/100APPLE"

/* Camera sensors on POCO X3 Pro (vayu / SM8150) */
#define VAYU_CAM_SENSOR_WIDE_IMX582            1
#define VAYU_CAM_SENSOR_FRONT_S5K3T2           2
#define VAYU_CAM_SENSOR_UW_OV8856              3

/* DualWide base zoom factors in iOS 16.5 FigCaptureSynchronizedStreamsGroup */
#define VAYU_CAM_BASE_ZOOM_UW                  1.0f /* 0.5x UI button */
#define VAYU_CAM_BASE_ZOOM_WIDE                2.0f /* 1x UI button */
#define VAYU_CAM_MAX_DIGITAL_ZOOM              16.0f
#define VAYU_CAM_HYST_WIDE_TO_UW               1.65f
#define VAYU_CAM_HYST_UW_TO_WIDE               1.90f
#define VAYU_CAM_SNAP_UW_MAX                   1.05f
#define VAYU_CAM_SNAP_WIDE_MIN                 1.95f
#define VAYU_CAM_SWITCH_COOLDOWN_MS            120ULL

/* Live Photo (BWIrisStagingNode) error codes and pairing limits */
#define VAYU_IRIS_ERR_VALVE_CLOSED             (-16953)
#define VAYU_IRIS_ERR_STALE_OPENER_ID          (-16954)
#define VAYU_IRIS_MAX_AV_SKEW_NS               1500000000ULL  /* 1.5 s max healthy A/V skew */
#define VAYU_IRIS_CLOCK_MISMATCH_NS            10000000000ULL /* >10 s => different clock domains */
#define VAYU_IRIS_AUDIO_STARVE_FRAMES          15u            /* 0.5 s @ 30 fps without first audio */

/* ---- ASCII helpers (locale-free) --------------------------------------------------------------- */

static inline const char *
vayu_i16_memchr(const char *s, char c, size_t n)
{
	size_t i;
	for (i = 0; i < n; i++) {
		if (s[i] == c) return s + i;
	}
	return NULL;
}

static inline const char *
vayu_i16_strrchr(const char *s, char c)
{
	const char *last = NULL;
	while (*s != '\0') {
		if (*s == c) last = s;
		s++;
	}
	return last;
}

static inline const char *
vayu_i16_strstr(const char *hay, const char *needle)
{
	size_t i, hlen, nlen;

	if (hay == NULL || needle == NULL) return NULL;
	nlen = strlen(needle);
	if (nlen == 0) return hay;
	hlen = strlen(hay);
	if (nlen > hlen) return NULL;
	for (i = 0; i + nlen <= hlen; i++) {
		if (memcmp(hay + i, needle, nlen) == 0) return hay + i;
	}
	return NULL;
}

static inline bool
vayu_i16_isspace(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static inline char
vayu_i16_tolower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static inline int
vayu_i16_casecmp_n(const char *a, size_t a_len, const char *b, size_t b_len)
{
	size_t i;

	if (a_len != b_len) {
		return a_len < b_len ? -1 : 1;
	}
	for (i = 0; i < a_len; i++) {
		char x = vayu_i16_tolower(a[i]);
		char y = vayu_i16_tolower(b[i]);
		if (x != y) {
			return x < y ? -1 : 1;
		}
	}
	return 0;
}

static inline int
vayu_i16_casecmp(const char *a, const char *b)
{
	if (a == NULL && b == NULL) return 0;
	if (a == NULL) return -1;
	if (b == NULL) return 1;
	return vayu_i16_casecmp_n(a, strlen(a), b, strlen(b));
}

static inline bool
vayu_i16_parse_uint(const char *s, size_t len, int *out)
{
	int v = 0;
	size_t i;

	if (s == NULL || out == NULL || len == 0 || len > 6) {
		return false;
	}
	for (i = 0; i < len; i++) {
		if (s[i] < '0' || s[i] > '9') {
			return false;
		}
		v = v * 10 + (s[i] - '0');
	}
	*out = v;
	return true;
}

static inline int
vayu_i16_clamp_threads(int t)
{
	if (t < VAYU_I16_REPLAY_THREADS_MIN) return VAYU_I16_REPLAY_THREADS_MIN;
	if (t > VAYU_I16_REPLAY_THREADS_MAX) return VAYU_I16_REPLAY_THREADS_MAX;
	return t;
}

/* ---- 1. Boot-arg configuration ----------------------------------------------------------------- */

struct vayu_i16_replay_cfg {
	int f39;              /* umbrella vayu_f39=1 */
	int enc;              /* master switch for libhakios-replay.dylib (default 0) */
	int hevc_fallback;    /* 'avc1' -> 'hvc1' fallback (effective: gated on enc) */
	int soften_12900;     /* soften -12100 AND -12900 on SW sessions (effective: gated on enc) */
	int sanitize_writer;  /* AVAssetWriterInput outputSettings sanitizer (effective: gated on enc) */
	int hook_create_opts; /* hook VTCompressionSessionCreateWithOptions (effective: gated on enc) */
	int cc_seed;          /* Control Center ModuleConfiguration.plist + DCIM/100APPLE seed */
	int cam_05x_harden;   /* Camera.app 0.5x <-> 1x DualWide handoff hardening */
	int iris_harden;      /* Live Photo BWIrisStagingNode PTS/audio + valve hardening */
	int threads;          /* VCPHEVC max-threads 1..7, default 6 */
	int bad_values;
	int unknown;
};

static inline bool
vayu_i16_parse_bool01(const char *val, size_t vlen, int *out)
{
	if (vlen == 1 && (val[0] == '0' || val[0] == '1')) {
		*out = val[0] - '0';
		return true;
	}
	return false;
}

static inline bool
vayu_i16_replay_cfg_parse(const char *bootargs, struct vayu_i16_replay_cfg *cfg)
{
	int enc_ov = -1, fb_ov = -1, s12900_ov = -1, san_ov = -1, opts_ov = -1;
	int cc_ov = -1, c05_ov = -1, iris_ov = -1;
	bool seen = false;
	const char *p;

	if (cfg == NULL) {
		return false;
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->threads = VAYU_I16_REPLAY_THREADS_DEFAULT;
	if (bootargs == NULL) {
		return false;
	}

	p = bootargs;
	while (*p != '\0') {
		const char *tok, *end, *eq, *val;
		size_t klen, vlen;
		int bval = 0;

		while (*p != '\0' && vayu_i16_isspace(*p)) p++;
		tok = p;
		while (*p != '\0' && !vayu_i16_isspace(*p)) p++;
		end = p;
		if (end == tok) continue;
		if (*tok == '-') tok++;
		if (end <= tok) continue;

		eq = vayu_i16_memchr(tok, '=', (size_t)(end - tok));
		if (eq == NULL) {
			if ((size_t)(end - tok) >= 12 &&
			    vayu_i16_casecmp_n(tok, 12, "vayu_replay_", 12) == 0) {
				cfg->bad_values++;
			}
			continue;
		}
		klen = (size_t)(eq - tok);
		val = eq + 1;
		vlen = (size_t)(end - val);

		if (vayu_i16_casecmp_n(tok, klen, "vayu_f39", 8) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				cfg->f39 = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_replay_enc", 15) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				enc_ov = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_replay_hevc_fallback", 25) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				fb_ov = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_replay_soften_12900", 24) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				s12900_ov = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_replay_sanitize_writer", 27) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				san_ov = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_replay_create_opts", 23) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				opts_ov = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_replay_threads", 19) == 0) {
			int th = 0;
			if (vayu_i16_parse_uint(val, vlen, &th)) {
				cfg->threads = vayu_i16_clamp_threads(th);
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_cc_screenrec", 17) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				cc_ov = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_cam_05x_harden", 19) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				c05_ov = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (vayu_i16_casecmp_n(tok, klen, "vayu_cam_iris_fix", 17) == 0) {
			if (vayu_i16_parse_bool01(val, vlen, &bval)) {
				iris_ov = bval;
				seen = true;
			} else {
				cfg->bad_values++;
			}
		} else if (klen > 12 && vayu_i16_casecmp_n(tok, 12, "vayu_replay_", 12) == 0) {
			cfg->unknown++;
		}
	}

	cfg->enc = (enc_ov >= 0) ? enc_ov : (cfg->f39 ? 1 : 0);
	cfg->hevc_fallback = cfg->enc ? ((fb_ov >= 0) ? fb_ov : 1) : 0;
	cfg->soften_12900 = cfg->enc ? ((s12900_ov >= 0) ? s12900_ov : 1) : 0;
	cfg->sanitize_writer = cfg->enc ? ((san_ov >= 0) ? san_ov : 1) : 0;
	cfg->hook_create_opts = cfg->enc ? ((opts_ov >= 0) ? opts_ov : 1) : 0;
	cfg->cc_seed = (cc_ov >= 0) ? cc_ov : (cfg->f39 ? 1 : 0);
	cfg->cam_05x_harden = (c05_ov >= 0) ? c05_ov : (cfg->f39 ? 1 : 0);
	cfg->iris_harden = (iris_ov >= 0) ? iris_ov : (cfg->f39 ? 1 : 0);
	return seen;
}

static inline bool
vayu_i16_replay_target_process(const char *progname, int allow_all)
{
	static const char *const targets[] = {
		"replayd",
		"mediaserverd",
		"ReplayKitAngel",
		"vayu_screenrec",
		"cameracaptured",
		"SpringBoard",
		"VTDecoderXPCService",
		"VTEncoderXPCService",
		"videocodecd",
	};
	const char *base;
	size_t i;

	if (progname == NULL) {
		return false;
	}
	base = vayu_i16_strrchr(progname, '/');
	base = (base != NULL) ? base + 1 : progname;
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

/* ---- 2. Control Center ModuleConfiguration.plist XML merger ------------------------------------ */

enum vayu_cc_merge_status {
	VAYU_CC_MERGE_CREATED = 0,       /* generated fresh plist (file did not exist) */
	VAYU_CC_MERGE_INSERTED,          /* inserted screencapture without clobbering user modules */
	VAYU_CC_MERGE_ALREADY_PRESENT,   /* already enabled; output is byte-identical to input */
	VAYU_CC_MERGE_UNHIDDEN,          /* was in disabled-module-identifiers; moved/enabled */
	VAYU_CC_MERGE_BINARY_OR_INVALID, /* binary bplist00 or malformed XML; untouched */
	VAYU_CC_MERGE_ENOSPC,            /* output buffer too small */
	VAYU_CC_MERGE_EINVAL,            /* invalid arguments */
};

static inline const char *
vayu_cc_find_slice(const char *hay, size_t hay_len, const char *needle)
{
	size_t nlen;
	size_t i;

	if (hay == NULL || needle == NULL) return NULL;
	nlen = strlen(needle);
	if (nlen == 0 || nlen > hay_len) return NULL;
	for (i = 0; i + nlen <= hay_len; i++) {
		if (memcmp(hay + i, needle, nlen) == 0) {
			return hay + i;
		}
	}
	return NULL;
}

/* Checks if `id_str` appears as a <string>...</string> entry within [start, end). */
static inline const char *
vayu_cc_find_string_elem(const char *start, const char *end, const char *id_str,
    const char **elem_end_out)
{
	const char *p = start;
	size_t id_len = strlen(id_str);

	while (p < end) {
		const char *open = vayu_cc_find_slice(p, (size_t)(end - p), "<string>");
		const char *close, *vs, *ve;
		if (open == NULL) return NULL;
		close = vayu_cc_find_slice(open + 8, (size_t)(end - (open + 8)), "</string>");
		if (close == NULL) return NULL;
		vs = open + 8;
		ve = close;
		while (vs < ve && vayu_i16_isspace(*vs)) vs++;
		while (ve > vs && vayu_i16_isspace(ve[-1])) ve--;
		if ((size_t)(ve - vs) == id_len && memcmp(vs, id_str, id_len) == 0) {
			if (elem_end_out != NULL) {
				*elem_end_out = close + 9;
			}
			return open;
		}
		p = close + 9;
	}
	return NULL;
}

/*
 * Locate the value <array>...</array> or <array/> immediately following `<key>key_name</key>`.
 * Returns true if found, setting *arr_start to '<array' and *arr_end past '</array>' or '<array/>',
 * and *is_self_closing accordingly.
 */
static inline bool
vayu_cc_find_key_array(const char *xml, size_t xml_len, const char *key_name,
    const char **arr_start, const char **arr_end, bool *is_self_closing)
{
	char key_tag[96];
	size_t klen = strlen(key_name);
	const char *kpos, *p, *end = xml + xml_len;

	if (klen + 12 >= sizeof(key_tag)) return false;
	memcpy(key_tag, "<key>", 5);
	memcpy(key_tag + 5, key_name, klen);
	memcpy(key_tag + 5 + klen, "</key>", 7);

	kpos = vayu_cc_find_slice(xml, xml_len, key_tag);
	if (kpos == NULL) return false;

	p = kpos + 5 + klen + 6;
	while (p < end && vayu_i16_isspace(*p)) p++;
	if ((size_t)(end - p) >= 8 && memcmp(p, "<array/>", 8) == 0) {
		*arr_start = p;
		*arr_end = p + 8;
		*is_self_closing = true;
		return true;
	}
	if ((size_t)(end - p) >= 9 && memcmp(p, "<array />", 9) == 0) {
		*arr_start = p;
		*arr_end = p + 9;
		*is_self_closing = true;
		return true;
	}
	if ((size_t)(end - p) >= 7 && memcmp(p, "<array>", 7) == 0) {
		const char *close = vayu_cc_find_slice(p + 7, (size_t)(end - (p + 7)), "</array>");
		if (close == NULL) return false;
		*arr_start = p;
		*arr_end = close + 8;
		*is_self_closing = false;
		return true;
	}
	return false;
}

static inline bool
vayu_cc_append(char *dst, size_t cap, size_t *pos, const char *src, size_t len)
{
	if (*pos + len + 1 > cap) {
		return false;
	}
	if (len > 0) {
		memcpy(dst + *pos, src, len);
		*pos += len;
	}
	dst[*pos] = '\0';
	return true;
}

/*
 * Merge `com.apple.replaykit.controlcenter.screencapture` into Control Center's
 * ModuleConfiguration.plist XML without clobbering any existing user modules or keys.
 *
 * - If existing_xml is NULL or empty: generates a clean iOS 16.5 XML plist with standard defaults
 *   plus `com.apple.replaykit.controlcenter.screencapture`.
 * - If existing_xml is binary (`bplist00`) or invalid XML: returns VAYU_CC_MERGE_BINARY_OR_INVALID
 *   without corrupting data.
 * - If module is in `disabled-module-identifiers`, removes it from the disabled array AND ensures
 *   it is present in `module-identifiers`.
 * - Idempotent: running twice produces byte-identical output and VAYU_CC_MERGE_ALREADY_PRESENT.
 */
static inline int
vayu_cc_merge_screenrec_xml(const char *existing_xml, size_t existing_len,
    char *out_buf, size_t out_cap, size_t *out_len)
{
	static const char fresh_plist[] =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
		"\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n"
		"<dict>\n"
		"\t<key>module-identifiers</key>\n"
		"\t<array>\n"
		"\t\t<string>com.apple.control-center.FlashlightModule</string>\n"
		"\t\t<string>com.apple.mobiletimer.controlcenter.timer</string>\n"
		"\t\t<string>com.apple.control-center.CalculatorModule</string>\n"
		"\t\t<string>com.apple.control-center.CameraModule</string>\n"
		"\t\t<string>" VAYU_CC_SCREENREC_MODULE_ID "</string>\n"
		"\t</array>\n"
		"\t<key>version</key>\n"
		"\t<integer>1</integer>\n"
		"</dict>\n"
		"</plist>\n";

	static const char entry_line[] = "\t\t<string>" VAYU_CC_SCREENREC_MODULE_ID "</string>\n";
	static const char expanded_arr[] =
		"<array>\n\t\t<string>" VAYU_CC_SCREENREC_MODULE_ID "</string>\n\t</array>";
	static const char new_key_block[] =
		"\t<key>module-identifiers</key>\n"
		"\t<array>\n"
		"\t\t<string>" VAYU_CC_SCREENREC_MODULE_ID "</string>\n"
		"\t</array>\n";

	char scratch[16384];
	const char *work = existing_xml;
	size_t work_len = existing_len;
	const char *arr_s = NULL, *arr_e = NULL;
	const char *dis_s = NULL, *dis_e = NULL;
	bool arr_empty = false, dis_empty = false;
	bool unhidden = false;
	size_t pos = 0;

	if (out_buf == NULL || out_cap == 0) {
		return VAYU_CC_MERGE_EINVAL;
	}
	if (out_len != NULL) {
		*out_len = 0;
	}
	if (existing_xml == NULL || existing_len == 0) {
		size_t flen = sizeof(fresh_plist) - 1;
		if (flen + 1 > out_cap) return VAYU_CC_MERGE_ENOSPC;
		memcpy(out_buf, fresh_plist, flen + 1);
		if (out_len != NULL) *out_len = flen;
		return VAYU_CC_MERGE_CREATED;
	}

	/* Never clobber binary plists ("bplist00") or non-XML files */
	if ((existing_len >= 6 && memcmp(existing_xml, "bplist", 6) == 0) ||
	    vayu_cc_find_slice(existing_xml, existing_len, "<plist") == NULL ||
	    vayu_cc_find_slice(existing_xml, existing_len, "</dict>") == NULL) {
		return VAYU_CC_MERGE_BINARY_OR_INVALID;
	}

	/* Step 1: If module is listed under disabled-module-identifiers, strip that line first */
	if (vayu_cc_find_key_array(work, work_len, "disabled-module-identifiers",
	    &dis_s, &dis_e, &dis_empty) && !dis_empty) {
		const char *elem_e = NULL;
		const char *elem_s = vayu_cc_find_string_elem(dis_s, dis_e,
		    VAYU_CC_SCREENREC_MODULE_ID, &elem_e);
		if (elem_s != NULL) {
			/* Expand removal to include leading indentation on the same line and trailing \n */
			const char *cut_s = elem_s;
			const char *cut_e = elem_e;
			size_t prefix_len, suffix_len;

			while (cut_s > work && (cut_s[-1] == ' ' || cut_s[-1] == '\t')) cut_s--;
			if (cut_e < work + work_len && *cut_e == '\r') cut_e++;
			if (cut_e < work + work_len && *cut_e == '\n') cut_e++;

			prefix_len = (size_t)(cut_s - work);
			suffix_len = (size_t)((work + work_len) - cut_e);
			if (prefix_len + suffix_len + 1 > sizeof(scratch)) {
				return VAYU_CC_MERGE_ENOSPC;
			}
			memcpy(scratch, work, prefix_len);
			memcpy(scratch + prefix_len, cut_e, suffix_len);
			work_len = prefix_len + suffix_len;
			scratch[work_len] = '\0';
			work = scratch;
			unhidden = true;
		}
	}

	/* Step 2: Check / merge into module-identifiers */
	if (vayu_cc_find_key_array(work, work_len, "module-identifiers",
	    &arr_s, &arr_e, &arr_empty)) {
		if (!arr_empty && vayu_cc_find_string_elem(arr_s, arr_e,
		    VAYU_CC_SCREENREC_MODULE_ID, NULL) != NULL) {
			if (work_len + 1 > out_cap) return VAYU_CC_MERGE_ENOSPC;
			memcpy(out_buf, work, work_len);
			out_buf[work_len] = '\0';
			if (out_len != NULL) *out_len = work_len;
			return unhidden ? VAYU_CC_MERGE_UNHIDDEN : VAYU_CC_MERGE_ALREADY_PRESENT;
		}
		if (arr_empty) {
			/* Replace <array/> with populated <array>...</array> */
			if (!vayu_cc_append(out_buf, out_cap, &pos, work, (size_t)(arr_s - work)) ||
			    !vayu_cc_append(out_buf, out_cap, &pos, expanded_arr, sizeof(expanded_arr) - 1) ||
			    !vayu_cc_append(out_buf, out_cap, &pos, arr_e, (size_t)((work + work_len) - arr_e))) {
				return VAYU_CC_MERGE_ENOSPC;
			}
		} else {
			/* Insert entry right before closing </array> (and its line indent) */
			const char *close_tag = arr_e - 8; /* points to "</array>" */
			const char *ins = close_tag;
			bool need_nl;

			while (ins > arr_s && (ins[-1] == ' ' || ins[-1] == '\t')) ins--;
			need_nl = (ins > arr_s && ins[-1] != '\n');
			if (!vayu_cc_append(out_buf, out_cap, &pos, work, (size_t)(ins - work))) {
				return VAYU_CC_MERGE_ENOSPC;
			}
			if (need_nl && !vayu_cc_append(out_buf, out_cap, &pos, "\n", 1)) {
				return VAYU_CC_MERGE_ENOSPC;
			}
			if (!vayu_cc_append(out_buf, out_cap, &pos, entry_line, sizeof(entry_line) - 1) ||
			    !vayu_cc_append(out_buf, out_cap, &pos, ins, (size_t)((work + work_len) - ins))) {
				return VAYU_CC_MERGE_ENOSPC;
			}
		}
		if (out_len != NULL) *out_len = pos;
		return unhidden ? VAYU_CC_MERGE_UNHIDDEN : VAYU_CC_MERGE_INSERTED;
	}

	/* Step 3: Valid XML <dict> without module-identifiers key -> add before last </dict> */
	{
		const char *last_dict = NULL;
		const char *scan = work;
		const char *ins;
		bool need_nl;

		while (scan < work + work_len) {
			const char *hit = vayu_cc_find_slice(scan, (size_t)((work + work_len) - scan), "</dict>");
			if (hit == NULL) break;
			last_dict = hit;
			scan = hit + 7;
		}
		if (last_dict == NULL) {
			return VAYU_CC_MERGE_BINARY_OR_INVALID;
		}
		ins = last_dict;
		while (ins > work && (ins[-1] == ' ' || ins[-1] == '\t')) ins--;
		need_nl = (ins > work && ins[-1] != '\n');
		if (!vayu_cc_append(out_buf, out_cap, &pos, work, (size_t)(ins - work))) {
			return VAYU_CC_MERGE_ENOSPC;
		}
		if (need_nl && !vayu_cc_append(out_buf, out_cap, &pos, "\n", 1)) {
			return VAYU_CC_MERGE_ENOSPC;
		}
		if (!vayu_cc_append(out_buf, out_cap, &pos, new_key_block, sizeof(new_key_block) - 1) ||
		    !vayu_cc_append(out_buf, out_cap, &pos, ins, (size_t)((work + work_len) - ins))) {
			return VAYU_CC_MERGE_ENOSPC;
		}
		if (out_len != NULL) *out_len = pos;
		return unhidden ? VAYU_CC_MERGE_UNHIDDEN : VAYU_CC_MERGE_INSERTED;
	}
}

/* ---- 3. VideoToolbox SW VCPHEVC fallback, -12100/-12900 softening & AVAssetWriter sanitizer ---- */

/* Hardware-only encoderSpecification keys removed prior to VTCompressionSessionCreate* */
static inline bool
vayu_i16_replay_is_hw_spec_key(const char *key)
{
	static const char *const spec_keys[] = {
		"RequireHardwareAcceleratedVideoEncoder",
		"EnableHardwareAcceleratedVideoEncoder",
		"UsingHardwareAcceleratedVideoEncoder",
		"RealTime",
		"MaximizePowerEfficiency",
		"BaseLayerFrameRateFraction",
	};
	size_t i;

	if (key == NULL || key[0] == '\0') return false;
	for (i = 0; i < sizeof(spec_keys) / sizeof(spec_keys[0]); i++) {
		if (vayu_i16_casecmp(key, spec_keys[i]) == 0) {
			return true;
		}
	}
	return false;
}

/* True if an EncoderID explicitly selects Apple's missing AVE/GVA hardware encoder */
static inline bool
vayu_i16_replay_is_hw_encoder_id(const char *encoder_id)
{
	if (encoder_id == NULL || encoder_id[0] == '\0') return false;
	if (vayu_i16_casecmp(encoder_id, "com.apple.videotoolbox.videoencoder.hevc.vcp") == 0) {
		return false;
	}
	return vayu_i16_strstr(encoder_id, ".ave") != NULL ||
	       vayu_i16_strstr(encoder_id, ".gva") != NULL ||
	       vayu_i16_casecmp(encoder_id, "com.apple.videotoolbox.videoencoder.h264") == 0 ||
	       vayu_i16_casecmp(encoder_id, "com.apple.videotoolbox.videoencoder.hevc") == 0;
}

/*
 * Hardware-only tuning properties whose -12100 or -12900 error on a software VCPHEVC session is
 * safe to soften to noErr. Stream-defining properties (AverageBitRate, MaxKeyFrameInterval,
 * ExpectedFrameRate, Quality, AllowFrameReordering, ColorPrimaries, TransferFunction, YCbCrMatrix)
 * are deliberately NOT in this list.
 */
static inline bool
vayu_i16_replay_is_hw_only_prop(const char *prop_key)
{
	static const char *const hw_only[] = {
		"RequireHardwareAcceleratedVideoEncoder",
		"EnableHardwareAcceleratedVideoEncoder",
		"UsingHardwareAcceleratedVideoEncoder",
		"RealTime",
		"ProfileLevel",
		"MaxFrameDelayCount",
		"AverageNonDroppableFrameRate",
		"MaximizePowerEfficiency",
		"AllowOpenGOP",
		"H264EntropyMode",
		"BaseLayerFrameRateFraction",
		"Priority",
		"HDRMetadataInsertionMode",
		"PreserveDynamicHDRMetadata",
		"ReferenceBufferCount",
		"EncoderID",
	};
	size_t i;

	if (prop_key == NULL || prop_key[0] == '\0') return false;
	for (i = 0; i < sizeof(hw_only) / sizeof(hw_only[0]); i++) {
		if (vayu_i16_casecmp(prop_key, hw_only[i]) == 0) {
			return true;
		}
	}
	return false;
}

/*
 * Softening policy for iOS 16.5 replayd & mediaserverd:
 *   - Softens BOTH -12100 (Fig) AND -12900 (kVTPropertyNotSupportedErr) ONLY on a software session
 *     and ONLY when the caller has already verified `vayu_i16_replay_is_hw_only_prop(key)`.
 *   - NEVER softens allocation (-12104/-12904), invalid-session (-12103/-12903), parameter
 *     (-12102/-12902), missing-encoder (-12908), malfunction (-12912), or >= 0.
 */
static inline bool
vayu_i16_replay_should_soften_status(int32_t osstatus, int is_sw_session,
    const struct vayu_i16_replay_cfg *cfg)
{
	if (is_sw_session == 0) {
		return false;
	}
	if (osstatus == VAYU_FIG_ERR_PROPERTY_NOT_SUPPORTED) {
		return true;
	}
	if (osstatus == VAYU_VT_ERR_PROPERTY_NOT_SUPPORTED) {
		return cfg == NULL || cfg->soften_12900 != 0;
	}
	return false;
}

/*
 * Codec fallback policy: when an 'avc1' (H.264) session creation fails because vayu has no H.264
 * encoder (hardware AVE absent, no SW H.264 encoder shipped), retry as 'hvc1' (VCPHEVC).
 */
static inline bool
vayu_i16_replay_should_fallback_codec(int32_t osstatus, uint32_t codec_fourcc,
    const struct vayu_i16_replay_cfg *cfg)
{
	if (cfg == NULL || cfg->enc == 0 || cfg->hevc_fallback == 0) {
		return false;
	}
	if (codec_fourcc != VAYU_FOURCC_AVC1) {
		return false;
	}
	switch (osstatus) {
	case VAYU_VT_ERR_COULD_NOT_FIND_ENCODER:
	case VAYU_VT_ERR_COULD_NOT_CREATE_INSTANCE:
	case VAYU_VT_ERR_PROPERTY_NOT_SUPPORTED:
	case VAYU_FIG_ERR_PROPERTY_NOT_SUPPORTED:
	case VAYU_VT_ERR_PARAMETER:
		return true;
	default:
		return false;
	}
}

/*
 * AVAssetWriterInput outputSettings sanitizer policy:
 *   - Rewrites AVVideoCodecKey "avc1" -> "hvc1" when cfg->hevc_fallback is enabled.
 *   - Aligns odd positive width/height down to even (>= 2) so VCPHEVC never rejects odd crops
 *     (e.g. odd status-bar or aspect-scaled ReplayKit surfaces).
 *   - Strips H.264-specific compression keys (ProfileLevel when H264_* or after codec rewrite,
 *     H264EntropyMode) and hardware-only encoder flags that cause AVAssetWriterInput to throw
 *     or fail with -12900/-12902 before VideoToolbox starts.
 */
struct vayu_aw_sanitize_plan {
	bool rewrite_codec_to_hevc;
	bool adjust_width;
	bool adjust_height;
	int32_t out_width;
	int32_t out_height;
};

static inline bool
vayu_aw_plan_sanitize(const char *codec_str, int32_t width, int32_t height,
    const struct vayu_i16_replay_cfg *cfg, struct vayu_aw_sanitize_plan *plan)
{
	if (plan == NULL) return false;
	memset(plan, 0, sizeof(*plan));
	plan->out_width = width;
	plan->out_height = height;

	if (cfg == NULL || cfg->enc == 0 || cfg->sanitize_writer == 0) {
		return false;
	}
	if (cfg->hevc_fallback != 0 && codec_str != NULL &&
	    vayu_i16_casecmp(codec_str, "avc1") == 0) {
		plan->rewrite_codec_to_hevc = true;
	}
	if (width > 2 && (width & 1) != 0) {
		plan->out_width = width & ~1;
		plan->adjust_width = true;
	}
	if (height > 2 && (height & 1) != 0) {
		plan->out_height = height & ~1;
		plan->adjust_height = true;
	}
	return plan->rewrite_codec_to_hevc || plan->adjust_width || plan->adjust_height;
}

static inline bool
vayu_aw_should_strip_comp_prop(const char *prop_key, const char *prop_str_val,
    bool codec_is_hevc)
{
	if (prop_key == NULL || prop_key[0] == '\0') return false;

	if (vayu_i16_casecmp(prop_key, "H264EntropyMode") == 0) {
		return codec_is_hevc;
	}
	if (vayu_i16_casecmp(prop_key, "ProfileLevel") == 0) {
		if (!codec_is_hevc) return false;
		/* Strip any H264_* profile level (or any profile level on SW VCPHEVC) */
		if (prop_str_val == NULL || vayu_i16_strstr(prop_str_val, "H264") != NULL ||
		    vayu_i16_strstr(prop_str_val, "HEVC") != NULL) {
			return true;
		}
		return true;
	}
	if (vayu_i16_casecmp(prop_key, "RequireHardwareAcceleratedVideoEncoder") == 0 ||
	    vayu_i16_casecmp(prop_key, "EnableHardwareAcceleratedVideoEncoder") == 0 ||
	    vayu_i16_casecmp(prop_key, "MaximizePowerEfficiency") == 0 ||
	    vayu_i16_casecmp(prop_key, "AllowOpenGOP") == 0 ||
	    vayu_i16_casecmp(prop_key, "BaseLayerFrameRateFraction") == 0) {
		return true;
	}
	return false;
}

/* ---- 4. Camera.app 0.5x <-> 1x DualWide & FigCaptureSynchronizedStreamsGroup handoff ----------- */

enum vayu_cam_05x_action {
	VAYU_CAM_05X_NOOP = 0,         /* keep current sensor */
	VAYU_CAM_05X_SWITCH_TO_WIDE,   /* switch kernel sensor to 1 (IMX582) */
	VAYU_CAM_05X_SWITCH_TO_UW,     /* switch kernel sensor to 3 (OV8856) */
	VAYU_CAM_05X_DEBOUNCED,        /* suppressed rapid bounce inside cooldown window */
	VAYU_CAM_05X_IGNORED_NON_REAR, /* front camera (sensor 2) or invalid sensor untouched */
};

struct vayu_cam_05x_state {
	bool     dualwide_active;
	int      active_sensor;       /* 1 (IMX582 Wide) or 3 (OV8856 UW) */
	float    last_device_zoom;    /* virtual DualWide zoom: 1.0 = 0.5x UI, 2.0 = 1x UI */
	uint64_t last_switch_ms;
	uint32_t switches;
	uint32_t debounced_count;
};

static inline void
vayu_cam_05x_init(struct vayu_cam_05x_state *st, bool dualwide, int initial_sensor)
{
	if (st == NULL) return;
	memset(st, 0, sizeof(*st));
	st->dualwide_active = dualwide;
	if (initial_sensor == VAYU_CAM_SENSOR_UW_OV8856) {
		st->active_sensor = VAYU_CAM_SENSOR_UW_OV8856;
		st->last_device_zoom = VAYU_CAM_BASE_ZOOM_UW;
	} else {
		st->active_sensor = VAYU_CAM_SENSOR_WIDE_IMX582;
		st->last_device_zoom = VAYU_CAM_BASE_ZOOM_WIDE;
	}
}

/*
 * Convert DualWide virtual device zoom (1.0 = 0.5x UW, 2.0 = 1x Wide) to the optical-normalized
 * digital crop factor applied to the active sensor's frames.
 * Prevents double-zooming IMX582 at 1x (virtual 2.0 / base 2.0 = 1.0x optical crop!).
 */
static inline float
vayu_cam_05x_digital_zoom(float device_zoom, int sensor, bool dualwide_active)
{
	float base = 1.0f;
	float z;

	if (device_zoom < 1.0f) device_zoom = 1.0f;
	if (dualwide_active && sensor == VAYU_CAM_SENSOR_WIDE_IMX582) {
		base = VAYU_CAM_BASE_ZOOM_WIDE;
	}
	z = device_zoom / base;
	if (z < 1.0f) z = 1.0f;
	if (z > VAYU_CAM_MAX_DIGITAL_ZOOM) z = VAYU_CAM_MAX_DIGITAL_ZOOM;
	return z;
}

/*
 * Decide whether a DualWide ZoomFactor update should hand off between IMX582 (1) and OV8856 (3).
 * Uses hysteresis [1.65, 1.90] + 120 ms cooldown for pinch zoom, while honoring exact 0.5x (<=1.05)
 * and 1x (>=1.95) button snaps cleanly.
 */
static inline enum vayu_cam_05x_action
vayu_cam_05x_on_zoom(struct vayu_cam_05x_state *st, int stream_sensor, float device_zoom,
    uint64_t now_ms, float *digital_zoom_out)
{
	int target;
	bool is_snap;

	if (st == NULL) return VAYU_CAM_05X_NOOP;
	if (stream_sensor != VAYU_CAM_SENSOR_WIDE_IMX582 &&
	    stream_sensor != VAYU_CAM_SENSOR_UW_OV8856) {
		if (digital_zoom_out != NULL) {
			*digital_zoom_out = device_zoom < 1.0f ? 1.0f :
			    (device_zoom > VAYU_CAM_MAX_DIGITAL_ZOOM ? VAYU_CAM_MAX_DIGITAL_ZOOM : device_zoom);
		}
		return VAYU_CAM_05X_IGNORED_NON_REAR;
	}
	if (device_zoom < 1.0f) device_zoom = 1.0f;
	st->last_device_zoom = device_zoom;

	if (!st->dualwide_active) {
		if (digital_zoom_out != NULL) {
			*digital_zoom_out = vayu_cam_05x_digital_zoom(device_zoom, stream_sensor, false);
		}
		return VAYU_CAM_05X_NOOP;
	}

	target = st->active_sensor;
	is_snap = false;
	if (device_zoom <= VAYU_CAM_SNAP_UW_MAX) {
		target = VAYU_CAM_SENSOR_UW_OV8856;
		is_snap = true;
	} else if (device_zoom >= VAYU_CAM_SNAP_WIDE_MIN) {
		target = VAYU_CAM_SENSOR_WIDE_IMX582;
		is_snap = true;
	} else if (st->active_sensor == VAYU_CAM_SENSOR_WIDE_IMX582 &&
	    device_zoom < VAYU_CAM_HYST_WIDE_TO_UW) {
		target = VAYU_CAM_SENSOR_UW_OV8856;
	} else if (st->active_sensor == VAYU_CAM_SENSOR_UW_OV8856 &&
	    device_zoom >= VAYU_CAM_HYST_UW_TO_WIDE) {
		target = VAYU_CAM_SENSOR_WIDE_IMX582;
	}

	if (target == st->active_sensor) {
		if (digital_zoom_out != NULL) {
			*digital_zoom_out = vayu_cam_05x_digital_zoom(device_zoom, st->active_sensor, true);
		}
		return VAYU_CAM_05X_NOOP;
	}

	/* Cooldown only applies to mid-band pinch transitions; explicit 0.5x/1x snaps go immediately */
	if (!is_snap && st->switches > 0 && now_ms >= st->last_switch_ms &&
	    (now_ms - st->last_switch_ms) < VAYU_CAM_SWITCH_COOLDOWN_MS) {
		st->debounced_count++;
		if (digital_zoom_out != NULL) {
			*digital_zoom_out = vayu_cam_05x_digital_zoom(device_zoom, st->active_sensor, true);
		}
		return VAYU_CAM_05X_DEBOUNCED;
	}

	st->active_sensor = target;
	st->last_switch_ms = now_ms;
	st->switches++;
	if (digital_zoom_out != NULL) {
		*digital_zoom_out = vayu_cam_05x_digital_zoom(device_zoom, st->active_sensor, true);
	}
	return (target == VAYU_CAM_SENSOR_UW_OV8856) ?
	    VAYU_CAM_05X_SWITCH_TO_UW : VAYU_CAM_05X_SWITCH_TO_WIDE;
}

/*
 * Handle FigCaptureSynchronizedStreamsGroup ActiveStreams & MasterConfiguration updates.
 * - Single active stream (Wide XOR UW): immediate handoff to that sensor.
 * - Two active streams (overlap during Camera.app transition): defer to MasterConfiguration port
 *   (`master_sensor`), never dropping the session.
 */
static inline enum vayu_cam_05x_action
vayu_cam_05x_on_sync_group(struct vayu_cam_05x_state *st, bool has_wide, bool has_uw,
    int master_sensor, uint64_t now_ms)
{
	int target;

	if (st == NULL) return VAYU_CAM_05X_NOOP;
	if (!has_wide && !has_uw) {
		return VAYU_CAM_05X_NOOP;
	}
	if (has_wide && !has_uw) {
		target = VAYU_CAM_SENSOR_WIDE_IMX582;
	} else if (has_uw && !has_wide) {
		target = VAYU_CAM_SENSOR_UW_OV8856;
	} else {
		/* Both active during overlap: follow explicit MasterConfiguration */
		if (master_sensor == VAYU_CAM_SENSOR_WIDE_IMX582 ||
		    master_sensor == VAYU_CAM_SENSOR_UW_OV8856) {
			target = master_sensor;
		} else {
			return VAYU_CAM_05X_NOOP;
		}
	}

	if (target == st->active_sensor) {
		return VAYU_CAM_05X_NOOP;
	}
	st->active_sensor = target;
	st->last_switch_ms = now_ms;
	st->switches++;
	return (target == VAYU_CAM_SENSOR_UW_OV8856) ?
	    VAYU_CAM_05X_SWITCH_TO_UW : VAYU_CAM_05X_SWITCH_TO_WIDE;
}

/* ---- 5. Live Photo BWIrisStagingNode PTS/audio pairing & valve recovery ------------------------ */

enum vayu_iris_pair_status {
	VAYU_IRIS_PAIR_OK = 0,
	VAYU_IRIS_PAIR_NEED_AUDIO_PRIME,   /* video running >=15 frames, 0 audio -> prime silence */
	VAYU_IRIS_PAIR_AV_SKEW_HIGH,       /* |video_pts - audio_pts| > 1.5 s */
	VAYU_IRIS_PAIR_CLOCK_MISMATCH,     /* |video_pts - audio_pts| > 10 s (wrong clock base!) */
	VAYU_IRIS_PAIR_NON_MONOTONIC_PTS,  /* PTS went backwards or stalled */
};

enum vayu_iris_enqueue_recovery {
	VAYU_IRIS_ENQ_OK = 0,
	VAYU_IRIS_ENQ_REOPEN_VALVE,
	VAYU_IRIS_ENQ_CLEAR_DRAIN,
	VAYU_IRIS_ENQ_SYNC_OPENER_ID,
	VAYU_IRIS_ENQ_ABORT_FINISHING,
	VAYU_IRIS_ENQ_PASSTHROUGH,
};

struct vayu_iris_pair_state {
	bool     have_video;
	bool     have_audio;
	uint64_t last_video_pts_ns;
	uint64_t last_audio_pts_ns;
	uint32_t video_frames;
	uint32_t audio_buffers;
	uint32_t non_mono_drops;
	uint64_t max_av_skew_ns;
};

static inline void
vayu_iris_pair_init(struct vayu_iris_pair_state *st)
{
	if (st != NULL) {
		memset(st, 0, sizeof(*st));
	}
}

static inline enum vayu_iris_pair_status
vayu_iris_pair_check_skew(struct vayu_iris_pair_state *st)
{
	uint64_t skew;

	if (!st->have_video || !st->have_audio) {
		if (st->video_frames >= VAYU_IRIS_AUDIO_STARVE_FRAMES && !st->have_audio) {
			return VAYU_IRIS_PAIR_NEED_AUDIO_PRIME;
		}
		return VAYU_IRIS_PAIR_OK;
	}
	skew = (st->last_video_pts_ns >= st->last_audio_pts_ns) ?
	    (st->last_video_pts_ns - st->last_audio_pts_ns) :
	    (st->last_audio_pts_ns - st->last_video_pts_ns);
	if (skew > st->max_av_skew_ns) {
		st->max_av_skew_ns = skew;
	}
	if (skew > VAYU_IRIS_CLOCK_MISMATCH_NS) {
		return VAYU_IRIS_PAIR_CLOCK_MISMATCH;
	}
	if (skew > VAYU_IRIS_MAX_AV_SKEW_NS) {
		return VAYU_IRIS_PAIR_AV_SKEW_HIGH;
	}
	return VAYU_IRIS_PAIR_OK;
}

static inline enum vayu_iris_pair_status
vayu_iris_pair_on_video(struct vayu_iris_pair_state *st, uint64_t pts_ns)
{
	if (st == NULL) return VAYU_IRIS_PAIR_OK;
	if (st->have_video && pts_ns <= st->last_video_pts_ns) {
		st->non_mono_drops++;
		return VAYU_IRIS_PAIR_NON_MONOTONIC_PTS;
	}
	st->have_video = true;
	st->last_video_pts_ns = pts_ns;
	st->video_frames++;
	return vayu_iris_pair_check_skew(st);
}

static inline enum vayu_iris_pair_status
vayu_iris_pair_on_audio(struct vayu_iris_pair_state *st, uint64_t pts_ns)
{
	if (st == NULL) return VAYU_IRIS_PAIR_OK;
	if (st->have_audio && pts_ns <= st->last_audio_pts_ns) {
		st->non_mono_drops++;
		return VAYU_IRIS_PAIR_NON_MONOTONIC_PTS;
	}
	st->have_audio = true;
	st->last_audio_pts_ns = pts_ns;
	st->audio_buffers++;
	return vayu_iris_pair_check_skew(st);
}

static inline enum vayu_iris_enqueue_recovery
vayu_iris_eval_enqueue(bool valve_open, bool finishing, bool draining,
    int64_t opener_id, int64_t settings_id, int orig_rc, int attempt)
{
	if (orig_rc == 0) return VAYU_IRIS_ENQ_OK;
	if (attempt >= 2) return VAYU_IRIS_ENQ_PASSTHROUGH;
	if (finishing) return VAYU_IRIS_ENQ_ABORT_FINISHING;

	if (orig_rc == VAYU_IRIS_ERR_VALVE_CLOSED) {
		if (draining) return VAYU_IRIS_ENQ_CLEAR_DRAIN;
		if (!valve_open) return VAYU_IRIS_ENQ_REOPEN_VALVE;
		return VAYU_IRIS_ENQ_PASSTHROUGH;
	}
	if (orig_rc == VAYU_IRIS_ERR_STALE_OPENER_ID) {
		if (settings_id >= 0 && settings_id < opener_id) {
			return VAYU_IRIS_ENQ_SYNC_OPENER_ID;
		}
		return VAYU_IRIS_ENQ_PASSTHROUGH;
	}
	return VAYU_IRIS_ENQ_PASSTHROUGH;
}

static inline int
vayu_iris_resolve_still_format(int asked_format, int forced_photo_format,
    int movie_mode, bool iris_harden)
{
	if (forced_photo_format < 0) {
		return asked_format;
	}
	if (iris_harden && forced_photo_format == 0 && movie_mode > 0) {
		return (int)VAYU_FOURCC_JPEG;
	}
	return forced_photo_format;
}

#endif /* VAYU_I16_REPLAY_CAM_LOGIC_H */
