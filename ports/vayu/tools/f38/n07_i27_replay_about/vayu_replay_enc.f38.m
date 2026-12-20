/*
 * libhakios-replay.f38.dylib (Round f38, iOS 27 arm64 + arm64e PAC-safe):
 *
 * Fixes over f32/vayu_replay_enc.m:
 *   1. Full arm64e PAC safety in vayu_patch_install(): strips PAC from dlsym() target and hook
 *      before encoding ldr x16/br x16, and signs the trampoline island with
 *      ptrauth_sign_unauthenticated(..., ptrauth_key_function_pointer, 0) so calling
 *      vayu_original_* via blraa never PAC-faults on arm64e.
 *   2. Real Apple kVTPropertyNotSupportedErr (-12900) softened alongside legacy (-12100) for
 *      hardware-only & H.264/HEVC-mismatch tuning keys (including H264EntropyMode, ProfileLevel,
 *      RealTime, MaxFrameDelayCount, AverageNonDroppableFrameRate, BaseLayerFrameRate, Priority,
 *      PowerEfficient) on software sessions ONLY.
 *   3. Implements f33/f38 encoder-spec rewrite & retry policy: ALWAYS sets
 *      EnableHardwareAcceleratedVideoEncoder = kCFBooleanFalse (even when caller passed NULL),
 *      captures the real VideoToolbox-assigned software EncoderID (e.g. "anon-5") from
 *      VTCopyVideoEncoderList(), and retries both 'hvc1' and 'avc1' (when hevc_fallback=1) on
 *      -12912/-12908/-12902/-12900 with EncoderID + both hardware flags forced false.
 *   4. Hooks VTSessionSetProperties (plural batch dictionary) in addition to VTSessionSetProperty
 *      so FigAssetWriter/replayd batch setup does not abort on -12900.
 *   5. Strictly opt-in behind default-off (=0) boot-args:
 *        vayu_i27_f38=1 vayu_replay_f38=1 [vayu_replay_enc=1] [vayu_replay_threads=6]
 *
 * Build (macbuild, clang, iOS SDK):
 *   clang -arch arm64 -arch arm64e -dynamiclib -fobjc-arc -fmodules \
 *         -miphoneos-version-min=16.0 -isysroot <iPhoneOS.sdk> \
 *         -install_name /private/bootstrap/lib/libhakios-replay.dylib \
 *         -framework Foundation -framework CoreFoundation -framework VideoToolbox \
 *         -framework CoreMedia -framework CoreVideo \
 *         -I . vayu_replay_enc.f38.m -o libhakios-replay.f38.dylib
 *
 * SPDX-License-Identifier: MIT
 */
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dirent.h>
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

#if defined(__has_feature) && __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define VAYU_STRIP_FN(p) ptrauth_strip((void *)(p), ptrauth_key_function_pointer)
#define VAYU_SIGN_FN(p)  ptrauth_sign_unauthenticated((void *)(p), ptrauth_key_function_pointer, 0)
#else
#define VAYU_STRIP_FN(p) ((void *)(p))
#define VAYU_SIGN_FN(p)  ((void *)(p))
#endif

#include "vayu_mg27_prologue.h"
#include "vayu_replay_policy_f38.h"

#define VAYU_LOG_PATH		"/private/var/tmp/vayu-replay.log"
#define VAYU_CONSOLE_PATH	"/dev/console"
#define VAYU_CODEC_DIRECTORY	"/System/Library/VideoCodecs"
#define VAYU_VIDEOTOOLBOX	"/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox"
#define VAYU_HEVC_CODEC		VAYU_CODEC_DIRECTORY "/VCPHEVC.videocodec"
#define VAYU_HEVC_CREATE	"HEVCVideoEncoder_CreateInstance"
#define VAYU_HEVC_ID		"com.apple.videotoolbox.videoencoder.hevc.vcp"
#define VAYU_H264_ID		"com.apple.videotoolbox.videoencoder.h264.vcp"
#define VAYU_SESSION_SLOTS	64

typedef int32_t (*vayu_register_encoder_fn)(uint32_t codec_type, CFDictionaryRef info, void *create);

typedef OSStatus (*vayu_compression_create_fn)(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    VTCompressionSessionRef *session_out);

typedef OSStatus (*vayu_session_set_property_fn)(VTSessionRef session, CFStringRef key, CFTypeRef value);
typedef OSStatus (*vayu_session_set_properties_fn)(VTSessionRef session, CFDictionaryRef properties);

static struct vayu_replay_cfg vayu_cfg;
static int vayu_log_file = -1;
static int vayu_log_console = -1;

static size_t vayu_page_size;
static uintptr_t vayu_own_image;

static vayu_compression_create_fn vayu_original_create;
static vayu_session_set_property_fn vayu_original_set_property;
static vayu_session_set_properties_fn vayu_original_set_properties;

static char vayu_captured_hevc_id[128];

static const char *
vayu_dlerror(void)
{
	const char *text = dlerror();
	return text != NULL ? text : "no dlerror text";
}

static void
vayu_log(const char *format, ...)
{
	char line[1024];
	size_t length;
	int prefix;
	va_list ap;

	prefix = snprintf(line, sizeof(line), "vayu-replay-f38[%d]: ", (int)getpid());
	if (prefix < 0) return;
	if ((size_t)prefix >= sizeof(line)) prefix = (int)sizeof(line) - 1;
	va_start(ap, format);
	vsnprintf(line + prefix, sizeof(line) - (size_t)prefix, format, ap);
	va_end(ap);
	length = strlen(line);
	if (length + 1 < sizeof(line)) {
		line[length++] = '\n';
		line[length] = '\0';
	}
	if (vayu_log_console >= 0) (void)write(vayu_log_console, line, length);
	if (vayu_log_file >= 0) (void)write(vayu_log_file, line, length);
}

static void
vayu_log_open(void)
{
	vayu_log_console = open(VAYU_CONSOLE_PATH, O_WRONLY | O_NOCTTY);
	vayu_log_file = open(VAYU_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
}

static const char *
vayu_fourcc(uint32_t codec, char text[8])
{
	for (unsigned int i = 0; i < 4; i++) {
		unsigned char c = (unsigned char)(codec >> (24 - 8 * i));
		text[i] = c >= 0x20 && c < 0x7f ? (char)c : '?';
	}
	text[4] = '\0';
	return text;
}

static const char *
vayu_cftext(CFTypeRef value, char *buffer, size_t size)
{
	if (value == NULL) {
		snprintf(buffer, size, "(none)");
		return buffer;
	}
	if (CFGetTypeID(value) != CFStringGetTypeID() ||
	    !CFStringGetCString((CFStringRef)value, buffer, (CFIndex)size, kCFStringEncodingUTF8)) {
		snprintf(buffer, size, "(unprintable)");
	}
	return buffer;
}

static void
vayu_write_video_processing_preferences(int threads)
{
	CFStringRef application = CFSTR("com.apple.VideoProcessing");
	CFStringRef threading = CFSTR("auto");
	char digits[16];
	CFStringRef max_threads;

	snprintf(digits, sizeof(digits), "%d", threads);
	max_threads = CFStringCreateWithCString(kCFAllocatorDefault, digits, kCFStringEncodingUTF8);
	if (max_threads == NULL) return;
	CFPreferencesSetAppValue(CFSTR("threading"), threading, application);
	CFPreferencesSetAppValue(CFSTR("max-threads"), max_threads, application);
	(void)CFPreferencesAppSynchronize(application);
	if (geteuid() == 0) {
		CFPreferencesSetValue(CFSTR("threading"), threading, application,
		    kCFPreferencesAnyUser, kCFPreferencesAnyHost);
		CFPreferencesSetValue(CFSTR("max-threads"), max_threads, application,
		    kCFPreferencesAnyUser, kCFPreferencesAnyHost);
		(void)CFPreferencesAppSynchronize(application);
	}
	vayu_log("com.apple.VideoProcessing: threading=auto max-threads=%s", digits);
	CFRelease(max_threads);
}

/* Capture the actual EncoderID VideoToolbox assigned to our software 'hvc1' encoder (e.g. "anon-5"). */
static void
vayu_capture_and_log_encoders(void)
{
	CFArrayRef list = NULL;
	OSStatus status = VTCopyVideoEncoderList(NULL, &list);

	if (status != noErr || list == NULL) {
		vayu_log("VTCopyVideoEncoderList: %d", (int)status);
		return;
	}
	CFIndex count = CFArrayGetCount(list);
	vayu_log("VideoToolbox lists %ld encoder(s):", (long)count);
	for (CFIndex i = 0; i < count; i++) {
		CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
		if (entry == NULL || CFGetTypeID(entry) != CFDictionaryGetTypeID()) continue;
		CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderID);
		CFStringRef name = (CFStringRef)CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderName);
		CFBooleanRef hardware = (CFBooleanRef)CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated);
		CFTypeRef codec_value = CFDictionaryGetValue(entry, kVTVideoEncoderList_CodecType);
		uint32_t codec = 0;
		bool is_hw = false;
		char id_text[128], name_text[128], codec_text[8];

		if (codec_value != NULL && CFGetTypeID(codec_value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)codec_value, kCFNumberSInt32Type, &codec);
		}
		if (hardware != NULL && CFGetTypeID(hardware) == CFBooleanGetTypeID()) {
			is_hw = CFBooleanGetValue(hardware);
		}
		vayu_cftext((CFTypeRef)identifier, id_text, sizeof(id_text));
		vayu_cftext((CFTypeRef)name, name_text, sizeof(name_text));
		vayu_log("  '%s' id=%s hw=%s name=%s",
		    codec != 0 ? vayu_fourcc(codec, codec_text) : "?",
		    id_text, is_hw ? "yes" : "no", name_text);
		if (codec == kCMVideoCodecType_HEVC && !is_hw && identifier != NULL &&
		    CFGetTypeID(identifier) == CFStringGetTypeID() &&
		    vayu_captured_hevc_id[0] == '\0') {
			CFStringGetCString(identifier, vayu_captured_hevc_id,
			    (CFIndex)sizeof(vayu_captured_hevc_id), kCFStringEncodingUTF8);
		}
	}
	CFRelease(list);
	if (vayu_captured_hevc_id[0] != '\0') {
		vayu_log("HEVC: captured software EncoderID=%s", vayu_captured_hevc_id);
	}
}

static bool
vayu_register_encoder(uint32_t codec, const char *bundle, const char *symbol, CFStringRef identifier,
    CFStringRef name, const char *what)
{
	void *codec_handle = dlopen(bundle, RTLD_NOW | RTLD_LOCAL);
	if (codec_handle == NULL) {
		vayu_log("%s: dlopen(%s): %s", what, bundle, vayu_dlerror());
		return false;
	}
	void *create = dlsym(codec_handle, symbol);
	void *vt = dlopen(VAYU_VIDEOTOOLBOX, RTLD_NOW | RTLD_GLOBAL);
	vayu_register_encoder_fn reg_fn = vt != NULL ?
	    (vayu_register_encoder_fn)dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	if (create == NULL || reg_fn == NULL) {
		vayu_log("%s: missing %s", what, create == NULL ? symbol : "VTRegisterVideoEncoderWithInfo");
		return false;
	}
	const void *keys[3] = {
		kVTVideoEncoderList_EncoderID,
		kVTVideoEncoderList_EncoderName,
		kVTVideoEncoderList_IsHardwareAccelerated
	};
	const void *values[3] = { identifier, name, kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 3,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (info == NULL) return false;
	int32_t status = reg_fn(codec, info, create);
	CFRelease(info);
	vayu_log("%s: VTRegisterVideoEncoderWithInfo -> %d", what, (int)status);
	return status == 0;
}

static void
vayu_register_hevc(void)
{
	(void)vayu_register_encoder(kCMVideoCodecType_HEVC, VAYU_HEVC_CODEC, VAYU_HEVC_CREATE,
	    CFSTR(VAYU_HEVC_ID), CFSTR("HEVC (VCPHEVC, software)"), "HEVC");
}

/* ---- Session tracking ---- */

struct vayu_session_slot {
	VTSessionRef	session;
	int		software;
};

static struct vayu_session_slot vayu_sessions[VAYU_SESSION_SLOTS];
static size_t vayu_session_next;
static pthread_mutex_t vayu_session_lock = PTHREAD_MUTEX_INITIALIZER;

static void
vayu_session_note(VTSessionRef session, int software)
{
	if (session == NULL) return;
	pthread_mutex_lock(&vayu_session_lock);
	for (size_t i = 0; i < VAYU_SESSION_SLOTS; i++) {
		if (vayu_sessions[i].session == session) {
			vayu_sessions[i].software = software;
			pthread_mutex_unlock(&vayu_session_lock);
			return;
		}
	}
	vayu_sessions[vayu_session_next].session = session;
	vayu_sessions[vayu_session_next].software = software;
	vayu_session_next = (vayu_session_next + 1u) % VAYU_SESSION_SLOTS;
	pthread_mutex_unlock(&vayu_session_lock);
}

static int
vayu_session_software(VTSessionRef session)
{
	int software = -1;
	if (session == NULL) return -1;
	pthread_mutex_lock(&vayu_session_lock);
	for (size_t i = 0; i < VAYU_SESSION_SLOTS; i++) {
		if (vayu_sessions[i].session == session) {
			software = vayu_sessions[i].software;
			break;
		}
	}
	pthread_mutex_unlock(&vayu_session_lock);
	return software;
}

static const char *
vayu_key_text(CFTypeRef key, char *buffer, size_t size)
{
	if (key == NULL || CFGetTypeID(key) != CFStringGetTypeID() ||
	    !CFStringGetCString((CFStringRef)key, buffer, (CFIndex)size, kCFStringEncodingUTF8)) {
		snprintf(buffer, size, "?");
	}
	return buffer;
}

/*
 * Build encoder specification for attempt 1 (and optionally retry with explicit EncoderID +
 * RequireHardwareAcceleratedVideoEncoder=false).  EnableHardwareAcceleratedVideoEncoder is ALWAYS
 * set to kCFBooleanFalse (even if caller passed NULL!).
 */
static CFMutableDictionaryRef
vayu_build_specification(CFDictionaryRef original, const struct vayu_replay_retry_plan *retry,
    int *modified_out)
{
	CFMutableDictionaryRef copy;
	int modified = 0;

	if (original != NULL) {
		CFIndex count = CFDictionaryGetCount(original);
		copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, count + 4, original);
		if (copy == NULL) return NULL;
		if (count > 0) {
			const void **keys = (const void **)calloc((size_t)count, sizeof(*keys));
			const void **vals = (const void **)calloc((size_t)count, sizeof(*vals));
			if (keys != NULL && vals != NULL) {
				CFDictionaryGetKeysAndValues(original, keys, vals);
				for (CFIndex i = 0; i < count; i++) {
					char kt[128];
					if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) continue;
					enum vayu_replay_spec_action act =
					    vayu_replay_spec_action_for_key(vayu_key_text(keys[i], kt, sizeof(kt)));
					if (act == VAYU_REPLAY_SPEC_REMOVE) {
						CFDictionaryRemoveValue(copy, keys[i]);
						modified++;
					}
				}
			}
			free((void *)keys);
			free((void *)vals);
		}
	} else {
		copy = CFDictionaryCreateMutable(kCFAllocatorDefault, 4,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (copy == NULL) return NULL;
	}

	/* f33/f38 rule: ALWAYS explicitly force EnableHardwareAcceleratedVideoEncoder = false */
	CFDictionarySetValue(copy, CFSTR("EnableHardwareAcceleratedVideoEncoder"), kCFBooleanFalse);
	modified++;

	if (retry != NULL) {
		if (retry->force_require_false) {
			CFDictionarySetValue(copy, CFSTR("RequireHardwareAcceleratedVideoEncoder"),
			    kCFBooleanFalse);
		}
		if (retry->set_encoder_id && retry->encoder_id != NULL && retry->encoder_id[0] != '\0') {
			CFStringRef eid = CFStringCreateWithCString(kCFAllocatorDefault,
			    retry->encoder_id, kCFStringEncodingUTF8);
			if (eid != NULL) {
				CFDictionarySetValue(copy, kVTVideoEncoderSpecification_EncoderID, eid);
				CFRelease(eid);
			}
		}
	}
	if (modified_out != NULL) *modified_out = modified;
	return copy;
}

static OSStatus
vayu_session_set_property(VTSessionRef session, CFStringRef key, CFTypeRef value)
{
	char key_text[128];
	const char *text;
	int software;
	OSStatus status;

	if (vayu_original_set_property == NULL) {
		return VAYU_REPLAY_ERR_VT_INVALID_SESSION;
	}
	text = vayu_key_text((CFTypeRef)key, key_text, sizeof(key_text));
	software = vayu_session_software(session);
	status = vayu_original_set_property(session, key, value);
	if (status == noErr) return status;
	if (software == 1 && vayu_replay_is_hw_only_prop(text) &&
	    vayu_replay_should_soften_status((int32_t)status, software)) {
		vayu_log("prop: %s returned %d on software session -> softened to noErr", text, (int)status);
		return noErr;
	}
	return status;
}

static OSStatus
vayu_session_set_properties(VTSessionRef session, CFDictionaryRef properties)
{
	int software;
	OSStatus status;

	if (vayu_original_set_properties == NULL) {
		return VAYU_REPLAY_ERR_VT_INVALID_SESSION;
	}
	software = vayu_session_software(session);
	if (software != 1 || properties == NULL || !vayu_cfg.f38_on) {
		return vayu_original_set_properties(session, properties);
	}
	CFIndex count = CFDictionaryGetCount(properties);
	if (count <= 0) {
		return vayu_original_set_properties(session, properties);
	}
	CFMutableDictionaryRef filtered = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, count, properties);
	const void **keys = (const void **)calloc((size_t)count, sizeof(*keys));
	const void **vals = (const void **)calloc((size_t)count, sizeof(*vals));
	if (filtered != NULL && keys != NULL && vals != NULL) {
		CFDictionaryGetKeysAndValues(properties, keys, vals);
		for (CFIndex i = 0; i < count; i++) {
			char kt[128];
			if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) continue;
			if (vayu_replay_is_hw_only_prop(vayu_key_text(keys[i], kt, sizeof(kt)))) {
				CFDictionaryRemoveValue(filtered, keys[i]);
			}
		}
		status = vayu_original_set_properties(session, filtered);
		if (vayu_replay_should_soften_status((int32_t)status, software) &&
		    vayu_original_set_property != NULL) {
			/* Fallback: apply non-hw keys individually so valid bitrate/FPS/color keys take effect */
			OSStatus worst = noErr;
			for (CFIndex i = 0; i < count; i++) {
				char kt[128];
				if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) continue;
				if (vayu_replay_is_hw_only_prop(vayu_key_text(keys[i], kt, sizeof(kt)))) continue;
				OSStatus st = vayu_session_set_property(session, (CFStringRef)keys[i],
				    (CFTypeRef)vals[i]);
				if (st != noErr && worst == noErr) worst = st;
			}
			status = worst;
		}
	} else {
		status = vayu_original_set_properties(session, properties);
	}
	free((void *)keys);
	free((void *)vals);
	if (filtered != NULL) CFRelease(filtered);
	return status;
}

static OSStatus
vayu_compression_session_create(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    VTCompressionSessionRef *session_out)
{
	int modified = 0, software = 1;
	char codec_text[8];
	CFMutableDictionaryRef spec1 = NULL;
	OSStatus status;
	struct vayu_replay_retry_plan plan;

	if (vayu_original_create == NULL) {
		return VAYU_REPLAY_ERR_COULD_NOT_FIND_ENCODER;
	}
	spec1 = vayu_build_specification(encoder_specification, NULL, &modified);
	status = vayu_original_create(allocator, width, height, codec_type,
	    spec1 != NULL ? spec1 : encoder_specification,
	    source_image_buffer_attributes, compressed_data_allocator,
	    output_callback, output_callback_refcon, session_out);
	if (spec1 != NULL) CFRelease(spec1);

	if (vayu_replay_retry_plan_for_failure(&vayu_cfg, (uint32_t)codec_type, (int32_t)status,
	    0, vayu_captured_hevc_id, &plan)) {
		CFMutableDictionaryRef spec2 = vayu_build_specification(encoder_specification, &plan, NULL);
		vayu_log("session: '%s' %dx%d failed %d -> retrying as 'hvc1' id=%s",
		    vayu_fourcc((uint32_t)codec_type, codec_text), (int)width, (int)height,
		    (int)status, plan.encoder_id ? plan.encoder_id : "?");
		OSStatus retry = vayu_original_create(allocator, width, height,
		    (CMVideoCodecType)plan.codec_type,
		    spec2 != NULL ? spec2 : encoder_specification,
		    source_image_buffer_attributes, compressed_data_allocator,
		    output_callback, output_callback_refcon, session_out);
		if (spec2 != NULL) CFRelease(spec2);
		if (retry == noErr) {
			status = retry;
			codec_type = (CMVideoCodecType)plan.codec_type;
			software = 1;
		} else {
			vayu_log("session: retry failed (%d)", (int)retry);
		}
	}
	if (status != noErr || session_out == NULL || *session_out == NULL) {
		return status;
	}
	vayu_session_note(*session_out, software);
	vayu_log("session: '%s' %dx%d ready (sw=%d)", vayu_fourcc((uint32_t)codec_type, codec_text),
	    (int)width, (int)height, software);
	return status;
}

/* ---- PAC-safe arm64/arm64e prologue patch engine ---- */

static bool
vayu_is_own_page(const void *raw_address)
{
	Dl_info info;
	if (vayu_page_size == 0) vayu_page_size = (size_t)getpagesize();
	if (raw_address == NULL) return true;
	if (dladdr(raw_address, &info) == 0 || info.dli_fbase == NULL) return true;
	if ((uintptr_t)info.dli_fbase == vayu_own_image) return true;
	uintptr_t own = (uintptr_t)VAYU_STRIP_FN(&vayu_is_own_page) & ~(uintptr_t)(vayu_page_size - 1);
	if (((uintptr_t)raw_address & ~(uintptr_t)(vayu_page_size - 1)) == own) return true;
	return false;
}

static bool
vayu_page_writable(void *raw_address, size_t length)
{
	if (vayu_page_size == 0) vayu_page_size = (size_t)getpagesize();
	uintptr_t page = (uintptr_t)raw_address & ~(uintptr_t)(vayu_page_size - 1);
	uintptr_t end = ((uintptr_t)raw_address + length + vayu_page_size - 1) & ~(uintptr_t)(vayu_page_size - 1);
	kern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)page, (vm_size_t)(end - page),
	    FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		kr = vm_protect(mach_task_self(), (vm_address_t)page, (vm_size_t)(end - page),
		    FALSE, VM_PROT_READ | VM_PROT_WRITE);
	}
	return kr == KERN_SUCCESS || mprotect((void *)page, end - page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
}

static void
vayu_page_executable(void *raw_address, size_t length)
{
	if (vayu_page_size == 0) vayu_page_size = (size_t)getpagesize();
	uintptr_t page = (uintptr_t)raw_address & ~(uintptr_t)(vayu_page_size - 1);
	uintptr_t end = ((uintptr_t)raw_address + length + vayu_page_size - 1) & ~(uintptr_t)(vayu_page_size - 1);
	(void)vm_protect(mach_task_self(), (vm_address_t)page, (vm_size_t)(end - page),
	    FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
}

static bool
vayu_patch_install(const char *symbol, void *hook_fn, void **original_out)
{
	void *sym = dlsym(RTLD_DEFAULT, symbol);
	if (sym == NULL) {
		vayu_log("patch: %s not found", symbol);
		return false;
	}
	void *raw_target = VAYU_STRIP_FN(sym);
	void *raw_hook = VAYU_STRIP_FN(hook_fn);
	struct vmg_prologue prologue;
	const char *why = NULL;
	uint32_t words[VMG_PATCH_WORDS];

	if (vayu_is_own_page(raw_target)) {
		vayu_log("patch: %s rejected by own-page guard", symbol);
		return false;
	}
	if (!vmg_decode((const uint32_t *)raw_target, &prologue, &why)) {
		vayu_log("patch: %s refused: %s", symbol, why ? why : "?");
		return false;
	}
	if (vayu_page_size == 0) vayu_page_size = (size_t)getpagesize();
	uint32_t *island = (uint32_t *)mmap(NULL, vayu_page_size, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (island == MAP_FAILED) {
		vayu_log("patch: mmap island failed: %s", strerror(errno));
		return false;
	}
	memcpy(island, prologue.saved, VMG_PATCH_BYTES);
	vmg_encode_branch((uint64_t)((uintptr_t)raw_target + VMG_PATCH_BYTES), &island[VMG_PATCH_WORDS]);
	if (mprotect(island, vayu_page_size, PROT_READ | PROT_EXEC) != 0) {
		munmap(island, vayu_page_size);
		return false;
	}
	sys_icache_invalidate(island, vayu_page_size);
	if (!vayu_page_writable(raw_target, VMG_PATCH_BYTES)) {
		munmap(island, vayu_page_size);
		return false;
	}
	vmg_encode_branch((uint64_t)(uintptr_t)raw_hook, words);
	memcpy(raw_target, words, sizeof(words));
	sys_icache_invalidate(raw_target, VMG_PATCH_BYTES);
	vayu_page_executable(raw_target, VMG_PATCH_BYTES);
	if (original_out != NULL) {
		*original_out = VAYU_SIGN_FN(island);
	}
	vayu_log("patch: %s patched (%s, pac=%d)", symbol, why ? why : "?", prologue.pac);
	return true;
}

static void
vayu_install_hooks(void)
{
	void *orig = NULL;

	if (vayu_patch_install("VTCompressionSessionCreate", (void *)vayu_compression_session_create, &orig)) {
		vayu_original_create = (vayu_compression_create_fn)orig;
	}
	orig = NULL;
	if (vayu_patch_install("VTSessionSetProperty", (void *)vayu_session_set_property, &orig)) {
		vayu_original_set_property = (vayu_session_set_property_fn)orig;
	}
	if (vayu_cfg.f38_on) {
		orig = NULL;
		if (vayu_patch_install("VTSessionSetProperties", (void *)vayu_session_set_properties, &orig)) {
			vayu_original_set_properties = (vayu_session_set_properties_fn)orig;
		}
	}
}

__attribute__((constructor))
static void
vayu_replay_f38_init(void)
{
	char args[VAYU_REPLAY_BOOTARGS_MAX] = "";
	size_t args_size = sizeof(args) - 1;
	Dl_info own;
	const char *program;

	vayu_page_size = (size_t)getpagesize();
	if (dladdr(VAYU_STRIP_FN(&vayu_replay_f38_init), &own) != 0) {
		vayu_own_image = (uintptr_t)own.dli_fbase;
	}
	if (sysctlbyname("kern.bootargs", args, &args_size, NULL, 0) != 0) {
		args[0] = '\0';
	}
	args[sizeof(args) - 1] = '\0';
	vayu_replay_cfg_parse(args, &vayu_cfg);

	if (vayu_cfg.enc == 0) {
		return;
	}
	program = getprogname();
	if (!vayu_replay_target_process(program, 0)) {
		return;
	}
	vayu_log_open();
	vayu_log("armed: %s (pid %d) enc=%d f38=%d threads=%d fallback=%d",
	    program ? program : "?", (int)getpid(), vayu_cfg.enc, vayu_cfg.f38_on,
	    vayu_cfg.threads, vayu_cfg.hevc_fallback);
	vayu_write_video_processing_preferences(vayu_cfg.threads);
	vayu_register_hevc();
	vayu_capture_and_log_encoders();
	vayu_install_hooks();
}
