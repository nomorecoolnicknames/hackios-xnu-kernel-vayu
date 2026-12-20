#if defined(__has_feature) && __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
/*
 * libhakios-replay.dylib: the software encoder that replayd never registers, the properties that a
 * software encoder cannot answer, and the f33 iOS 27 session-creation retry that makes native tap-
 * to-record work.
 *
 * The measurement this file exists for, on vayu (SM8150, iOS 27 24A446 and iOS 16.5 20F66): replayd
 * and Control Center's RPControlCenterModuleHQLR start, RPScreenRecorder reports itself available,
 * the recording is asked for, and VideoToolbox answers OSStatus -12100 (kVTPropertyNotSupportedErr),
 * -12908 (kVTCouldNotFindVideoEncoderErr), or on iOS 27 -12912 (kVTVideoEncoderMalfunctionErr).
 * There are four separate causes and this library has one answer for each:
 *
 *  1. No software HEVC encoder is registered in this process. Apple ships one -- inside
 *     /System/Library/VideoCodecs/VCPHEVC.videocodec, the same codec that decodes every HEIC picture
 *     -- and mediaserverd registers it for itself (src/inject_media.c:408-442, for the camera's
 *     HEIF stills). VCPHEVCRegisterEncoder, the codec's own "register me" entry, is an empty
 *     function. So it is registered here with VTRegisterVideoEncoderWithInfo, whose info dictionary
 *     explicitly says kVTVideoEncoderList_IsHardwareAccelerated = kCFBooleanFalse,
 *     kVTVideoEncoderList_EncoderID = com.apple.videotoolbox.videoencoder.hevc.vcp,
 *     kVTVideoEncoderList_CodecType = 'hvc1', and kVTVideoEncoderList_EncoderName = "<name>".
 *
 *     Why this reaches everybody: the registry VTRegisterVideoEncoderWithInfo writes is a global
 *     *in-process* list, not a per-image one. Code in the dyld shared cache (AVFoundation's
 *     FigAssetWriter, VideoToolbox's own session creation) and code in a standalone executable
 *     (/usr/libexec/replayd, vayu_screenrec, mediaplaybackd, ReplayKitAngel) read the same list.
 *     That is why this mechanism is the one that matters: it needs no interposing and no patching
 *     to be seen by either kind of caller. The constructor checks the result by asking
 *     VTCopyVideoEncoderList() and captures the ID VideoToolbox actually lists (on iOS 27 that can
 *     be "anon-5", not the ID string we passed in) for the explicit-EncoderID retry.
 *
 *  2. VCPHEVC runs on one thread unless com.apple.VideoProcessing says otherwise. The shipped
 *     plist has threading=auto, max-threads=7 (in/com.apple.VideoProcessing.plist); the codec reads
 *     that domain itself, so the values are written with CFPreferencesSetAppValue before anything
 *     is registered. max-threads is written as the *string* "6"/"7" and not as a number: the
 *     shipped plist has <string>7</string>, and a codec that compares the value's type would
 *     silently ignore a number and stay single-threaded.
 *
 *  3. replayd / AVAssetWriter ask for properties that only a hardware encoder can answer
 *     (RequireHardwareAcceleratedVideoEncoder, RealTime, ProfileLevel, ...) and for 'avc1', for
 *     which iOS on this phone has no software encoder at all. f33's critical fix: on iOS 27,
 *     *removing* EnableHardwareAcceleratedVideoEncoder was wrong -- with the key absent,
 *     VideoToolbox tried the non-existent AppleH16/AVE hardware path and returned -12912. The
 *     sanitized specification therefore ALWAYS contains
 *     EnableHardwareAcceleratedVideoEncoder = kCFBooleanFalse (inserted if absent, overwritten if
 *     true, NEVER stripped), strips RequireHardwareAcceleratedVideoEncoder and the other
 *     hardware-only tuning keys.
 *
 *  4. If a session creation still fails with -12912 / -12908 / -12902, the create hook retries:
 *       - 'hvc1' as 'hvc1', or 'avc1' as 'hvc1' (the latter only when vayu_replay_hevc_fallback=1),
 *       - with kVTVideoEncoderSpecification_EncoderID set to the software EncoderID captured from
 *         VTCopyVideoEncoderList (falling back to com.apple.videotoolbox.videoencoder.hevc.vcp),
 *       - and with BOTH EnableHardwareAcceleratedVideoEncoder and
 *         RequireHardwareAcceleratedVideoEncoder explicitly set to kCFBooleanFalse.
 *     Every attempt logs its exact OSStatus, codec FourCC, pixel format, width x height and every
 *     encoder-spec key/value before and after the call.
 *
 *     VTSessionSetProperty is patched as well: -12100 on a *software* session for a hardware-only
 *     tuning key is reported as success, and logged. Memory, invalid-session, parameter and
 *     malfunction errors are never touched (vayu_replay_should_soften_status in the policy header
 *     owns that rule, and the host test proves it).
 *
 * How the hooks are installed, and why not __DATA,__interpose. These two functions live in the dyld
 * shared cache, so an interpose would only be seen by callers *outside* the cache -- replayd's own
 * calls, not AVAssetWriter's. A 16-byte prologue patch (vayu_mg27_prologue.h) is seen by both, so
 * the patch is what is used, and __DATA,__interpose is deliberately NOT used for the same symbols:
 * with both in place our hook's call to the original would bind back to our own hook and recurse
 * until the stack is gone. The original is instead kept as an island in a page of our own: the four
 * words the patch replaced, then ldr x16/br x16 and the address of target+16 (six instructions and
 * one 64-bit address, 32 bytes). Calling the island runs the real prologue and continues the real
 * function.
 *
 * Alternate entry points: the constructor probes for VTCompressionSessionCreateWithOptions and
 * FigCompressionSessionCreate at run time and logs whether they exist, but deliberately does NOT
 * patch them -- their argument lists are not declared by the SDK and a guessed hook could corrupt a
 * caller's stack. The software-encoder registration is process-wide and is seen by every entry
 * point; the explicit EncoderID retry applies to VTCompressionSessionCreate, which is the entry
 * point replayd and AVAssetWriter use on both iOS 16.5 and iOS 27.
 *
 * Every one of these costs something, so all of it is behind vayu_replay_enc=1, default 0. With the
 * switch off this constructor returns before it opens a file, writes a preference, loads a codec or
 * touches a page: the library is inert. The boot-arg is read into char args[8192] -- iOS 27's
 * kern.bootargs is ~3.9 KB, so the 1024-byte buffer the earlier libraries used would lose the
 * switch entirely. The library is safe in replayd, videocodecd, mediaserverd, mediaplaybackd,
 * ReplayKitAngel, SpringBoard and vayu_screenrec: all registry/CF calls are checked, and nothing is
 * written unless every guard passes.
 *
 * Control Center's ModuleConfiguration.plist seed (the native Screen Recording tile) lives in the
 * pure-C vayu_cc_config.h, not here.
 *
 * Build (macbuild, clang, iOS SDK):
 *   clang -arch arm64 -arch arm64e -dynamiclib -fobjc-arc -fmodules \
 *         -miphoneos-version-min=16.0 -isysroot <iPhoneOS.sdk> \
 *         -install_name /private/bootstrap/lib/libhakios-replay.dylib \
 *         -framework Foundation -framework CoreFoundation -framework VideoToolbox \
 *         -framework CoreMedia -framework CoreVideo \
 *         -I out out/vayu_replay_enc.m -o out/libhakios-replay.dylib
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
/* iPhoneOS SDK uses vm_protect / vm_allocate from <mach/mach.h> */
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

#include "vayu_mg27_prologue.h"		/* the prologue decoder and the 16-byte branch */
#include "vayu_replay_policy.h"		/* every rule, proved on the host by test_f32_replay.c */

#define VAYU_LOG_PATH		"/private/var/tmp/vayu-replay.log"
#define VAYU_CONSOLE_PATH	"/dev/console"
#define VAYU_CODEC_DIRECTORY	"/System/Library/VideoCodecs"
#define VAYU_VIDEOTOOLBOX	"/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox"
#define VAYU_HEVC_CODEC		VAYU_CODEC_DIRECTORY "/VCPHEVC.videocodec"
#define VAYU_HEVC_CREATE	"HEVCVideoEncoder_CreateInstance"
#define VAYU_HEVC_ID		"com.apple.videotoolbox.videoencoder.hevc.vcp"
#define VAYU_H264_ID		"com.apple.videotoolbox.videoencoder.h264.vcp"
#define VAYU_SESSION_SLOTS	64
#define VAYU_ENABLE_HW_KEY	"EnableHardwareAcceleratedVideoEncoder"
#define VAYU_REQUIRE_HW_KEY	"RequireHardwareAcceleratedVideoEncoder"
#define VAYU_ENCODER_ID_MAX	256

/* VTRegisterVideoEncoderWithInfo is SPI: no header declares it, so it is found by name at run time
 * and never linked against (a link would make the library fail to load on an OS without it). */
typedef int32_t (*vayu_register_encoder_fn)(uint32_t codec_type, CFDictionaryRef info, void *create);

/* The compression session's create function, exactly as VideoToolbox/VideoToolbox.h declares it
 * (and as src/video_test.m uses it). Only this one is patched: VTCompressionSessionCreateWithOptions
 * is the newer entry point and this SDK does not declare its argument list, so a hook with a guessed
 * signature could corrupt the caller's stack. Callers of Create are covered by the hook; callers of
 * only CreateWithOptions are covered by the registry (1), which is the fix that matters. */
typedef OSStatus (*vayu_compression_create_fn)(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    VTCompressionSessionRef *session_out);

typedef OSStatus (*vayu_session_set_property_fn)(VTSessionRef session, CFStringRef key, CFTypeRef value);
typedef OSStatus (*vayu_session_set_properties_fn)(VTSessionRef session, CFDictionaryRef property_dictionary);
typedef OSStatus (*vayu_compression_create_opts_fn)(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    CFDictionaryRef options, VTCompressionSessionRef *session_out);
static vayu_compression_create_opts_fn vayu_original_create_opts = NULL;
static vayu_session_set_properties_fn vayu_original_set_properties = NULL;
static char vayu_software_avc_id[VAYU_ENCODER_ID_MAX] = "";

static struct vayu_replay_cfg vayu_cfg;
static int vayu_log_file = -1;
static int vayu_log_console = -1;

/* The EncoderID VideoToolbox actually listed for our software 'hvc1' encoder after registration
 * (on iOS 27 this can be "anon-5"). Empty means "use VAYU_HEVC_ID", see vayu_software_encoder_id(). */
static char vayu_software_id[VAYU_ENCODER_ID_MAX];

static size_t vayu_page_size;
static uintptr_t vayu_own_image;
static uint32_t *vayu_island_page;

static vayu_compression_create_fn vayu_original_create;
static vayu_session_set_property_fn vayu_original_set_property;

/* ---- saying what happened ---------------------------------------------------------------------- */

/* dlerror() clears its own text when called again, so it is read exactly once */
static const char *
vayu_dlerror(void)
{
	const char *text = dlerror();

	return text != NULL ? text : "no dlerror text";
}

static void
vayu_log(const char *format, ...)
{
	char line[1024];	/* a log line; the boot-arg buffer is args[8192] in the constructor */
	size_t length;
	int prefix;
	va_list ap;

	prefix = snprintf(line, sizeof(line), "vayu-replay-f38b[%d]: ", (int)getpid());
	if (prefix < 0) {
		return;
	}
	if ((size_t)prefix >= sizeof(line)) {
		prefix = (int)sizeof(line) - 1;
	}
	va_start(ap, format);
	vsnprintf(line + prefix, sizeof(line) - (size_t)prefix, format, ap);
	va_end(ap);
	length = strlen(line);
	if (length + 1 < sizeof(line)) {
		line[length++] = '\n';
		line[length] = '\0';
	}
	if (vayu_log_console >= 0) {
		(void)write(vayu_log_console, line, length);
	}
	if (vayu_log_file >= 0) {
		(void)write(vayu_log_file, line, length);
	}
}

static void
vayu_log_open(void)
{
	/* /dev/console is the one place a daemon's early line is still visible on the phone; it can
	 * refuse (no entitlement, no console), and then only the file has it. */
	vayu_log_console = open(VAYU_CONSOLE_PATH, O_WRONLY | O_NOCTTY);
	vayu_log_file = open(VAYU_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (vayu_log_file >= 0) { (void)fchmod(vayu_log_file, 0666); }
	if (vayu_log_file < 0) {
		/* a file left by an earlier boot as another user; say so while the console still can */
		vayu_log("log file %s: %s (console only)", VAYU_LOG_PATH, strerror(errno));
	}
}

static const char *
vayu_fourcc(uint32_t codec, char text[8])
{
	unsigned int i;

	for (i = 0; i < 4; i++) {
		unsigned char c = (unsigned char)(codec >> (24 - 8 * i));

		text[i] = c >= 0x20 && c < 0x7f ? (char)c : '?';
	}
	text[4] = '\0';
	return text;
}

/* a CFString as C text, for the log; never returns NULL */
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

/* ---- 1 + 2: the codec, and the threads it may use ---------------------------------------------- */

/*
 * com.apple.VideoProcessing is the domain VCPHEVC reads its own options from (the shipped plist is
 * in/com.apple.VideoProcessing.plist). Set for the current user, which is what the codec reads in
 * the process that will encode; when running as root also for every user, because a daemon started
 * by launchd may not have a user preference domain of its own yet.
 */
static void
vayu_write_video_processing_preferences(int threads)
{
	CFStringRef application = CFSTR("com.apple.VideoProcessing");
	CFStringRef threading = CFSTR("auto");
	char digits[16];
	CFStringRef max_threads;
	Boolean current, any = false;

	snprintf(digits, sizeof(digits), "%d", threads);
	max_threads = CFStringCreateWithCString(kCFAllocatorDefault, digits, kCFStringEncodingUTF8);
	if (max_threads == NULL) {
		vayu_log("com.apple.VideoProcessing: no string for max-threads=%d", threads);
		return;
	}
	CFPreferencesSetAppValue(CFSTR("threading"), threading, application);
	CFPreferencesSetAppValue(CFSTR("max-threads"), max_threads, application);
	current = CFPreferencesAppSynchronize(application);
	if (geteuid() == 0) {
		CFPreferencesSetValue(CFSTR("threading"), threading, application,
		    kCFPreferencesAnyUser, kCFPreferencesAnyHost);
		CFPreferencesSetValue(CFSTR("max-threads"), max_threads, application,
		    kCFPreferencesAnyUser, kCFPreferencesAnyHost);
		any = CFPreferencesAppSynchronize(application);
	}
	vayu_log("com.apple.VideoProcessing: threading=auto, max-threads=%s (synced %s%s)", digits,
	    current ? "yes" : "no", geteuid() == 0 ? (any ? ", any-user yes" : ", any-user no") : "");
	CFRelease(max_threads);
}

/* whether VideoToolbox already lists an encoder with this id (someone else may have registered it) */
static bool
vayu_encoder_listed(CFStringRef identifier)
{
	CFArrayRef list = NULL;
	bool found = false;
	CFIndex i, count;

	if (VTCopyVideoEncoderList(NULL, &list) != noErr || list == NULL) {
		return false;
	}
	count = CFArrayGetCount(list);
	for (i = 0; i < count; i++) {
		CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
		CFStringRef listed;

		if (entry == NULL || CFGetTypeID(entry) != CFDictionaryGetTypeID()) {
			continue;
		}
		listed = (CFStringRef)CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderID);
		if (listed != NULL && CFGetTypeID(listed) == CFStringGetTypeID() &&
		    CFStringCompare(listed, identifier, 0) == kCFCompareEqualTo) {
			found = true;
			break;
		}
	}
	CFRelease(list);
	return found;
}

/* one line per encoder in the registry: this is the proof that the registration is in the process */
static void
vayu_log_encoder_list(void)
{
	CFArrayRef list = NULL;
	CFIndex i, count;
	OSStatus status = VTCopyVideoEncoderList(NULL, &list);

	if (status != noErr || list == NULL) {
		vayu_log("VTCopyVideoEncoderList: %d, so the registry cannot be listed", (int)status);
		return;
	}
	count = CFArrayGetCount(list);
	vayu_log("VideoToolbox lists %ld encoder(s) in this process:", (long)count);
	for (i = 0; i < count; i++) {
		CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
		CFStringRef identifier, name;
		CFBooleanRef hardware;
		CFTypeRef codec_value;
		char identifier_text[128], name_text[128], codec_text[8];
		uint32_t codec = 0;
		long number = 0;
		char codec_line[8];

		if (entry == NULL || CFGetTypeID(entry) != CFDictionaryGetTypeID()) {
			continue;
		}
		identifier = (CFStringRef)CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderID);
		name = (CFStringRef)CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderName);
		hardware = (CFBooleanRef)CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated);
		codec_value = CFDictionaryGetValue(entry, kVTVideoEncoderList_CodecType);
		if (codec_value != NULL && CFGetTypeID(codec_value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)codec_value, kCFNumberSInt32Type, &codec);
		}
		if (codec != 0) {
			snprintf(codec_line, sizeof(codec_line), "%s", vayu_fourcc(codec, codec_text));
		} else {
			snprintf(codec_line, sizeof(codec_line), "?");
		}
		if (hardware != NULL && CFGetTypeID(hardware) == CFBooleanGetTypeID()) {
			number = CFBooleanGetValue(hardware) ? 1 : 0;
		}
		vayu_log("  '%s' id=%s hardware=%s name=%s", codec_line,
		    vayu_cftext((CFTypeRef)identifier, identifier_text, sizeof(identifier_text)),
		    hardware == NULL ? "?" : (number ? "yes" : "no"),
		    vayu_cftext((CFTypeRef)name, name_text, sizeof(name_text)));
	}
	CFRelease(list);
}

/*
 * Load a codec bundle, take its create function by name, and register it. The bundle is never
 * dlclose'd: the function pointer VideoToolbox now holds points into it.
 *
 * The info dictionary deliberately carries all four keys iOS 27 VideoToolbox reads:
 *   kVTVideoEncoderList_EncoderID            = identifier
 *   kVTVideoEncoderList_EncoderName          = human-readable name
 *   kVTVideoEncoderList_IsHardwareAccelerated = kCFBooleanFalse  (explicit software!)
 *   kVTVideoEncoderList_CodecType            = codec FourCC as CFNumber
 * Without the explicit IsHardwareAccelerated=false iOS 27 lists the encoder as hardware=? and a
 * session with no EncoderID keeps choosing the absent AppleH16 hardware path.
 */
static bool
vayu_register_encoder(uint32_t codec, const char *bundle, const char *symbol, CFStringRef identifier,
    CFStringRef name, const char *what)
{
	void *codec_handle, *video_toolbox, *create;
	vayu_register_encoder_fn register_encoder;
	char identifier_text[128], codec_text[8], name_text[128];
	CFDictionaryRef info;
	CFNumberRef codec_number;
	int32_t codec_value = (int32_t)codec;
	int32_t status;
	const void *keys[4];
	const void *values[4];

	codec_handle = dlopen(bundle, RTLD_NOW | RTLD_LOCAL);
	if (codec_handle == NULL) {
		vayu_log("%s: dlopen(%s): %s", what, bundle, vayu_dlerror());
		return false;
	}
	create = dlsym(codec_handle, symbol);
	video_toolbox = dlopen(VAYU_VIDEOTOOLBOX, RTLD_NOW | RTLD_GLOBAL);
	register_encoder = video_toolbox != NULL ?
	    (vayu_register_encoder_fn)dlsym(video_toolbox, "VTRegisterVideoEncoderWithInfo") : NULL;
	if (create == NULL || register_encoder == NULL) {
		vayu_log("%s: %s; not registered", what, create == NULL ?
		    "the bundle does not export the create function" :
		    "VideoToolbox does not export VTRegisterVideoEncoderWithInfo");
		return false;
	}
	codec_number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &codec_value);
	if (codec_number == NULL) {
		vayu_log("%s: no CFNumber for codec '%s'; not registered", what,
		    vayu_fourcc(codec, codec_text));
		return false;
	}
	keys[0] = kVTVideoEncoderList_EncoderID;
	keys[1] = kVTVideoEncoderList_EncoderName;
	keys[2] = kVTVideoEncoderList_IsHardwareAccelerated;
	keys[3] = kVTVideoEncoderList_CodecType;
	values[0] = identifier;
	values[1] = name;
	values[2] = kCFBooleanFalse;
	values[3] = codec_number;
	info = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	if (info == NULL) {
		CFRelease(codec_number);
		vayu_log("%s: no dictionary for the encoder info", what);
		return false;
	}
	status = register_encoder(codec, info, create);
	CFRelease(info);
	CFRelease(codec_number);
	vayu_log("%s: VTRegisterVideoEncoderWithInfo('%s', id=%s, name=\"%s\", "
	    "IsHardwareAccelerated=false, CodecType='%s', create=%s) -> %d", what,
	    vayu_fourcc(codec, codec_text),
	    vayu_cftext((CFTypeRef)identifier, identifier_text, sizeof(identifier_text)),
	    vayu_cftext((CFTypeRef)name, name_text, sizeof(name_text)),
	    codec_text, symbol, (int)status);
	return status == 0;
}

/*
 * The HEVC encoder of VCPHEVC.videocodec: the decoder in that bundle is what decodes every HEIC
 * picture on this phone, and the encoder next to it is never registered by iOS.
 */
static void
vayu_register_hevc(void)
{
	CFStringRef identifier = CFSTR(VAYU_HEVC_ID);
	CFStringRef name = CFSTR("HEVC (VCPHEVC, software)");

	if (vayu_encoder_listed(identifier)) {
		vayu_log("HEVC: %s is already registered in this process; nothing to add", VAYU_HEVC_ID);
		return;
	}
	/* f32d: VCPHEVC.videocodec lives inside dyld_shared_cache on iOS 16.5 & iOS 27
	 * (access()/stat() returns ENOENT while dlopen() loads it cleanly!). Try dlopen() directly. */
	if (vayu_register_encoder(VAYU_REPLAY_CODEC_HEVC, VAYU_HEVC_CODEC, VAYU_HEVC_CREATE,
	    identifier, name, "HEVC")) {
		vayu_log("HEVC: the software encoder of VCPHEVC.videocodec is registered for 'hvc1', in "
		    "this process's VideoToolbox registry, so it is visible to the dyld shared cache's "
		    "AVAssetWriter and to /usr/libexec/replayd alike");
	}
}

/* ASCII case-insensitive substring search, for the small encoder-name scoring below. */
static bool
vayu_text_contains(const char *haystack, const char *needle)
{
	size_t needle_length, i, j;

	if (haystack == NULL || needle == NULL) {
		return false;
	}
	needle_length = strlen(needle);
	if (needle_length == 0) {
		return true;
	}
	for (i = 0; haystack[i] != '\0'; i++) {
		for (j = 0; j < needle_length; j++) {
			char a = haystack[i + j];

			if (a == '\0' ||
			    vayu_replay_tolower(a) != vayu_replay_tolower(needle[j])) {
				break;
			}
		}
		if (j == needle_length) {
			return true;
		}
	}
	return false;
}

/* The EncoderID to force in kVTVideoEncoderSpecification_EncoderID on a retry. */
static const char *
vayu_software_encoder_id(void)
{
	return vayu_software_id[0] != '\0' ? vayu_software_id :
	    VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID;
}

/*
 * Score one VTCopyVideoEncoderList entry as "our software HEVC encoder". The list contains
 * Apple's hardware encoders and the dynamically registered VCPHEVC one; on iOS 27 the ID that is
 * listed can be the anonymous "anon-5" rather than the identifier we passed in, and
 * IsHardwareAccelerated can be missing ("hardware=?" in f32d). A hardware entry is never chosen.
 */
static int
vayu_software_encoder_score(CFDictionaryRef entry)
{
	CFTypeRef codec_value, hardware_value, id_value, name_value;
	char identifier[128], name[256];
	int32_t codec = 0;
	int score = 0;

	if (entry == NULL || CFGetTypeID(entry) != CFDictionaryGetTypeID()) {
		return -1;
	}
	codec_value = CFDictionaryGetValue(entry, kVTVideoEncoderList_CodecType);
	if (codec_value == NULL || CFGetTypeID(codec_value) != CFNumberGetTypeID() ||
	    !CFNumberGetValue((CFNumberRef)codec_value, kCFNumberSInt32Type, &codec)) {
		return -1;
	}
	if ((uint32_t)codec != (uint32_t)VAYU_REPLAY_CODEC_HEVC) {
		return -1;
	}
	hardware_value = CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated);
	if (hardware_value != NULL && CFGetTypeID(hardware_value) == CFBooleanGetTypeID()) {
		if (CFBooleanGetValue((CFBooleanRef)hardware_value)) {
			return -1;	/* a real hardware encoder: never selected as ours */
		}
		score += 50;		/* explicitly hardware=false */
	}
	id_value = CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderID);
	if (id_value == NULL || CFGetTypeID(id_value) != CFStringGetTypeID() ||
	    !CFStringGetCString((CFStringRef)id_value, identifier, sizeof(identifier),
	    kCFStringEncodingUTF8)) {
		identifier[0] = '\0';
	}
	name_value = CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderName);
	if (name_value == NULL || CFGetTypeID(name_value) != CFStringGetTypeID() ||
	    !CFStringGetCString((CFStringRef)name_value, name, sizeof(name),
	    kCFStringEncodingUTF8)) {
		name[0] = '\0';
	}
	if (strcmp(identifier, VAYU_HEVC_ID) == 0) {
		score += 500;
	} else if (strncmp(identifier, "anon-", 5) == 0) {
		score += 30;
	}
	if (vayu_text_contains(name, "VCPHEVC") || vayu_text_contains(name, "software")) {
		score += 100;
	}
	if (vayu_text_contains(name, "Dynamically Registered")) {
		score += 80;
	}
	if (vayu_text_contains(name, "hvc1")) {
		score += 40;
	}
	if (vayu_text_contains(name, "Depth") || vayu_text_contains(name, "Disparity") ||
	    vayu_text_contains(name, "Muxed") || vayu_text_contains(name, "Alpha")) {
		score -= 1000;
	}
	return score;
}

/*
 * After registration, ask VTCopyVideoEncoderList what ID this process actually lists for 'hvc1'
 * and remember that ID for the explicit-EncoderID retry. On iOS 27 it is often "anon-5".
 */
static void
vayu_capture_software_encoder_id(void)
{
	CFArrayRef list = NULL;
	CFIndex i, count;
	OSStatus status = VTCopyVideoEncoderList(NULL, &list);
	int best_score = -1;
	char best[VAYU_ENCODER_ID_MAX] = "";

	if (status != noErr || list == NULL) {
		vayu_log("HEVC: VTCopyVideoEncoderList failed (%d); software EncoderID fallback is %s",
		    (int)status, VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID);
		return;
	}
	count = CFArrayGetCount(list);
	for (i = 0; i < count; i++) {
		CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
		CFTypeRef id_value;
		char identifier[VAYU_ENCODER_ID_MAX];
		int score = vayu_software_encoder_score(entry);

		/* Also capture any software avc1 encoder (e.g. iOS 27 built-in anon-1 hardware=no) */
		{
			CFTypeRef ct = CFDictionaryGetValue(entry, kVTVideoEncoderList_CodecType);
			CFTypeRef hw = CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated);
			CFTypeRef eid = CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderID);
			int32_t cval = 0;
			if (vayu_software_avc_id[0] == '\0' && ct != NULL &&
			    CFGetTypeID(ct) == CFNumberGetTypeID() &&
			    CFNumberGetValue((CFNumberRef)ct, kCFNumberSInt32Type, &cval) &&
			    (uint32_t)cval == kCMVideoCodecType_H264 &&
			    hw != NULL && CFGetTypeID(hw) == CFBooleanGetTypeID() &&
			    !CFBooleanGetValue((CFBooleanRef)hw) &&
			    eid != NULL && CFGetTypeID(eid) == CFStringGetTypeID() &&
			    CFStringGetCString((CFStringRef)eid, identifier, sizeof(identifier), kCFStringEncodingUTF8) &&
			    identifier[0] != '\0') {
				snprintf(vayu_software_avc_id, sizeof(vayu_software_avc_id), "%s", identifier);
				vayu_log("AVC: software EncoderID captured from VTCopyVideoEncoderList: '%s' (hardware=no)", vayu_software_avc_id);
			}
		}
		if (score <= best_score || score <= 0) {
			continue;
		}
		id_value = CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderID);
		if (id_value == NULL || CFGetTypeID(id_value) != CFStringGetTypeID() ||
		    !CFStringGetCString((CFStringRef)id_value, identifier,
		    sizeof(identifier), kCFStringEncodingUTF8) || identifier[0] == '\0') {
			continue;
		}
		best_score = score;
		snprintf(best, sizeof(best), "%s", identifier);
	}
	CFRelease(list);
	if (best[0] != '\0') {
		snprintf(vayu_software_id, sizeof(vayu_software_id), "%s", best);
		vayu_log("HEVC: software EncoderID captured from VTCopyVideoEncoderList: '%s' (score %d); "
		    "retries will force kVTVideoEncoderSpecification_EncoderID to it", vayu_software_id,
		    best_score);
	} else {
		vayu_log("HEVC: no software 'hvc1' entry matched in VTCopyVideoEncoderList; retries will "
		    "force EncoderID=%s", VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID);
	}
}

/*
 * Every .videocodec in the system directory is named in the log, and each one is asked whether it
 * carries an H.264 software encoder -- iOS ships none for this phone, but an image that has one
 * should be used rather than the HEVC fallback. H264VideoEncoder_CreateInstance and
 * AVCVideoEncoder_CreateInstance are the shapes such an encoder would have; VCPH264RegisterEncoder
 * is only a register hook (the shape VCPHEVC's own is), cannot be called without its signature, and
 * is therefore reported and not called.
 */
static void
vayu_scan_video_codecs(void)
{
	static const char *const create_symbols[] = {
		"H264VideoEncoder_CreateInstance",
		"AVCVideoEncoder_CreateInstance",
	};
	static const char *const register_symbols[] = {
		"VCPH264RegisterEncoder",
	};
	/* 512 per path, not 256: the directory name plus a NAME_MAX (255) file name is 284, and a
	 * snprintf() that the compiler cannot prove fits is a -Wformat-truncation warning on the
	 * real clang build too. 32 bundles x 512 is 16 KB of constructor stack, which is nothing. */
	char bundles[32][512];
	unsigned int count = 0, i;
	size_t j;
	DIR *directory;
	struct dirent *entry;

	if (vayu_encoder_listed(CFSTR(VAYU_H264_ID))) {
		vayu_log("H.264: %s is already registered in this process", VAYU_H264_ID);
		return;
	}
	directory = opendir(VAYU_CODEC_DIRECTORY);
	if (directory == NULL) {
		vayu_log("H.264: opendir(%s): %s", VAYU_CODEC_DIRECTORY, strerror(errno));
		return;
	}
	while ((entry = readdir(directory)) != NULL) {
		size_t length = strlen(entry->d_name);
		const size_t suffix = sizeof(".videocodec") - 1;

		if (length <= suffix ||
		    strcmp(entry->d_name + length - suffix, ".videocodec") != 0) {
			continue;
		}
		vayu_log("codec: %s/%s", VAYU_CODEC_DIRECTORY, entry->d_name);
		if (count < (unsigned int)(sizeof(bundles) / sizeof(bundles[0]))) {
			snprintf(bundles[count], sizeof(bundles[count]), "%s/%s", VAYU_CODEC_DIRECTORY,
			    entry->d_name);
			count++;
		}
	}
	closedir(directory);
	vayu_log("codec: %u .videocodec bundle(s) in %s", count, VAYU_CODEC_DIRECTORY);

	for (i = 0; i < count; i++) {
		void *handle = dlopen(bundles[i], RTLD_NOW | RTLD_LOCAL);

		if (handle == NULL) {
			vayu_log("H.264: dlopen(%s): %s", bundles[i], vayu_dlerror());
			continue;
		}
		for (j = 0; j < sizeof(create_symbols) / sizeof(create_symbols[0]); j++) {
			if (dlsym(handle, create_symbols[j]) == NULL) {
				continue;
			}
			vayu_log("H.264: %s presents %s", bundles[i], create_symbols[j]);
			if (vayu_register_encoder(VAYU_REPLAY_CODEC_H264, bundles[i],
			    create_symbols[j],
			    CFSTR(VAYU_H264_ID), CFSTR("H.264 (VCP, software)"), "H.264")) {
				return;
			}
		}
		for (j = 0; j < sizeof(register_symbols) / sizeof(register_symbols[0]); j++) {
			if (dlsym(handle, register_symbols[j]) != NULL) {
				vayu_log("H.264: %s presents %s, a register hook whose signature is not "
				    "in any SDK here; not called", bundles[i], register_symbols[j]);
			}
		}
	}
	vayu_log("H.264: no software 'avc1' encoder in %s; an 'avc1' request will be retried as 'hvc1' "
	    "(%s)", VAYU_CODEC_DIRECTORY, vayu_cfg.hevc_fallback ? "vayu_replay_hevc_fallback=1" :
	    "fallback off");
}

/* ---- 3a: the session, its hardware-only specification, and the 'avc1' retry -------------------- */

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
	size_t i;

	if (session == NULL) {
		return;
	}
	pthread_mutex_lock(&vayu_session_lock);
	for (i = 0; i < VAYU_SESSION_SLOTS; i++) {
		if (vayu_sessions[i].session == session) {
			vayu_sessions[i].software = software;
			pthread_mutex_unlock(&vayu_session_lock);
			return;
		}
	}
	vayu_sessions[vayu_session_next].session = session;
	vayu_sessions[vayu_session_next].software = software;
	vayu_session_next = (vayu_session_next + 1) % VAYU_SESSION_SLOTS;
	pthread_mutex_unlock(&vayu_session_lock);
}

/* 1 = software, 0 = hardware, -1 = not a session this library created */
static int
vayu_session_software(VTSessionRef session)
{
	size_t i;
	int software = -1;

	if (session == NULL) {
		return -1;
	}
	pthread_mutex_lock(&vayu_session_lock);
	for (i = 0; i < VAYU_SESSION_SLOTS; i++) {
		if (vayu_sessions[i].session == session) {
			software = vayu_sessions[i].software;
			break;
		}
	}
	pthread_mutex_unlock(&vayu_session_lock);
	return software;
}

/* the key as text, for the policy header and the log; "?" if it is not a string at all */
static const char *
vayu_key_text(CFTypeRef key, char *buffer, size_t size)
{
	if (key == NULL || CFGetTypeID(key) != CFStringGetTypeID() ||
	    !CFStringGetCString((CFStringRef)key, buffer, (CFIndex)size, kCFStringEncodingUTF8)) {
		snprintf(buffer, size, "?");
	}
	return buffer;
}

/* a CFTypeRef value as readable text for the diagnostic log; never returns NULL */
static const char *
vayu_value_text(CFTypeRef value, char *buffer, size_t size)
{
	if (value == NULL) {
		snprintf(buffer, size, "(null)");
		return buffer;
	}
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		snprintf(buffer, size, "%s", CFBooleanGetValue((CFBooleanRef)value) ? "true" : "false");
		return buffer;
	}
	if (CFGetTypeID(value) == CFStringGetTypeID()) {
		char text[256];

		if (CFStringGetCString((CFStringRef)value, text, sizeof(text),
		    kCFStringEncodingUTF8)) {
			snprintf(buffer, size, "\"%s\"", text);
		} else {
			snprintf(buffer, size, "\"(unprintable string)\"");
		}
		return buffer;
	}
	if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		long long number = 0;

		if (CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &number)) {
			snprintf(buffer, size, "%lld", number);
		} else {
			snprintf(buffer, size, "(unreadable number)");
		}
		return buffer;
	}
	snprintf(buffer, size, "(CFTypeID %lu)", (unsigned long)CFGetTypeID(value));
	return buffer;
}

/* every key/value of an encoder specification, so live debugging shows exactly what is passed */
static void
vayu_log_specification(const char *label, CFDictionaryRef specification)
{
	CFIndex i, count;
	const void **keys, **values;

	if (specification == NULL) {
		vayu_log("%s: encoder specification is NULL", label);
		return;
	}
	count = CFDictionaryGetCount(specification);
	if (count <= 0) {
		vayu_log("%s: encoder specification is empty", label);
		return;
	}
	keys = (const void **)calloc((size_t)count, sizeof(*keys));
	values = (const void **)calloc((size_t)count, sizeof(*values));
	if (keys == NULL || values == NULL) {
		free((void *)keys);
		free((void *)values);
		vayu_log("%s: encoder specification has %ld key(s) (allocation failed for listing)",
		    label, (long)count);
		return;
	}
	CFDictionaryGetKeysAndValues(specification, keys, values);
	for (i = 0; i < count; i++) {
		char key_text[128], value_text[320];

		if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) {
			snprintf(key_text, sizeof(key_text), "(non-string key)");
		} else {
			vayu_key_text(keys[i], key_text, sizeof(key_text));
		}
		vayu_log("%s:   spec[%ld] %s = %s", label, (long)i, key_text,
		    vayu_value_text(values[i], value_text, sizeof(value_text)));
	}
	free((void *)keys);
	free((void *)values);
}

/* pixel format from the source-image-buffer attributes, for the attempt log */
static void
vayu_pixel_format_text(CFDictionaryRef attributes, char *buffer, size_t size)
{
	CFTypeRef format_value;
	char fourcc[8];

	if (attributes == NULL) {
		snprintf(buffer, size, "source_attributes=(absent) pixelFormat=(none)");
		return;
	}
	format_value = CFDictionaryGetValue(attributes, kCVPixelBufferPixelFormatTypeKey);
	if (format_value == NULL || CFGetTypeID(format_value) != CFNumberGetTypeID()) {
		snprintf(buffer, size, "source_attributes=%ld key(s) pixelFormat=(not set)",
		    (long)CFDictionaryGetCount(attributes));
		return;
	}
	{
		int32_t format = 0;

		if (CFNumberGetValue((CFNumberRef)format_value, kCFNumberSInt32Type, &format)) {
			snprintf(buffer, size, "source_attributes=%ld key(s) pixelFormat=0x%08x '%s'",
			    (long)CFDictionaryGetCount(attributes), (unsigned int)(uint32_t)format,
			    vayu_fourcc((uint32_t)format, fourcc));
		} else {
			snprintf(buffer, size, "source_attributes=%ld key(s) pixelFormat=(unreadable)",
			    (long)CFDictionaryGetCount(attributes));
		}
	}
}

/*
 * f33: build the encoder specification that actually goes to VTCompressionSessionCreate.
 *
 *   - EnableHardwareAcceleratedVideoEncoder is ALWAYS present and explicitly kCFBooleanFalse.
 *     It is never removed: on iOS 27 an absent key makes VideoToolbox attempt the non-existent
 *     hardware encoder and fail with -12912.  (Old f32 code stripped it -- that was the bug.)
 *   - RequireHardwareAcceleratedVideoEncoder is stripped (default false; a caller's true must not
 *     veto the software encoder).  It is counted in *require_removed.
 *   - every other hardware-only tuning key is stripped and counted in *removed.
 *   - *old_enable reports what EnableHardwareAcceleratedVideoEncoder was before: 1 true, 0 false,
 *     -1 absent/unreadable, for the diagnostic log.
 *
 * Returns a new mutable dictionary (never NULL on success), or NULL only if CF allocation failed.
 */
static CFMutableDictionaryRef
vayu_specification_sanitized(CFDictionaryRef specification, int *removed, int *require_removed,
    int *old_enable)
{
	CFMutableDictionaryRef copy;
	CFIndex i, count;
	const void **keys = NULL, **values = NULL;
	CFTypeRef previous;

	*removed = 0;
	*require_removed = 0;
	*old_enable = -1;
	count = specification != NULL ? CFDictionaryGetCount(specification) : 0;
	if (specification != NULL && count > 0) {
		copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, count, specification);
	} else {
		copy = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	if (copy == NULL) {
		return NULL;
	}
	previous = CFDictionaryGetValue(copy, CFSTR(VAYU_ENABLE_HW_KEY));
	if (previous != NULL && CFGetTypeID(previous) == CFBooleanGetTypeID()) {
		*old_enable = CFBooleanGetValue((CFBooleanRef)previous) ? 1 : 0;
	}
	if (specification != NULL && count > 0) {
		keys = (const void **)calloc((size_t)count, sizeof(*keys));
		values = (const void **)calloc((size_t)count, sizeof(*values));
		if (keys == NULL || values == NULL) {
			free((void *)keys);
			free((void *)values);
			vayu_log("session: cannot allocate key list for the encoder specification; "
			    "only EnableHardwareAcceleratedVideoEncoder=false is applied");
		} else {
			CFDictionaryGetKeysAndValues(specification, keys, values);
			for (i = 0; i < count; i++) {
				char key_text[128];
				enum vayu_replay_spec_action action;

				if (keys[i] == NULL ||
				    CFGetTypeID(keys[i]) != CFStringGetTypeID()) {
					continue;
				}
				vayu_key_text(keys[i], key_text, sizeof(key_text));
				action = vayu_replay_spec_action_for_key(key_text);
				if (action == VAYU_REPLAY_SPEC_SET_FALSE) {
					if (strcmp(key_text, VAYU_ENABLE_HW_KEY) != 0) {
						/* non-canonical spelling: drop it, the canonical
						 * key is set to false below */
						CFDictionaryRemoveValue(copy, keys[i]);
						(*removed)++;
						vayu_log("session: %s (non-canonical "
						    "EnableHardwareAcceleratedVideoEncoder spelling) "
						    "removed; canonical key forced false", key_text);
					}
					continue;
				}
				if (action == VAYU_REPLAY_SPEC_REMOVE) {
					bool is_require = vayu_replay_casecmp(key_text,
					    VAYU_REQUIRE_HW_KEY) == 0;

					CFDictionaryRemoveValue(copy, keys[i]);
					(*removed)++;
					if (is_require) {
						(*require_removed)++;
						vayu_log("session: %s removed from the encoder "
						    "specification (a software encoder must not be "
						    "required; retry sets it false)", key_text);
					} else {
						vayu_log("session: %s removed from the encoder "
						    "specification (hardware-only, a software "
						    "encoder cannot answer it)", key_text);
					}
				}
			}
			free((void *)keys);
			free((void *)values);
		}
	}
	/* ALWAYS explicit false, inserted if it was absent; never stripped. */
	CFDictionarySetValue(copy, CFSTR(VAYU_ENABLE_HW_KEY), kCFBooleanFalse);
	if (*old_enable == 1) {
		vayu_log("session: EnableHardwareAcceleratedVideoEncoder was true -> forced to false "
		    "(kept explicitly in the specification, NOT removed)");
	} else if (*old_enable == 0) {
		vayu_log("session: EnableHardwareAcceleratedVideoEncoder kept explicitly false "
		    "(NOT removed)");
	} else {
		vayu_log("session: EnableHardwareAcceleratedVideoEncoder inserted explicitly false "
		    "(was absent; NOT removed, iOS 27 otherwise tries the absent hardware encoder)");
	}
	return copy;
}

/*
 * f33 retry specification: both hardware flags explicitly false and kVTVideoEncoderSpecification_
 * EncoderID set to the software encoder ID actually listed by VideoToolbox for our hvc1 encoder.
 */
static CFMutableDictionaryRef
vayu_specification_for_retry(CFDictionaryRef base, const char *encoder_id)
{
	CFMutableDictionaryRef retry;
	CFStringRef identifier;

	if (base == NULL) {
		retry = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	} else {
		retry = CFDictionaryCreateMutableCopy(kCFAllocatorDefault,
		    CFDictionaryGetCount(base), base);
	}
	if (retry == NULL) {
		return NULL;
	}
	CFDictionarySetValue(retry, CFSTR(VAYU_ENABLE_HW_KEY), kCFBooleanFalse);
	CFDictionarySetValue(retry, CFSTR(VAYU_REQUIRE_HW_KEY), kCFBooleanFalse);
	identifier = CFStringCreateWithCString(kCFAllocatorDefault,
	    encoder_id != NULL ? encoder_id : "", kCFStringEncodingUTF8);
	if (identifier != NULL) {
		CFDictionarySetValue(retry, kVTVideoEncoderSpecification_EncoderID, identifier);
		CFRelease(identifier);
	} else {
		vayu_log("session: cannot make CFString for software EncoderID '%s'; retrying with "
		    "hardware flags false only", encoder_id != NULL ? encoder_id : "(null)");
	}
	return retry;
}

/* one VTCompressionSessionCreate attempt, logged completely before and after the call */
static OSStatus
vayu_create_attempt(int attempt, const char *what, CFAllocatorRef allocator, int32_t width,
    int32_t height, CMVideoCodecType codec_type, CFDictionaryRef specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    VTCompressionSessionRef *session_out)
{
	char label[96], codec_text[8], pixel_text[192];
	OSStatus status;

	snprintf(label, sizeof(label), "session: attempt %d (%s)", attempt, what);
	vayu_pixel_format_text(source_image_buffer_attributes, pixel_text, sizeof(pixel_text));
	vayu_log("%s: codec='%s' (0x%08x) width=%d height=%d %s encoder_spec=%ld key(s)",
	    label, vayu_fourcc((uint32_t)codec_type, codec_text), (unsigned int)(uint32_t)codec_type,
	    (int)width, (int)height, pixel_text,
	    specification != NULL ? (long)CFDictionaryGetCount(specification) : 0L);
	vayu_log_specification(label, specification);
	status = vayu_original_create(allocator, width, height, codec_type, specification,
	    source_image_buffer_attributes, compressed_data_allocator, output_callback,
	    output_callback_refcon, session_out);
	/* *session_out is only read when the call succeeded: on failure the contract does not promise
	 * VideoToolbox wrote it, and a hook must not read a caller's uninitialised pointer. */
	if (status == noErr) {
		vayu_log("%s: VTCompressionSessionCreate -> OSStatus 0 (session=%p)", label,
		    (void *)(session_out != NULL ? *session_out : NULL));
	} else {
		vayu_log("%s: VTCompressionSessionCreate -> OSStatus %d (no session)", label,
		    (int)status);
	}
	return status;
}

/*
 * -12100 on a software session for a hardware-only tuning key: the caller is told the property was
 * taken, and the log says what was really answered. Everything else is passed through untouched,
 * because a masked allocation or invalid-session error is a broken file, not a saved one.
 */
static bool
vayu_is_optional_tuning_prop(const char *prop_key)
{
	static const char *const tuning[] = {
		"ProfileLevel",
		"ExpectedFrameRate",
		"MaxKeyFrameInterval",
		"RealTime",
		"SpatialAdaptiveQPLevel",
		"SuggestedLookAheadFrameCount",
		"VBVMaxBitRate",
		"ConstantQualityFactor",
		"HDRMetadataInsertionMode",
		"AllowFrameReordering",
		"DataRateLimits",
		"Priority",
		"H264EntropyMode",
		"BaseLayerFrameRate",
		"PowerEfficient",
		"AverageNonDroppableFrameRate",
		"MaxFrameDelayCount",
	};
	if (prop_key == NULL || prop_key[0] == '\0') {
		return false;
	}
	if (vayu_replay_is_hw_only_prop(prop_key)) {
		return true;
	}
	for (size_t i = 0; i < sizeof(tuning) / sizeof(tuning[0]); i++) {
		if (strcasecmp(prop_key, tuning[i]) == 0) {
			return true;
		}
	}
	return false;
}

static int
vayu_session_is_software_lazy(VTSessionRef session)
{
	int software = vayu_session_software(session);
	if (software != -1 || session == NULL) {
		return software;
	}
	CFTypeRef using_hw = NULL;
	OSStatus qst = VTSessionCopyProperty(session, CFSTR("UsingHardwareAcceleratedVideoEncoder"),
	    kCFAllocatorDefault, &using_hw);
	int is_sw = 0;
	if (qst != noErr) {
		is_sw = 1;
	} else {
		is_sw = (using_hw != kCFBooleanTrue) ? 1 : 0;
		if (using_hw != NULL) {
			CFRelease(using_hw);
		}
	}
	if (is_sw) {
		vayu_session_note(session, 1);
	}
	return is_sw;
}

static OSStatus
vayu_session_set_property(VTSessionRef session, CFStringRef key, CFTypeRef value)
{
	char key_text[128];
	const char *text;
	int software;
	OSStatus status;

	if (vayu_original_set_property == NULL) {
		return -12903;	/* kVTInvalidSessionErr: a hook without its original must not pretend */
	}
	text = vayu_key_text((CFTypeRef)key, key_text, sizeof(key_text));
	software = vayu_session_software(session);
	status = vayu_original_set_property(session, key, value);
	if (status == noErr) {
		return status;
	}
	if (software == -1) {
		software = vayu_session_is_software_lazy(session);
	}
	if (software == 1 && (status == -12900 || status == -12100 || status == -12901)) {
		vayu_log("session: VTSessionSetProperty(%s) on software session -> %d (softened to 0)", text, (int)status);
		return noErr;
	}
	if (software == 1 && status == -12902 && vayu_is_optional_tuning_prop(text)) {
		vayu_log("session: VTSessionSetProperty(%s) on software session -> -12902 (optional tuning key softened to 0)", text);
		return noErr;
	}
	if (software == 1 && vayu_replay_is_hw_only_prop(text) &&
	    vayu_replay_should_soften_status((int32_t)status, software)) {
		vayu_log("session: %s on a software session answered %d; reported as success (the key "
		    "tunes hardware that is not there)", text, (int)status);
		return noErr;
	}
	if (software == 1 && status != noErr) {
		vayu_log("session: VTSessionSetProperty(%s) on software session returned %d (unsoftened)", text, (int)status);
	}
	return status;
}

/*
 * (f36) Hook VTSessionSetProperties (plural): AVAssetWriter / FigAssetWriter pushes ReplayKit's
 * AVVideoCompressionPropertiesKey dictionary via VTSessionSetProperties; without this hook, the
 * first unsupported HW-only tuning key aborts the whole dictionary apply.
 */
static OSStatus
vayu_session_set_properties(VTSessionRef session, CFDictionaryRef property_dictionary)
{
	if (vayu_original_set_properties == NULL) {
		return -12903;
	}
	if (property_dictionary == NULL) {
		return vayu_original_set_properties(session, property_dictionary);
	}
	int software = vayu_session_software(session);
	if (software != 1) {
		OSStatus st = vayu_original_set_properties(session, property_dictionary);
		if (st == noErr || (st != -12900 && st != -12100 && st != -12901 && st != -12902)) {
			return st;
		}
		software = vayu_session_is_software_lazy(session);
		if (software != 1) {
			return st;
		}
	}
	CFIndex count = CFDictionaryGetCount(property_dictionary);
	if (count <= 0) {
		return noErr;
	}
	const void **keys = (const void **)calloc((size_t)count, sizeof(*keys));
	const void **values = (const void **)calloc((size_t)count, sizeof(*values));
	if (keys == NULL || values == NULL) {
		free((void *)keys);
		free((void *)values);
		return vayu_original_set_properties(session, property_dictionary);
	}
	CFDictionaryGetKeysAndValues(property_dictionary, keys, values);
	OSStatus worst = noErr;
	for (CFIndex i = 0; i < count; i++) {
		if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) {
			continue;
		}
		OSStatus st = vayu_session_set_property(session, (CFStringRef)keys[i], values[i]);
		if (st != noErr && worst == noErr) {
			worst = st;
		}
	}
	free((void *)keys);
	free((void *)values);
	return worst;
}

/*
 * The create hook (f33).
 *
 *  1. Rewrite the encoder specification: EnableHardwareAcceleratedVideoEncoder explicitly false
 *     (NEVER removed), RequireHardwareAcceleratedVideoEncoder stripped, other hardware-only tuning
 *     keys stripped.  Log every key/value and the pixel format.
 *  2. Call VTCompressionSessionCreate; log the exact OSStatus.
 *  3. On -12912 / -12908 / -12902, ask vayu_replay_retry_plan_for_failure() what to do:
 *       'hvc1' -> retry 'hvc1' with captured software EncoderID + both flags false;
 *       'avc1' -> retry 'hvc1' with captured software EncoderID + both flags false (when
 *       vayu_replay_hevc_fallback=1).
 *     The retry is logged with its own exact OSStatus.  No second retry is attempted.
 *  4. Remember the session as software so the property hook above can soften -12100 safely.
 */
static OSStatus
vayu_compression_session_create(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    VTCompressionSessionRef *session_out)
{
	CFMutableDictionaryRef specification;
	CFMutableDictionaryRef retry_specification = NULL;
	CFTypeRef hardware = NULL;
	OSStatus status;
	char codec_text[8];
	int removed = 0, require_removed = 0, old_enable = -1;
	int software = 1, retried = 0, fell_back = 0;

	if (vayu_original_create == NULL) {
		return -12908;	/* kVTCouldNotFindVideoEncoderErr: no original, no session */
	}
	specification = vayu_specification_sanitized(encoder_specification, &removed,
	    &require_removed, &old_enable);
	if (specification == NULL) {
		vayu_log("session: no mutable encoder specification (allocation failed); '%s' %dx%d "
		    "cannot be created", vayu_fourcc((uint32_t)codec_type, codec_text), (int)width,
		    (int)height);
		return -12104;	/* kVTAllocationFailedErr */
	}
	vayu_fourcc((uint32_t)codec_type, codec_text);
	vayu_log("session: request codec='%s' %dx%d: spec rewritten (EnableHardware=false%s, "
	    "Require stripped=%d, total removed=%d, caller spec keys=%ld)", codec_text,
	    (int)width, (int)height,
	    old_enable == 1 ? " [was true]" : old_enable == 0 ? " [was false]" : " [was absent]",
	    require_removed, removed,
	    encoder_specification != NULL ? (long)CFDictionaryGetCount(encoder_specification) : 0L);

	status = vayu_create_attempt(1, "initial", allocator, width, height, codec_type,
	    specification, source_image_buffer_attributes, compressed_data_allocator,
	    output_callback, output_callback_refcon, session_out);
	if (status == noErr && (session_out == NULL || *session_out == NULL)) {
		vayu_log("session: attempt 1 returned noErr but session_out is NULL");
	}
	if (status != noErr) {
		struct vayu_replay_retry_plan plan;
		char failed_codec[8];

		snprintf(failed_codec, sizeof(failed_codec), "%s",
		    vayu_fourcc((uint32_t)codec_type, codec_text));
		if (vayu_replay_retry_plan_for_failure(&vayu_cfg, (uint32_t)codec_type,
		    (int32_t)status, 0, vayu_software_encoder_id(), &plan)) {
			OSStatus retry;

			vayu_log("session: attempt 1 '%s' failed OSStatus %d; retrying as '%s' with "
			    "kVTVideoEncoderSpecification_EncoderID='%s', "
			    "EnableHardwareAcceleratedVideoEncoder=false, "
			    "RequireHardwareAcceleratedVideoEncoder=false",
			    failed_codec, (int)status,
			    vayu_fourcc(plan.codec_type, codec_text), plan.encoder_id);
			retry_specification = vayu_specification_for_retry(specification,
			    plan.encoder_id);
			if (retry_specification == NULL) {
				vayu_log("session: cannot allocate the retry specification; reporting "
				    "original OSStatus %d", (int)status);
			} else {
				retried = 1;
				retry = vayu_create_attempt(2, "software-EncoderID retry", allocator,
				    width, height, (CMVideoCodecType)plan.codec_type,
				    retry_specification, source_image_buffer_attributes,
				    compressed_data_allocator, output_callback,
				    output_callback_refcon, session_out);
				if (retry == noErr) {
					status = retry;
					fell_back = 1;
					codec_type = (CMVideoCodecType)plan.codec_type;
					vayu_log("session: attempt 2 succeeded with '%s' and "
					    "EncoderID='%s'; recording can proceed as HEVC",
					    vayu_fourcc((uint32_t)codec_type, codec_text),
					    plan.encoder_id);
				} else {
					vayu_log("session: attempt 2 failed OSStatus %d; reporting "
					    "the original OSStatus %d (codec '%s')", (int)retry,
					    (int)status, failed_codec);
					vayu_log_specification("session: failed retry specification",
					    retry_specification);
				}
				CFRelease(retry_specification);
				retry_specification = NULL;
			}
		} else {
			vayu_log("session: attempt 1 failed OSStatus %d; retry policy says no retry "
			    "(codec='%s', enc=%d, hevc_fallback=%d)", (int)status, failed_codec,
			    vayu_cfg.enc, vayu_cfg.hevc_fallback);
		}
	}
	CFRelease(specification);
	if (status != noErr || session_out == NULL || *session_out == NULL) {
		return status;
	}
	if (VTSessionCopyProperty(*session_out, CFSTR("UsingHardwareAcceleratedVideoEncoder"),
	    kCFAllocatorDefault, &hardware) == noErr && hardware != NULL &&
	    CFGetTypeID(hardware) == CFBooleanGetTypeID()) {
		software = CFBooleanGetValue((CFBooleanRef)hardware) ? 0 : 1;
	}
	if (hardware != NULL) {
		CFRelease(hardware);
	}
	if (removed > 0 || retried || fell_back) {
		software = 1;	/* we changed what was asked for, so the session is ours to soften */
	}
	vayu_session_note(*session_out, software);
	vayu_log("session: '%s' %dx%d created (%s%s%s)", vayu_fourcc((uint32_t)codec_type, codec_text),
	    (int)width, (int)height, software ? "software" : "hardware",
	    removed > 0 ? ", hardware-only keys dropped" : "",
	    fell_back ? ", software EncoderID retry succeeded" : "");
	return status;
}

static CFDictionaryRef
vayu_spec_id_only(const char *encoder_id)
{
	const void *k[1];
	const void *v[1];
	CFStringRef id_str;
	CFDictionaryRef d;
	if (encoder_id == NULL || encoder_id[0] == '\0') return NULL;
	id_str = CFStringCreateWithCString(kCFAllocatorDefault, encoder_id, kCFStringEncodingUTF8);
	if (id_str == NULL) return NULL;
	k[0] = CFSTR("EncoderID");
	v[0] = id_str;
	d = CFDictionaryCreate(kCFAllocatorDefault, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFRelease(id_str);
	return d;
}

static OSStatus
vayu_compression_session_create_with_options(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    CFDictionaryRef options, VTCompressionSessionRef *session_out)
{
	CFMutableDictionaryRef specification;
	OSStatus status;
	char codec_text[8];
	int removed = 0, require_removed = 0, old_enable = -1;
	int fell_back = 0;

	if (vayu_original_create_opts == NULL) {
		return -12908;
	}
	specification = vayu_specification_sanitized(encoder_specification, &removed,
	    &require_removed, &old_enable);
	vayu_fourcc((uint32_t)codec_type, codec_text);
	vayu_log("session-opts: request codec='%s' %dx%d opts=%p src_attrs=%p (spec keys=%ld)",
	    codec_text, (int)width, (int)height, (const void *)options,
	    (const void *)source_image_buffer_attributes,
	    encoder_specification != NULL ? (long)CFDictionaryGetCount(encoder_specification) : 0L);

	/* Attempt 1: sanitized spec + caller options */
	status = vayu_original_create_opts(allocator, width, height, codec_type,
	    specification != NULL ? (CFDictionaryRef)specification : encoder_specification,
	    source_image_buffer_attributes, compressed_data_allocator, output_callback,
	    output_callback_refcon, options, session_out);
	vayu_log("session-opts: attempt 1 ('%s' sanitized) -> %d (sess=%p)",
	    codec_text, (int)status, (void *)(session_out != NULL ? *session_out : NULL));

	/* f35: when H.264 is requested, prioritize fast built-in SW avc1 (anon-1, ~20-30 FPS) before slow VCPHEVC hvc1 */
	/* Attempt 2: built-in software avc1 (anon-1, hardware=no) + EnableHardware=false */
	if (status != noErr && vayu_software_avc_id[0] != '\0' && specification != NULL &&
	    codec_type == kCMVideoCodecType_H264) {
		CFMutableDictionaryRef avc_spec = vayu_specification_for_retry(specification, vayu_software_avc_id);
		if (avc_spec != NULL) {
			OSStatus s2 = vayu_original_create_opts(allocator, width, height, kCMVideoCodecType_H264,
			    (CFDictionaryRef)avc_spec, source_image_buffer_attributes, compressed_data_allocator,
			    output_callback, output_callback_refcon, options, session_out);
			vayu_log("session-opts: attempt 2 ('avc1' id='%s' hw=false) -> %d (sess=%p)",
			    vayu_software_avc_id, (int)s2, (void *)(session_out != NULL ? *session_out : NULL));
			CFRelease(avc_spec);
			if (s2 == noErr) { status = s2; codec_type = kCMVideoCodecType_H264; fell_back = 1; }
		}
	}

	/* Attempt 2a (f36): built-in software avc1 EncoderID-only, preserving caller src_attrs & options */
	if (status != noErr && vayu_software_avc_id[0] != '\0' && codec_type == kCMVideoCodecType_H264) {
		CFDictionaryRef id_spec = vayu_spec_id_only(vayu_software_avc_id);
		OSStatus s2a = vayu_original_create_opts(allocator, width, height, kCMVideoCodecType_H264,
		    id_spec, source_image_buffer_attributes, compressed_data_allocator, output_callback,
		    output_callback_refcon, options, session_out);
		vayu_log("session-opts: attempt 2a ('avc1' id-only='%s', caller src/opts) -> %d (sess=%p)",
		    vayu_software_avc_id, (int)s2a, (void *)(session_out != NULL ? *session_out : NULL));
		if (id_spec != NULL) CFRelease(id_spec);
		if (s2a == noErr) { status = s2a; codec_type = kCMVideoCodecType_H264; fell_back = 1; }
	}

	/* Attempt 2b: built-in software avc1 EncoderID-only + null src/opts (fast SW H.264 before VCPHEVC fallback) */
	if (status != noErr && vayu_software_avc_id[0] != '\0' && codec_type == kCMVideoCodecType_H264) {
		CFDictionaryRef id_spec = vayu_spec_id_only(vayu_software_avc_id);
		OSStatus s2b = vayu_original_create_opts(allocator, width, height, kCMVideoCodecType_H264,
		    id_spec, NULL, compressed_data_allocator, output_callback,
		    output_callback_refcon, NULL, session_out);
		vayu_log("session-opts: attempt 2b ('avc1' id-only='%s', null src/opts) -> %d (sess=%p)",
		    vayu_software_avc_id, (int)s2b, (void *)(session_out != NULL ? *session_out : NULL));
		if (id_spec != NULL) CFRelease(id_spec);
		if (s2b == noErr) { status = s2b; codec_type = kCMVideoCodecType_H264; fell_back = 1; }
	}

	/* Attempt 3a (f36): VCPHEVC hvc1 EncoderID-only, preserving caller src_attrs & options (gated on HEVC or hevc_fallback) */
	if (status != noErr && (codec_type == VAYU_REPLAY_CODEC_HEVC || vayu_cfg.hevc_fallback != 0)) {
		CFDictionaryRef id_spec = vayu_spec_id_only(vayu_software_encoder_id());
		OSStatus s3a = vayu_original_create_opts(allocator, width, height, VAYU_REPLAY_CODEC_HEVC,
		    id_spec, source_image_buffer_attributes, compressed_data_allocator, output_callback,
		    output_callback_refcon, options, session_out);
		vayu_log("session-opts: attempt 3a ('hvc1' id-only='%s', caller src/opts) -> %d (sess=%p)",
		    vayu_software_encoder_id(), (int)s3a, (void *)(session_out != NULL ? *session_out : NULL));
		if (id_spec != NULL) CFRelease(id_spec);
		if (s3a == noErr) { status = s3a; codec_type = VAYU_REPLAY_CODEC_HEVC; fell_back = 1; }
	}

	/* Attempt 3b: VCPHEVC hvc1 EncoderID-only + null src/opts */
	if (status != noErr && (codec_type == VAYU_REPLAY_CODEC_HEVC || vayu_cfg.hevc_fallback != 0)) {
		CFDictionaryRef id_spec = vayu_spec_id_only(vayu_software_encoder_id());
		OSStatus s3 = vayu_original_create_opts(allocator, width, height, VAYU_REPLAY_CODEC_HEVC,
		    id_spec, NULL, compressed_data_allocator, output_callback,
		    output_callback_refcon, NULL, session_out);
		vayu_log("session-opts: attempt 3b ('hvc1' id-only='%s', null src/opts) -> %d (sess=%p)",
		    vayu_software_encoder_id(), (int)s3, (void *)(session_out != NULL ? *session_out : NULL));
		if (id_spec != NULL) CFRelease(id_spec);
		if (s3 == noErr) { status = s3; codec_type = VAYU_REPLAY_CODEC_HEVC; fell_back = 1; }
	}

	/* Attempt 4: built-in software avc1 EncoderID-only + null src/opts (fallback if hvc1 failed) */
	if (status != noErr && vayu_software_avc_id[0] != '\0') {
		CFDictionaryRef id_spec = vayu_spec_id_only(vayu_software_avc_id);
		OSStatus s4 = vayu_original_create_opts(allocator, width, height, kCMVideoCodecType_H264,
		    id_spec, NULL, compressed_data_allocator, output_callback,
		    output_callback_refcon, NULL, session_out);
		vayu_log("session-opts: attempt 4 ('avc1' id-only='%s', null src/opts) -> %d (sess=%p)",
		    vayu_software_avc_id, (int)s4, (void *)(session_out != NULL ? *session_out : NULL));
		if (id_spec != NULL) CFRelease(id_spec);
		if (s4 == noErr) { status = s4; codec_type = kCMVideoCodecType_H264; fell_back = 1; }
	}

	/* Attempt 5: hvc1 completely bare (NULL spec, NULL src, NULL opts; gated on HEVC or hevc_fallback) */
	if (status != noErr && (codec_type == VAYU_REPLAY_CODEC_HEVC || vayu_cfg.hevc_fallback != 0)) {
		OSStatus s5 = vayu_original_create_opts(allocator, width, height, VAYU_REPLAY_CODEC_HEVC,
		    NULL, NULL, compressed_data_allocator, output_callback,
		    output_callback_refcon, NULL, session_out);
		vayu_log("session-opts: attempt 5 ('hvc1' bare NULL spec/src/opts) -> %d (sess=%p)",
		    (int)s5, (void *)(session_out != NULL ? *session_out : NULL));
		if (s5 == noErr) { status = s5; codec_type = VAYU_REPLAY_CODEC_HEVC; fell_back = 1; }
	}

	if (specification != NULL) CFRelease(specification);
	if (status == noErr && session_out != NULL && *session_out != NULL) {
		vayu_session_note(*session_out, 1);
		vayu_log("session-opts: READY codec='%s' %dx%d (fell_back=%d)",
		    vayu_fourcc((uint32_t)codec_type, codec_text), (int)width, (int)height, fell_back);
	}
	return status;
}

/* ---- 3b: the patch engine ---------------------------------------------------------------------- */

/*
 * The one page of islands. An island is the four words the patch replaced, then
 *   ldr x16, #8 ; br x16 ; <64-bit address of target+16>
 * which is six instructions and the address: calling it runs the real prologue and continues the
 * real function past the 16 bytes we overwrote.
 */
static uint32_t *
vayu_island_allocate(void)
{
	void *page;

	if (vayu_page_size == 0) {
		vayu_page_size = (size_t)getpagesize();
	}
	/* Fresh RW page per hook so sealing island #1 RX never SIGBUSes island #2 (f32b fix). */
	page = mmap(NULL, vayu_page_size, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED) {
		vayu_log("patch: mmap for the island page: %s", strerror(errno));
		return NULL;
	}
	vayu_island_page = (uint32_t *)page;
	return (uint32_t *)page;
}

/* the island has to be executable before anything can branch to it */
static bool
vayu_island_seal(void)
{
	if (mprotect(vayu_island_page, vayu_page_size, PROT_READ | PROT_EXEC) != 0) {
		vayu_log("patch: mprotect(island, rx): %s", strerror(errno));
		return false;
	}
	sys_icache_invalidate(vayu_island_page, vayu_page_size);
	return true;
}

/*
 * The strict own-page guard: an address whose dladdr() says it belongs to this very image is never
 * written, and neither is an address whose image cannot be named at all. That is what keeps the
 * patch away from our own __TEXT (and from anything else that is not a named system image).
 */
static bool
vayu_is_own_page(const void *address)
{
	Dl_info info;

	if (vayu_page_size == 0) {
		vayu_page_size = (size_t)getpagesize();
	}
	if (address == NULL) {
		return true;
	}
	if (dladdr(address, &info) == 0 || info.dli_fbase == NULL) {
		vayu_log("patch: %p has no image (dladdr); refusing to write it", address);
		return true;
	}
	if ((uintptr_t)info.dli_fbase == vayu_own_image) {
		vayu_log("patch: %p is in our own image (%s); refusing to write it", address,
		    info.dli_fname != NULL ? info.dli_fname : "?");
		return true;
	}
	if (((uintptr_t)address & ~(uintptr_t)(vayu_page_size - 1)) ==
	    ((uintptr_t)(void *)&vayu_is_own_page & ~(uintptr_t)(vayu_page_size - 1))) {
		vayu_log("patch: %p shares a page with our own code; refusing to write it", address);
		return true;
	}
	return false;
}

/* make a page of a system image writable; VM_PROT_COPY is what copies a shared-cache page instead
 * of writing the shared mapping everybody else is looking at */
static bool
vayu_page_writable(void *address, size_t length)
{
	uintptr_t page, end;
	kern_return_t result;

	if (vayu_page_size == 0) {
		vayu_page_size = (size_t)getpagesize();
	}
	page = (uintptr_t)address & ~(uintptr_t)(vayu_page_size - 1);
	end = ((uintptr_t)address + length + vayu_page_size - 1) & ~(uintptr_t)(vayu_page_size - 1);
	result = vm_protect(mach_task_self(), (vm_address_t)page,
	    (vm_size_t)(end - page), FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (result != KERN_SUCCESS) {
		result = vm_protect(mach_task_self(), (vm_address_t)page,
		    (vm_size_t)(end - page), FALSE,
		    VM_PROT_READ | VM_PROT_WRITE);
	}
	if (result != KERN_SUCCESS) {
		if (mprotect((void *)page, end - page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
			vayu_log("patch: %p writable with mprotect (mach_vm_protect said %d)",
			    (void *)page, (int)result);
			return true;
		}
		vayu_log("patch: %p cannot be made writable (mach_vm_protect %d, mprotect %s)", (void *)page,
		    (int)result, strerror(errno));
		return false;
	}
	return true;
}

static void
vayu_page_executable(void *address, size_t length)
{
	uintptr_t page, end;

	if (vayu_page_size == 0) {
		vayu_page_size = (size_t)getpagesize();
	}
	page = (uintptr_t)address & ~(uintptr_t)(vayu_page_size - 1);
	end = ((uintptr_t)address + length + vayu_page_size - 1) & ~(uintptr_t)(vayu_page_size - 1);

	(void)vm_protect(mach_task_self(), (vm_address_t)page,
	    (vm_size_t)(end - page), FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
}

/*
 * Install one hook. Everything that can be wrong is refused before a byte is written: no symbol, a
 * symbol in our own image, a prologue vmg_decode() does not know, an already patched entry, no
 * island. True, and *original is the island to call; false, and the function is exactly as it was.
 */
static bool
vayu_patch_install(const char *symbol, void *hook, void **original)
{
	void *target;
	uint32_t *island, words[VMG_PATCH_WORDS];
	struct vmg_prologue prologue;
	const char *why = NULL;

	target = dlsym(RTLD_DEFAULT, symbol);
	if (target == NULL) {
		vayu_log("patch: no %s in this process; not patched", symbol);
		return false;
	}
#if defined(__has_feature) && __has_feature(ptrauth_calls)
	target = ptrauth_strip(target, ptrauth_key_asia);
	hook = ptrauth_strip(hook, ptrauth_key_asia);
#endif
	if (vayu_is_own_page(target)) {
		return false;
	}
	if (!vmg_decode((const uint32_t *)target, &prologue, &why)) {
		vayu_log("patch: %s refused: %s", symbol, why != NULL ? why : "not patchable");
		return false;
	}
	island = vayu_island_allocate();
	if (island == NULL) {
		return false;
	}
	memcpy(island, prologue.saved, VMG_PATCH_BYTES);
	vmg_encode_branch((uintptr_t)target + VMG_PATCH_BYTES, &island[VMG_PATCH_WORDS]);
	if (!vayu_island_seal()) {
		return false;
	}
	if (!vayu_page_writable(target, VMG_PATCH_BYTES)) {
		return false;
	}
	vmg_encode_branch((uintptr_t)hook, words);
	memcpy(target, words, sizeof(words));
	sys_icache_invalidate(target, VMG_PATCH_BYTES);
	vayu_page_executable(target, VMG_PATCH_BYTES);
	if (original != NULL) {
#if defined(__has_feature) && __has_feature(ptrauth_calls)
		*original = ptrauth_sign_unauthenticated((void *)island, ptrauth_key_asia, 0);
#else
		*original = island;
#endif
	}
	vayu_log("patch: %s patched (%s%s) -> %p; original island at %p runs the saved prologue and "
	    "continues at %p", symbol, why != NULL ? why : "?",
	    prologue.pac ? ", arm64e entry" : "", hook, (void *)island,
	    (void *)((uintptr_t)target + VMG_PATCH_BYTES));
	return true;
}

/* Does this iOS have other VideoToolbox session-create entry points?  Reported, never patched:
 * their argument lists are not declared by the SDK, and the registry plus the
 * VTCompressionSessionCreate hook are what fix encoder selection and the software-ID retry. */
static void
vayu_probe_alternate_entry_points(void)
{
	void *with_options = dlsym(RTLD_DEFAULT, "VTCompressionSessionCreateWithOptions");
	void *fig_create = dlsym(RTLD_DEFAULT, "FigCompressionSessionCreate");

	vayu_log("probe: VTCompressionSessionCreateWithOptions=%s, FigCompressionSessionCreate=%s; "
	    "only VTCompressionSessionCreate is prologue-patched (known signature), the software "
	    "encoder registry is process-wide and covers every entry point",
	    with_options != NULL ? "present" : "absent",
	    fig_create != NULL ? "present" : "absent");
}

/*
 * The hooks are taken through void* and cast to their own types here, so that the engine never has
 * to write through a void** that aliases a function pointer.
 */

/*
 * iOS 27 out-of-process VideoToolbox fix (f34b):
 * On iOS 27, VTCompressionSessionCreateWithOptions calls
 *   VTVideoCodecService_ShouldUseSeparateCodecProcessForEncode()
 *     ? FigServer_IsVideocodecd() : FigServer_IsServerProcess();
 * When false, it forwards the create over XPC to videocodecd, where our in-process software
 * encoders fail with -12912 (kVTVideoEncoderMalfunctionErr). Patching FigServer_IsVideocodecd to
 * return 1 (mov w0, #1; ret — 8 bytes, no island needed) routes VTCompressionSessionCreateWithOptions
 * through the in-process encoder path (built-in SW avc1 + registered VCPHEVC hvc1) in replayd,
 * AVAssetWriter, and vayu_screenrec without affecting iOS 16.5 (where the symbol is absent).
 */
static bool
vayu_patch_return_one(const char *symbol)
{
	void *sym = dlsym(RTLD_DEFAULT, symbol);
	void *target;
	uint32_t words[2];

	if (sym == NULL) {
		vayu_log("patch: %s not present in this OS (in-process already default)", symbol);
		return false;
	}
#if defined(__has_feature) && __has_feature(ptrauth_calls)
	target = ptrauth_strip(sym, ptrauth_key_asia);
#else
	target = sym;
#endif
	if (!vayu_page_writable(target, 8)) {
		vayu_log("patch: %s at %p cannot be made writable", symbol, target);
		return false;
	}
	words[0] = 0x52800020u;	/* mov w0, #1 */
	words[1] = 0xd65f03c0u;	/* ret */
	memcpy(target, words, sizeof(words));
	sys_icache_invalidate(target, 8);
	vayu_page_executable(target, 8);
	vayu_log("patch: %s at %p patched to return 1 (in-process VideoToolbox SW encoder enabled)", symbol, target);
	return true;
}

static void
vayu_install_hooks(void)
{
	void *original = NULL;

	if (dlsym(RTLD_DEFAULT, "VTVideoCodecService_ShouldUseSeparateCodecProcessForEncode") != NULL) {
		vayu_patch_return_one("FigServer_IsVideocodecd");
	}

	/* The patch is what both kinds of caller see. __DATA,__interpose is deliberately not used on
	 * these symbols: with a patch in place the interposed copy would be the function our own hook
	 * calls, and the recursion would end in a crash rather than a recording. */
	if (vayu_patch_install("VTCompressionSessionCreateWithOptions",
	    (void *)vayu_compression_session_create_with_options, &original)) {
		vayu_original_create_opts = (vayu_compression_create_opts_fn)original;
		vayu_log("patch: VTCompressionSessionCreateWithOptions hooked (covers Create + AVAssetWriter + replayd)");
	} else if (vayu_patch_install("VTCompressionSessionCreate", (void *)vayu_compression_session_create,
	    &original)) {
		vayu_original_create = (vayu_compression_create_fn)original;
	} else {
		vayu_log("patch: neither CreateWithOptions nor Create hooked");
	}
	original = NULL;
	if (vayu_patch_install("VTSessionSetProperty", (void *)vayu_session_set_property, &original)) {
		vayu_original_set_property = (vayu_session_set_property_fn)original;
	} else {
		vayu_log("patch: VTSessionSetProperty is NOT hooked; -12100 from a software session will "
		    "reach the caller as it is");
	}
	original = NULL;
	if (vayu_patch_install("VTSessionSetProperties", (void *)vayu_session_set_properties, &original)) {
		vayu_original_set_properties = (vayu_session_set_properties_fn)original;
	} else {
		vayu_log("patch: VTSessionSetProperties is NOT hooked");
	}
}

/* ---- the constructor --------------------------------------------------------------------------- */

__attribute__((constructor))
static void
vayu_replay_init(void)
{
	char args[8192] = "";
	size_t args_size = sizeof(args) - 1;
	Dl_info own;
	const char *program;

	vayu_page_size = (size_t)getpagesize();
	if (dladdr((void *)&vayu_replay_init, &own) != 0) {
		vayu_own_image = (uintptr_t)own.dli_fbase;
	}
	/*
	 * The one buffer size that is right: kern.bootargs on iOS 27 is ~3.9 KB, and the 1024-byte
	 * buffer the earlier libraries used truncates the switch away. VAYU_REPLAY_BOOTARGS_MAX is 8192
	 * and this array is exactly that, so the parser and the sysctl agree.
	 */
	if (sysctlbyname("kern.bootargs", args, &args_size, NULL, 0) != 0) {
		args[0] = '\0';
	}
	args[sizeof(args) - 1] = '\0';
	vayu_replay_cfg_parse(args, &vayu_cfg);

	/* Default off, and off means nothing at all: no file, no preference, no dlopen, no patch. */
	if (vayu_cfg.enc == 0) {
		return;
	}
	program = getprogname();
	if (!vayu_replay_target_process(program, 0)) {
		return;		/* a process this library does not belong in: not even a log line */
	}
	vayu_log_open();
	vayu_log("armed: %s (pid %d), enc=1 threads=%d hevc_fallback=%d%s%s; exe=%s", program != NULL ?
	    program : "?", (int)getpid(), vayu_cfg.threads, vayu_cfg.hevc_fallback,
	    vayu_cfg.enc_given ? "" : " (default)", vayu_cfg.hevc_fallback_given ? "" : " (default)",
	    program != NULL ? program : "?");
	if (vayu_cfg.bad_values != 0 || vayu_cfg.unknown != 0) {
		vayu_log("boot-args: %d value(s) not understood, %d vayu_replay_* key(s) unknown",
		    vayu_cfg.bad_values, vayu_cfg.unknown);
	}
	if (vayu_cfg.threads_given == 0) {
		vayu_log("boot-args: vayu_replay_threads not given; %d threads (clamped 1..7)",
		    vayu_cfg.threads);
	}
	vayu_write_video_processing_preferences(vayu_cfg.threads);
	vayu_register_hevc();
	vayu_capture_software_encoder_id();
	vayu_scan_video_codecs();
	vayu_probe_alternate_entry_points();
	vayu_log_encoder_list();
	vayu_install_hooks();
	vayu_log("ready: the registry carries the software encoders (software EncoderID '%s'), and "
	    "the patch hooks%s (opts=%d create=%d setProp=%d setProps=%d)", vayu_software_encoder_id(),
	    (vayu_original_create_opts != NULL || vayu_original_create != NULL) && vayu_original_set_property != NULL ? " are in place" :
	    " are partly or wholly absent (see above)",
	    vayu_original_create_opts != NULL ? 1 : 0,
	    vayu_original_create != NULL ? 1 : 0,
	    vayu_original_set_property != NULL ? 1 : 0,
	    vayu_original_set_properties != NULL ? 1 : 0);
}
