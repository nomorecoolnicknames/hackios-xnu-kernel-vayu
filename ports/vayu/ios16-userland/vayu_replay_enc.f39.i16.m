/*
 * vayu_replay_enc.f39.i16.m — Clean arm64 (non-arm64e) iOS 16.5 libhakios-replay.dylib (Round f39).
 *
 * Makes native Control Center / ReplayKit screen recording (`ScreenRecording_*.MP4` ->
 * `/var/mobile/Media/DCIM/100APPLE/`) work 100% end-to-end on POCO X3 Pro (vayu, SM8150, iOS 16.5):
 *
 *   1. Reads `kern.bootargs` into an 8192-byte buffer (never truncates long tri-boot cmdlines).
 *      Strictly inert unless `vayu_replay_enc=1` or umbrella `vayu_f39=1` (with `vayu_replay_enc!=0`).
 *   2. Configures `com.apple.VideoProcessing` (`threading="auto"`, `max-threads="<N>"` as CFString)
 *      and registers `/System/Library/VideoCodecs/VCPHEVC.videocodec` (`HEVCVideoEncoder_CreateInstance`)
 *      with `VTRegisterVideoEncoderWithInfo` for `'hvc1'` (`hardware=false`).
 *   3. Hooks VideoToolbox via safe 16-byte arm64 prologue islands (fresh RW->RX page per hook,
 *      own-image guard, `VM_PROT_COPY` on shared-cache pages):
 *        - `VTCompressionSessionCreate`
 *        - `VTCompressionSessionCreateWithOptions` (with TLS re-entrancy guard against Create->CreateWithOptions)
 *        - `VTSessionSetProperty` (softens -12100 AND -12900 on HW-only tuning keys for SW sessions)
 *        - `VTSessionSetProperties` (plural batch dictionary: filters HW-only keys & retries per-key
 *          so a single unsupported tuning key never aborts bitrate/fps/color setup!)
 *   4. Swizzles `AVAssetWriterInput` (`initWithMediaType:outputSettings:` and
 *      `initWithMediaType:outputSettings:sourceFormatHint:`) at runtime via ObjC runtime (no link-time
 *      AVFoundation dependency, zero ldid entitlement issues!) to sanitize `outputSettings`:
 *        - Rewrites `AVVideoCodecKey` `"avc1"` -> `"hvc1"` when `hevc_fallback=1`
 *        - Aligns odd width/height to even (>= 2)
 *        - Strips H.264-only `ProfileLevel` / `H264EntropyMode` and HW-only compression keys
 *
 * Build (macbuild / Linux clang + iOS 16 SDK, pure arm64, ad-hoc signed with ldid -S):
 *   clang -arch arm64 -dynamiclib -fobjc-arc \
 *         -miphoneos-version-min=16.0 -isysroot <iPhoneOS16.5.sdk> \
 *         -install_name /redwood/lib/libhakios-replay.dylib \
 *         -framework Foundation -framework CoreFoundation -framework VideoToolbox \
 *         -framework CoreMedia -framework CoreVideo -lobjc \
 *         -I . vayu_replay_enc.f39.i16.m -o libhakios-replay.dylib
 *   ldid -S libhakios-replay.dylib
 */

#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/vm_param.h>
#include <mach/vm_prot.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "vayu_i16_replay_cam_logic.h"

#define VAYU_LOG_PATH             "/private/var/tmp/vayu-replay-i16.log"
#define VAYU_VIDEOTOOLBOX_PATH    "/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox"
#define VAYU_HEVC_CODEC_PATH      "/System/Library/VideoCodecs/VCPHEVC.videocodec"
#define VAYU_HEVC_CREATE_SYM      "HEVCVideoEncoder_CreateInstance"
#define VAYU_HEVC_ENCODER_ID      "com.apple.videotoolbox.videoencoder.hevc.vcp"
#define VAYU_SESSION_SLOTS        64

/* Minimal ARM64 (non-arm64e) 16-byte branch prologue verifier & encoder (matches vayu_mg27_prologue.h) */
#define VAYU_ARM64_LDR_X16_8      0x58000050u /* ldr x16, #8 */
#define VAYU_ARM64_BR_X16         0xD61F0200u /* br  x16     */
#define VAYU_PATCH_WORDS          4u
#define VAYU_PATCH_BYTES          16u

static inline bool
vayu_arm64_ends(uint32_t w)
{
	return (w & 0xFFFFFC1Fu) == 0xD65F0000u || /* ret [xN] */
	       (w & 0xFFFFFC1Fu) == 0xD61F0000u || /* br  xN   */
	       (w & 0xFC000000u) == 0x14000000u;   /* b   imm  */
}

static inline bool
vayu_arm64_is_pc_relative(uint32_t w)
{
	/* Reject ADRP / ADR / LDR (literal) / B.cond / CBZ / CBNZ / TBZ / TBNZ / BL inside copied 16B */
	if ((w & 0x1F000000u) == 0x10000000u) return true; /* ADR / ADRP */
	if ((w & 0x3B000000u) == 0x18000000u) return true; /* LDR literal */
	if ((w & 0xFF000010u) == 0x54000000u) return true; /* B.cond */
	if ((w & 0x7E000000u) == 0x34000000u) return true; /* CBZ / CBNZ */
	if ((w & 0x7E000000u) == 0x36000000u) return true; /* TBZ / TBNZ */
	if ((w & 0xFC000000u) == 0x94000000u) return true; /* BL */
	return false;
}

static inline bool
vayu_arm64_can_patch(const uint32_t *at, uint32_t saved[VAYU_PATCH_WORDS], const char **why)
{
	uint32_t i;

	if (at == NULL) {
		if (why) *why = "null target";
		return false;
	}
	if (at[0] == VAYU_ARM64_LDR_X16_8 && at[1] == VAYU_ARM64_BR_X16) {
		if (why) *why = "already patched";
		return false;
	}
	/* Accept standard arm64 function prologues: stp x29,x30,[sp,#imm]!, sub sp,sp,#imm, nop, pac/bti */
	{
		uint32_t w0 = at[0];
		bool ok0 = ((w0 & 0xFFC07FFFu) == 0xA9807BFDu) ||                      /* stp fp,lr,[sp,#imm]! */
		           ((w0 & 0xFFC003FFu) == 0xD10003FFu && ((w0 >> 10) & 0xFFFu) != 0) || /* sub sp,sp,#imm */
		           ((w0 & 0xFFC003E0u) == 0xA98003E0u) ||                      /* stp xN,xM,[sp,#imm]! */
		           (w0 == 0xD503201Fu) ||                                      /* nop */
		           (w0 == 0xD503237Fu || w0 == 0xD503233Fu) ||                 /* pacibsp / paciasp */
		           (w0 == 0xD503241Fu || w0 == 0xD503245Fu || w0 == 0xD503249Fu || w0 == 0xD50324DFu);
		if (!ok0) {
			if (why) *why = "unrecognized arm64 prologue";
			return false;
		}
	}
	for (i = 0; i < VAYU_PATCH_WORDS; i++) {
		if (i > 0 && vayu_arm64_ends(at[i])) {
			if (why) *why = "function ends inside 16 bytes";
			return false;
		}
		if (vayu_arm64_is_pc_relative(at[i])) {
			if (why) *why = "PC-relative instruction inside prologue";
			return false;
		}
		saved[i] = at[i];
	}
	if (why) *why = "arm64 prologue OK";
	return true;
}

static inline void
vayu_arm64_encode_branch(uint64_t target, uint32_t words[VAYU_PATCH_WORDS])
{
	words[0] = VAYU_ARM64_LDR_X16_8;
	words[1] = VAYU_ARM64_BR_X16;
	words[2] = (uint32_t)(target & 0xFFFFFFFFu);
	words[3] = (uint32_t)((target >> 32) & 0xFFFFFFFFu);
}

/* ---- Function pointer types -------------------------------------------------------------------- */

typedef int32_t (*vayu_register_encoder_fn)(uint32_t codec_type, CFDictionaryRef info, void *create);

typedef OSStatus (*vayu_vt_create_fn)(
    CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    VTCompressionSessionRef *session_out);

typedef OSStatus (*vayu_vt_create_opts_fn)(
    CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    CFDictionaryRef options, VTCompressionSessionRef *session_out);

typedef OSStatus (*vayu_vt_set_prop_fn)(VTSessionRef session, CFStringRef key, CFTypeRef value);
typedef OSStatus (*vayu_vt_set_props_fn)(VTSessionRef session, CFDictionaryRef prop_dict);

/* ---- Globals ----------------------------------------------------------------------------------- */

static struct vayu_i16_replay_cfg vayu_cfg;
static int vayu_log_fd = -1;
static size_t vayu_page_size;
static uintptr_t vayu_own_image;

static vayu_vt_create_fn      vayu_orig_create;
static vayu_vt_create_opts_fn vayu_orig_create_opts;
static vayu_vt_set_prop_fn    vayu_orig_set_prop;
static vayu_vt_set_props_fn   vayu_orig_set_props;

static _Thread_local int vayu_in_vt_create;

static struct {
	VTSessionRef session;
	int software;
} vayu_sessions[VAYU_SESSION_SLOTS];
static size_t vayu_session_cursor;
static pthread_mutex_t vayu_session_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- Logging ----------------------------------------------------------------------------------- */

static void
vayu_log_open(void)
{
	if (vayu_log_fd < 0) {
		vayu_log_fd = open(VAYU_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
		if (vayu_log_fd >= 0) {
			(void)fchmod(vayu_log_fd, 0666);
		}
	}
}

static void
vayu_log(const char *fmt, ...)
{
	char line[1024];
	int n1, n2;
	size_t total;
	va_list ap;

	if (vayu_log_fd < 0) return;
	n1 = snprintf(line, sizeof(line), "vayu-replay-i16[%d]: ", (int)getpid());
	if (n1 < 0 || (size_t)n1 >= sizeof(line) - 2) return;
	va_start(ap, fmt);
	n2 = vsnprintf(line + n1, sizeof(line) - (size_t)n1 - 1, fmt, ap);
	va_end(ap);
	if (n2 < 0) return;
	total = (size_t)n1 + (size_t)n2;
	if (total >= sizeof(line) - 1) total = sizeof(line) - 2;
	line[total++] = '\n';
	(void)write(vayu_log_fd, line, total);
}

static const char *
vayu_fourcc(uint32_t c, char buf[8])
{
	buf[0] = (char)((c >> 24) & 0xFF);
	buf[1] = (char)((c >> 16) & 0xFF);
	buf[2] = (char)((c >> 8) & 0xFF);
	buf[3] = (char)(c & 0xFF);
	buf[4] = '\0';
	return buf;
}

static const char *
vayu_cfstr_text(CFTypeRef key, char *buf, size_t cap)
{
	if (key == NULL || CFGetTypeID(key) != CFStringGetTypeID() ||
	    !CFStringGetCString((CFStringRef)key, buf, (CFIndex)cap, kCFStringEncodingUTF8)) {
		snprintf(buf, cap, "?");
	}
	return buf;
}

/* ---- Session tracking -------------------------------------------------------------------------- */

static void
vayu_session_note(VTSessionRef session, int software)
{
	size_t i;
	if (session == NULL) return;
	pthread_mutex_lock(&vayu_session_lock);
	for (i = 0; i < VAYU_SESSION_SLOTS; i++) {
		if (vayu_sessions[i].session == session) {
			vayu_sessions[i].software = software;
			pthread_mutex_unlock(&vayu_session_lock);
			return;
		}
	}
	vayu_sessions[vayu_session_cursor].session = session;
	vayu_sessions[vayu_session_cursor].software = software;
	vayu_session_cursor = (vayu_session_cursor + 1) % VAYU_SESSION_SLOTS;
	pthread_mutex_unlock(&vayu_session_lock);
}

static int
vayu_session_is_software(VTSessionRef session)
{
	size_t i;
	int known = -1;
	CFTypeRef hw = NULL;
	OSStatus rc;

	if (session == NULL) return 0;
	pthread_mutex_lock(&vayu_session_lock);
	for (i = 0; i < VAYU_SESSION_SLOTS; i++) {
		if (vayu_sessions[i].session == session) {
			known = vayu_sessions[i].software;
			break;
		}
	}
	pthread_mutex_unlock(&vayu_session_lock);
	if (known >= 0) return known;

	/* Lazy detection for sessions created before hooks or via private paths */
	rc = VTSessionCopyProperty(session, CFSTR("UsingHardwareAcceleratedVideoEncoder"),
	    kCFAllocatorDefault, &hw);
	if (rc == noErr && hw != NULL && CFGetTypeID(hw) == CFBooleanGetTypeID()) {
		known = CFBooleanGetValue((CFBooleanRef)hw) ? 0 : 1;
	} else {
		/* On vayu (no Apple AVE), unsupported query means software encoder */
		known = 1;
	}
	if (hw != NULL) CFRelease(hw);
	vayu_session_note(session, known);
	return known;
}

/* ---- 1. VideoProcessing preferences & VCPHEVC registration ------------------------------------- */

static void
vayu_write_vp_prefs(int threads)
{
	char digits[16];
	CFStringRef app_id = CFSTR("com.apple.VideoProcessing");
	CFStringRef max_th;

	snprintf(digits, sizeof(digits), "%d", vayu_i16_clamp_threads(threads));
	max_th = CFStringCreateWithCString(kCFAllocatorDefault, digits, kCFStringEncodingUTF8);
	if (max_th == NULL) return;

	CFPreferencesSetAppValue(CFSTR("threading"), CFSTR("auto"), app_id);
	CFPreferencesSetAppValue(CFSTR("max-threads"), max_th, app_id);
	CFPreferencesAppSynchronize(app_id);
	CFRelease(max_th);
	vayu_log("prefs: com.apple.VideoProcessing threading=auto max-threads=\"%s\"", digits);
}

static void
vayu_register_vcphevc(void)
{
	void *codec = dlopen(VAYU_HEVC_CODEC_PATH, RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen(VAYU_VIDEOTOOLBOX_PATH, RTLD_NOW | RTLD_GLOBAL);
	void *create_fn = codec != NULL ? dlsym(codec, VAYU_HEVC_CREATE_SYM) : NULL;
	vayu_register_encoder_fn reg_fn = vt != NULL ?
	    (vayu_register_encoder_fn)dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hw_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	CFDictionaryRef info;
	int32_t rc;

	if (create_fn == NULL || reg_fn == NULL || id_key == NULL || name_key == NULL || hw_key == NULL) {
		vayu_log("hevc: register skipped (codec=%p create=%p reg=%p)", codec, create_fn, (void *)reg_fn);
		return;
	}
	const void *keys[3] = { *id_key, *name_key, *hw_key };
	const void *vals[3] = { CFSTR(VAYU_HEVC_ENCODER_ID), CFSTR("HEVC (VCPHEVC, software)"), kCFBooleanFalse };
	info = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (info == NULL) return;
	rc = reg_fn(VAYU_FOURCC_HVC1, info, create_fn);
	CFRelease(info);
	vayu_log("hevc: VCPHEVC.videocodec registered for 'hvc1' (rc=%d)", (int)rc);
}

/* ---- 2. VideoToolbox hooks --------------------------------------------------------------------- */

static CFMutableDictionaryRef
vayu_clean_encoder_spec(CFDictionaryRef spec, int *removed_out)
{
	CFMutableDictionaryRef copy = NULL;
	CFIndex count, i;
	const void **keys;
	const void **vals;

	*removed_out = 0;
	if (spec == NULL) return NULL;
	count = CFDictionaryGetCount(spec);
	if (count <= 0) return NULL;

	keys = (const void **)calloc((size_t)count, sizeof(*keys));
	vals = (const void **)calloc((size_t)count, sizeof(*vals));
	if (keys == NULL || vals == NULL) {
		free((void *)keys);
		free((void *)vals);
		return NULL;
	}
	CFDictionaryGetKeysAndValues(spec, keys, vals);
	for (i = 0; i < count; i++) {
		char kbuf[128], vbuf[160];
		bool drop = false;

		if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) continue;
		vayu_cfstr_text(keys[i], kbuf, sizeof(kbuf));
		if (vayu_i16_replay_is_hw_spec_key(kbuf)) {
			drop = true;
		} else if (vayu_i16_casecmp(kbuf, "EncoderID") == 0 && vals[i] != NULL &&
		    CFGetTypeID(vals[i]) == CFStringGetTypeID()) {
			vayu_cfstr_text(vals[i], vbuf, sizeof(vbuf));
			if (vayu_i16_replay_is_hw_encoder_id(vbuf)) {
				drop = true;
			}
		}
		if (!drop) continue;
		if (copy == NULL) {
			copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, count + 1, spec);
			if (copy == NULL) break;
		}
		CFDictionaryRemoveValue(copy, keys[i]);
		(*removed_out)++;
	}
	/* Explicitly nudge VideoToolbox away from non-existent hardware AVE */
	if (copy != NULL) {
		CFDictionarySetValue(copy, CFSTR("EnableHardwareAcceleratedVideoEncoder"), kCFBooleanFalse);
	}
	free((void *)keys);
	free((void *)vals);
	return copy;
}

static OSStatus
vayu_hook_set_property(VTSessionRef session, CFStringRef key, CFTypeRef value)
{
	char kbuf[128];
	const char *ktext;
	int sw;
	OSStatus rc;

	if (vayu_orig_set_prop == NULL) return VAYU_VT_ERR_INVALID_SESSION;
	ktext = vayu_cfstr_text((CFTypeRef)key, kbuf, sizeof(kbuf));
	sw = vayu_session_is_software(session);
	rc = vayu_orig_set_prop(session, key, value);
	if (rc == noErr) return rc;

	if (sw == 1 && vayu_i16_replay_is_hw_only_prop(ktext) &&
	    vayu_i16_replay_should_soften_status((int32_t)rc, sw, &vayu_cfg)) {
		vayu_log("prop: softened %d -> 0 for SW key %s", (int)rc, ktext);
		return noErr;
	}
	return rc;
}

static OSStatus
vayu_hook_set_properties(VTSessionRef session, CFDictionaryRef prop_dict)
{
	int sw;
	OSStatus rc;
	CFIndex count, i;
	const void **keys;
	const void **vals;
	CFMutableDictionaryRef filtered = NULL;

	if (vayu_orig_set_props == NULL) return VAYU_VT_ERR_INVALID_SESSION;
	sw = vayu_session_is_software(session);
	if (sw == 0 || prop_dict == NULL) {
		return vayu_orig_set_props(session, prop_dict);
	}

	count = CFDictionaryGetCount(prop_dict);
	if (count <= 0) {
		return vayu_orig_set_props(session, prop_dict);
	}

	/* First pass: strip HW-only tuning keys so the batch dict succeeds atomically */
	keys = (const void **)calloc((size_t)count, sizeof(*keys));
	vals = (const void **)calloc((size_t)count, sizeof(*vals));
	if (keys != NULL && vals != NULL) {
		CFDictionaryGetKeysAndValues(prop_dict, keys, vals);
		for (i = 0; i < count; i++) {
			char kbuf[128];
			if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) continue;
			if (vayu_i16_replay_is_hw_only_prop(vayu_cfstr_text(keys[i], kbuf, sizeof(kbuf)))) {
				if (filtered == NULL) {
					filtered = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, count, prop_dict);
					if (filtered == NULL) break;
				}
				CFDictionaryRemoveValue(filtered, keys[i]);
			}
		}
	}

	rc = vayu_orig_set_props(session, filtered != NULL ? (CFDictionaryRef)filtered : prop_dict);
	if (filtered != NULL) CFRelease(filtered);

	/* Second pass: if batch still returned -12100/-12900, apply per-key so valid keys survive */
	if (rc != noErr && vayu_i16_replay_should_soften_status((int32_t)rc, sw, &vayu_cfg) &&
	    keys != NULL && vals != NULL && vayu_orig_set_prop != NULL) {
		OSStatus last_real_err = noErr;
		for (i = 0; i < count; i++) {
			OSStatus krc;
			if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) continue;
			krc = vayu_hook_set_property(session, (CFStringRef)keys[i], (CFTypeRef)vals[i]);
			if (krc != noErr) {
				if (vayu_i16_replay_should_soften_status((int32_t)krc, sw, &vayu_cfg)) {
					char kbuf[128];
					vayu_log("props: per-key softened %d for %s", (int)krc,
					    vayu_cfstr_text(keys[i], kbuf, sizeof(kbuf)));
				} else if (last_real_err == noErr) {
					last_real_err = krc;
				}
			}
		}
		rc = last_real_err;
	}

	free((void *)keys);
	free((void *)vals);
	return rc;
}

static OSStatus
vayu_hook_create(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    VTCompressionSessionRef *session_out)
{
	CFMutableDictionaryRef cleaned;
	CFDictionaryRef spec = encoder_specification;
	OSStatus status, retry;
	char cbuf[8];
	int removed = 0;

	if (vayu_orig_create == NULL) return VAYU_VT_ERR_COULD_NOT_FIND_ENCODER;
	cleaned = vayu_clean_encoder_spec(encoder_specification, &removed);
	if (cleaned != NULL) spec = cleaned;

	vayu_in_vt_create++;
	status = vayu_orig_create(allocator, width, height, codec_type, spec,
	    source_image_buffer_attributes, compressed_data_allocator,
	    output_callback, output_callback_refcon, session_out);
	if (vayu_i16_replay_should_fallback_codec((int32_t)status, (uint32_t)codec_type, &vayu_cfg)) {
		vayu_log("create: '%s' %dx%d failed %d -> retrying as 'hvc1'",
		    vayu_fourcc((uint32_t)codec_type, cbuf), (int)width, (int)height, (int)status);
		retry = vayu_orig_create(allocator, width, height, (CMVideoCodecType)VAYU_FOURCC_HVC1,
		    spec, source_image_buffer_attributes, compressed_data_allocator,
		    output_callback, output_callback_refcon, session_out);
		if (retry == noErr) {
			status = retry;
			codec_type = (CMVideoCodecType)VAYU_FOURCC_HVC1;
			vayu_log("create: 'hvc1' fallback succeeded (%dx%d)", (int)width, (int)height);
		}
	}
	vayu_in_vt_create--;
	if (cleaned != NULL) CFRelease(cleaned);

	if (status == noErr && session_out != NULL && *session_out != NULL) {
		vayu_session_note(*session_out, 1);
		vayu_log("create: '%s' %dx%d ready (sw=1, stripped=%d)",
		    vayu_fourcc((uint32_t)codec_type, cbuf), (int)width, (int)height, removed);
	}
	return status;
}

static OSStatus
vayu_hook_create_opts(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    CFDictionaryRef options, VTCompressionSessionRef *session_out)
{
	CFMutableDictionaryRef cleaned;
	CFDictionaryRef spec = encoder_specification;
	OSStatus status, retry;
	char cbuf[8];
	int removed = 0;

	if (vayu_orig_create_opts == NULL) return VAYU_VT_ERR_COULD_NOT_FIND_ENCODER;
	/* Avoid double-handling when VTCompressionSessionCreate delegates internally */
	if (vayu_in_vt_create > 0) {
		return vayu_orig_create_opts(allocator, width, height, codec_type, encoder_specification,
		    source_image_buffer_attributes, compressed_data_allocator,
		    output_callback, output_callback_refcon, options, session_out);
	}

	cleaned = vayu_clean_encoder_spec(encoder_specification, &removed);
	if (cleaned != NULL) spec = cleaned;

	vayu_in_vt_create++;
	status = vayu_orig_create_opts(allocator, width, height, codec_type, spec,
	    source_image_buffer_attributes, compressed_data_allocator,
	    output_callback, output_callback_refcon, options, session_out);
	if (vayu_i16_replay_should_fallback_codec((int32_t)status, (uint32_t)codec_type, &vayu_cfg)) {
		vayu_log("createOpts: '%s' %dx%d failed %d -> retrying as 'hvc1'",
		    vayu_fourcc((uint32_t)codec_type, cbuf), (int)width, (int)height, (int)status);
		retry = vayu_orig_create_opts(allocator, width, height, (CMVideoCodecType)VAYU_FOURCC_HVC1,
		    spec, source_image_buffer_attributes, compressed_data_allocator,
		    output_callback, output_callback_refcon, options, session_out);
		if (retry == noErr) {
			status = retry;
			codec_type = (CMVideoCodecType)VAYU_FOURCC_HVC1;
			vayu_log("createOpts: 'hvc1' fallback succeeded (%dx%d)", (int)width, (int)height);
		}
	}
	vayu_in_vt_create--;
	if (cleaned != NULL) CFRelease(cleaned);

	if (status == noErr && session_out != NULL && ((uintptr_t)session_out & 7u) == 0 &&
	    *session_out != NULL) {
		vayu_session_note(*session_out, 1);
		vayu_log("createOpts: '%s' %dx%d ready (sw=1, stripped=%d)",
		    vayu_fourcc((uint32_t)codec_type, cbuf), (int)width, (int)height, removed);
	}
	return status;
}

/* ---- 3. AVAssetWriterInput outputSettings sanitizer (runtime ObjC swizzle) --------------------- */

static IMP vayu_orig_awi_init_hint;
static IMP vayu_orig_awi_init;

static NSDictionary *
vayu_sanitize_output_settings(NSDictionary *settings)
{
	NSString *codec_obj;
	NSNumber *w_obj, *h_obj;
	const char *codec_cstr = NULL;
	int32_t width = 0, height = 0;
	struct vayu_aw_sanitize_plan plan;
	NSMutableDictionary *mut = nil;
	NSDictionary *comp;
	bool codec_is_hevc = false;

	if (settings == nil || ![settings isKindOfClass:[NSDictionary class]]) {
		return settings;
	}
	codec_obj = settings[@"AVVideoCodecKey"];
	if ([codec_obj isKindOfClass:[NSString class]]) {
		codec_cstr = [codec_obj UTF8String];
	}
	w_obj = settings[@"AVVideoWidthKey"];
	h_obj = settings[@"AVVideoHeightKey"];
	if ([w_obj isKindOfClass:[NSNumber class]]) width = [w_obj intValue];
	if ([h_obj isKindOfClass:[NSNumber class]]) height = [h_obj intValue];

	(void)vayu_aw_plan_sanitize(codec_cstr, width, height, &vayu_cfg, &plan);
	codec_is_hevc = plan.rewrite_codec_to_hevc ||
	    (codec_cstr != NULL && vayu_i16_casecmp(codec_cstr, "hvc1") == 0);

	if (plan.rewrite_codec_to_hevc || plan.adjust_width || plan.adjust_height) {
		mut = [settings mutableCopy];
		if (plan.rewrite_codec_to_hevc) {
			mut[@"AVVideoCodecKey"] = @"hvc1";
			vayu_log("aw-sanitize: AVVideoCodecKey avc1 -> hvc1");
		}
		if (plan.adjust_width) {
			mut[@"AVVideoWidthKey"] = @(plan.out_width);
			vayu_log("aw-sanitize: AVVideoWidthKey %d -> %d", (int)width, (int)plan.out_width);
		}
		if (plan.adjust_height) {
			mut[@"AVVideoHeightKey"] = @(plan.out_height);
			vayu_log("aw-sanitize: AVVideoHeightKey %d -> %d", (int)height, (int)plan.out_height);
		}
	}

	comp = settings[@"AVVideoCompressionPropertiesKey"];
	if ([comp isKindOfClass:[NSDictionary class]] && comp.count > 0) {
		NSMutableDictionary *cmut = nil;
		for (id k in comp) {
			const char *kstr;
			const char *vstr = NULL;
			id v;
			if (![k isKindOfClass:[NSString class]]) continue;
			kstr = [(NSString *)k UTF8String];
			v = comp[k];
			if ([v isKindOfClass:[NSString class]]) vstr = [(NSString *)v UTF8String];
			if (vayu_aw_should_strip_comp_prop(kstr, vstr, codec_is_hevc)) {
				if (cmut == nil) cmut = [comp mutableCopy];
				[cmut removeObjectForKey:k];
				vayu_log("aw-sanitize: stripped compression key %s", kstr);
			}
		}
		if (cmut != nil) {
			if (mut == nil) mut = [settings mutableCopy];
			mut[@"AVVideoCompressionPropertiesKey"] = [cmut copy];
		}
	}
	return mut != nil ? [mut copy] : settings;
}

static id
vayu_awi_init_with_hint(id self, SEL _cmd, NSString *mediaType, NSDictionary *outputSettings,
    CMFormatDescriptionRef hint)
{
	NSDictionary *clean = outputSettings;
	if (vayu_cfg.sanitize_writer != 0 && mediaType != nil &&
	    [mediaType isEqualToString:@"vide"] && outputSettings != nil) {
		clean = vayu_sanitize_output_settings(outputSettings);
	}
	return ((id (*)(id, SEL, NSString *, NSDictionary *, CMFormatDescriptionRef))
	    vayu_orig_awi_init_hint)(self, _cmd, mediaType, clean, hint);
}

static id
vayu_awi_init(id self, SEL _cmd, NSString *mediaType, NSDictionary *outputSettings)
{
	NSDictionary *clean = outputSettings;
	if (vayu_cfg.sanitize_writer != 0 && mediaType != nil &&
	    [mediaType isEqualToString:@"vide"] && outputSettings != nil) {
		clean = vayu_sanitize_output_settings(outputSettings);
	}
	return ((id (*)(id, SEL, NSString *, NSDictionary *))vayu_orig_awi_init)(
	    self, _cmd, mediaType, clean);
}

static void
vayu_install_avassetwriter_hooks(void)
{
	Class cls;
	Method m1, m2;

	if (vayu_cfg.sanitize_writer == 0) return;
	cls = objc_getClass("AVAssetWriterInput");
	if (cls == Nil) {
		/* Load AVFoundation lazily only if process is replayd/vayu_screenrec */
		(void)dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation",
		    RTLD_LAZY | RTLD_LOCAL);
		cls = objc_getClass("AVAssetWriterInput");
	}
	if (cls == Nil) {
		vayu_log("aw-sanitize: AVAssetWriterInput class absent in this process");
		return;
	}
	m1 = class_getInstanceMethod(cls,
	    sel_registerName("initWithMediaType:outputSettings:sourceFormatHint:"));
	if (m1 != NULL) {
		vayu_orig_awi_init_hint = method_setImplementation(m1, (IMP)vayu_awi_init_with_hint);
		vayu_log("aw-sanitize: hooked -[AVAssetWriterInput initWithMediaType:outputSettings:sourceFormatHint:]");
	}
	m2 = class_getInstanceMethod(cls, sel_registerName("initWithMediaType:outputSettings:"));
	if (m2 != NULL) {
		vayu_orig_awi_init = method_setImplementation(m2, (IMP)vayu_awi_init);
		vayu_log("aw-sanitize: hooked -[AVAssetWriterInput initWithMediaType:outputSettings:]");
	}
}

/* ---- 4. ARM64 prologue patch engine ------------------------------------------------------------ */

static bool
vayu_is_own_page(const void *addr)
{
	Dl_info info;
	if (addr == NULL) return true;
	if (dladdr(addr, &info) == 0 || info.dli_fbase == NULL) return true;
	if ((uintptr_t)info.dli_fbase == vayu_own_image) return true;
	return false;
}

static bool
vayu_page_writable(void *addr, size_t len)
{
	uintptr_t page = (uintptr_t)addr & ~(uintptr_t)(vayu_page_size - 1);
	uintptr_t end = ((uintptr_t)addr + len + vayu_page_size - 1) & ~(uintptr_t)(vayu_page_size - 1);
	kern_return_t kr;

	kr = vm_protect(mach_task_self(), (vm_address_t)page, (vm_size_t)(end - page),
	    FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		kr = vm_protect(mach_task_self(), (vm_address_t)page, (vm_size_t)(end - page),
		    FALSE, VM_PROT_READ | VM_PROT_WRITE);
	}
	if (kr != KERN_SUCCESS) {
		if (mprotect((void *)page, end - page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
			return true;
		}
		vayu_log("patch: writable failed for %p (kr=%d errno=%d)", (void *)page, (int)kr, errno);
		return false;
	}
	return true;
}

static void
vayu_page_executable(void *addr, size_t len)
{
	uintptr_t page = (uintptr_t)addr & ~(uintptr_t)(vayu_page_size - 1);
	uintptr_t end = ((uintptr_t)addr + len + vayu_page_size - 1) & ~(uintptr_t)(vayu_page_size - 1);
	(void)vm_protect(mach_task_self(), (vm_address_t)page, (vm_size_t)(end - page),
	    FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
}

static bool
vayu_patch_install(const char *symbol, void *hook, void **orig_out)
{
	void *target;
	void *page;
	uint32_t *island;
	uint32_t saved[VAYU_PATCH_WORDS], jump[VAYU_PATCH_WORDS];
	const char *why = NULL;

	target = dlsym(RTLD_DEFAULT, symbol);
	if (target == NULL) {
		vayu_log("patch: %s not found", symbol);
		return false;
	}
	if (vayu_is_own_page(target)) {
		vayu_log("patch: %s refused (own image)", symbol);
		return false;
	}
	if (!vayu_arm64_can_patch((const uint32_t *)target, saved, &why)) {
		vayu_log("patch: %s refused (%s)", symbol, why ? why : "?");
		return false;
	}
	/* Fresh page per hook so sealing RX never touches another hook's page */
	page = mmap(NULL, vayu_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED) {
		vayu_log("patch: %s mmap failed (%s)", symbol, strerror(errno));
		return false;
	}
	island = (uint32_t *)page;
	memcpy(island, saved, VAYU_PATCH_BYTES);
	vayu_arm64_encode_branch((uint64_t)(uintptr_t)target + VAYU_PATCH_BYTES,
	    &island[VAYU_PATCH_WORDS]);
	if (mprotect(page, vayu_page_size, PROT_READ | PROT_EXEC) != 0) {
		munmap(page, vayu_page_size);
		vayu_log("patch: %s mprotect RX failed (%s)", symbol, strerror(errno));
		return false;
	}
	sys_icache_invalidate(page, VAYU_PATCH_BYTES * 2);

	if (!vayu_page_writable(target, VAYU_PATCH_BYTES)) {
		munmap(page, vayu_page_size);
		return false;
	}
	vayu_arm64_encode_branch((uint64_t)(uintptr_t)hook, jump);
	memcpy(target, jump, sizeof(jump));
	sys_icache_invalidate(target, VAYU_PATCH_BYTES);
	vayu_page_executable(target, VAYU_PATCH_BYTES);

	if (orig_out != NULL) *orig_out = island;
	vayu_log("patch: %s hooked -> %p (island %p)", symbol, hook, (void *)island);
	return true;
}

static void
vayu_install_vt_hooks(void)
{
	void *orig = NULL;

	if (vayu_patch_install("VTCompressionSessionCreate", (void *)vayu_hook_create, &orig)) {
		vayu_orig_create = (vayu_vt_create_fn)orig;
	}
	if (vayu_cfg.hook_create_opts != 0) {
		orig = NULL;
		if (vayu_patch_install("VTCompressionSessionCreateWithOptions",
		    (void *)vayu_hook_create_opts, &orig)) {
			vayu_orig_create_opts = (vayu_vt_create_opts_fn)orig;
		}
	}
	orig = NULL;
	if (vayu_patch_install("VTSessionSetProperty", (void *)vayu_hook_set_property, &orig)) {
		vayu_orig_set_prop = (vayu_vt_set_prop_fn)orig;
	}
	orig = NULL;
	if (vayu_patch_install("VTSessionSetProperties", (void *)vayu_hook_set_properties, &orig)) {
		vayu_orig_set_props = (vayu_vt_set_props_fn)orig;
	}
}

/* ---- Constructor ------------------------------------------------------------------------------- */

__attribute__((constructor))
static void
vayu_replay_i16_init(void)
{
	char args[VAYU_I16_BOOTARGS_MAX];
	size_t args_size = sizeof(args) - 1;
	Dl_info own;
	const char *prog;

	vayu_page_size = (size_t)getpagesize();
	if (dladdr((void *)&vayu_replay_i16_init, &own) != 0) {
		vayu_own_image = (uintptr_t)own.dli_fbase;
	}
	memset(args, 0, sizeof(args));
	if (sysctlbyname("kern.bootargs", args, &args_size, NULL, 0) != 0) {
		args[0] = '\0';
	}
	args[sizeof(args) - 1] = '\0';
	vayu_i16_replay_cfg_parse(args, &vayu_cfg);

	/* Strictly inert when disabled */
	if (vayu_cfg.enc == 0) {
		return;
	}
	prog = getprogname();
	if (!vayu_i16_replay_target_process(prog, 0)) {
		return;
	}

	vayu_log_open();
	vayu_log("armed: %s pid=%d f39=%d enc=%d hevc_fb=%d soften12900=%d aw_san=%d opts=%d threads=%d",
	    prog ? prog : "?", (int)getpid(), vayu_cfg.f39, vayu_cfg.enc, vayu_cfg.hevc_fallback,
	    vayu_cfg.soften_12900, vayu_cfg.sanitize_writer, vayu_cfg.hook_create_opts, vayu_cfg.threads);

	vayu_write_vp_prefs(vayu_cfg.threads);
	vayu_register_vcphevc();
	vayu_install_vt_hooks();
	vayu_install_avassetwriter_hooks();
}
