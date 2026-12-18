/*
 * libhakios-replay.dylib: the software encoder that replayd never registers, and the properties
 * that a software encoder cannot answer.
 *
 * The measurement this file exists for, on vayu (SM8150, iOS 27 24A446 and iOS 16.5 20F66): replayd
 * and Control Center's RPControlCenterModuleHQLR start, RPScreenRecorder reports itself available,
 * the recording is asked for, and VideoToolbox answers OSStatus -12100 (kVTPropertyNotSupportedErr)
 * or -12908 (kVTCouldNotFindVideoEncoderErr). There are three separate causes and this library has
 * one answer for each:
 *
 *  1. No software HEVC encoder is registered in this process. Apple ships one -- inside
 *     /System/Library/VideoCodecs/VCPHEVC.videocodec, the same codec that decodes every HEIC picture
 *     -- and mediaserverd registers it for itself (src/inject_media.c:408-442, for the camera's
 *     HEIF stills). VCPHEVCRegisterEncoder, the codec's own "register me" entry, is an empty
 *     function. So it is registered here with VTRegisterVideoEncoderWithInfo, as hardware=false.
 *
 *     Why this reaches everybody: the registry VTRegisterVideoEncoderWithInfo writes is a global
 *     *in-process* list, not a per-image one. Code in the dyld shared cache (AVFoundation's
 *     FigAssetWriter, VideoToolbox's own session creation) and code in a standalone executable
 *     (/usr/libexec/replayd, vayu_screenrec) read the same list. That is why this mechanism is the
 *     one that matters: it needs no interposing and no patching to be seen by either kind of caller.
 *     The constructor checks the result by asking VTCopyVideoEncoderList() and logs what came back.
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
 *     which iOS on this phone has no software encoder at all. So two hooks:
 *
 *       - VTCompressionSessionCreate is patched: hardware-only keys are removed from the encoder
 *         specification before the call goes through, and if an 'avc1' session still fails with
 *         -12908/-12100/-12902 the creation is retried as 'hvc1' (VCPHEVC), which is what
 *         vayu_replay_hevc_fallback is for.
 *       - VTSessionSetProperty is patched: -12100 on a *software* session for a hardware-only
 *         tuning key is reported as success, and logged. Memory, invalid-session, parameter and
 *         malfunction errors are never touched (vayu_replay_should_soften_status in the policy
 *         header owns that rule, and the host test proves it).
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
 * Every one of these costs something, so all of it is behind vayu_replay_enc=1, default 0. With the
 * switch off this constructor returns before it opens a file, writes a preference, loads a codec or
 * touches a page: the library is inert. The boot-arg is read into char args[8192] -- iOS 27's
 * kern.bootargs is ~3.9 KB, so the 1024-byte buffer the earlier libraries used would lose the
 * switch entirely.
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

static struct vayu_replay_cfg vayu_cfg;
static int vayu_log_file = -1;
static int vayu_log_console = -1;

static size_t vayu_page_size;
static uintptr_t vayu_own_image;
static uint32_t *vayu_island_page;
static size_t vayu_island_used;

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

	prefix = snprintf(line, sizeof(line), "vayu-replay[%d]: ", (int)getpid());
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
	vayu_log_file = open(VAYU_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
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
 */
static bool
vayu_register_encoder(uint32_t codec, const char *bundle, const char *symbol, CFStringRef identifier,
    CFStringRef name, const char *what)
{
	void *codec_handle, *video_toolbox, *create;
	vayu_register_encoder_fn register_encoder;
	char identifier_text[128], codec_text[8];
	CFDictionaryRef info;
	int32_t status;
	const void *keys[3];
	const void *values[3];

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
	keys[0] = kVTVideoEncoderList_EncoderID;
	keys[1] = kVTVideoEncoderList_EncoderName;
	keys[2] = kVTVideoEncoderList_IsHardwareAccelerated;
	values[0] = identifier;
	values[1] = name;
	values[2] = kCFBooleanFalse;
	info = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	if (info == NULL) {
		vayu_log("%s: no dictionary for the encoder info", what);
		return false;
	}
	status = register_encoder(codec, info, create);
	CFRelease(info);
	vayu_log("%s: VTRegisterVideoEncoderWithInfo('%s', %s, %s) -> %d", what,
	    vayu_fourcc(codec, codec_text),
	    vayu_cftext((CFTypeRef)identifier, identifier_text, sizeof(identifier_text)), symbol,
	    (int)status);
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
	if (access(VAYU_HEVC_CODEC, F_OK) != 0) {
		vayu_log("HEVC: %s is not in this image (%s); the H.264 scan follows", VAYU_HEVC_CODEC,
		    strerror(errno));
		return;
	}
	if (vayu_register_encoder('hvc1', VAYU_HEVC_CODEC, VAYU_HEVC_CREATE, identifier, name, "HEVC")) {
		vayu_log("HEVC: the software encoder of VCPHEVC.videocodec is registered for 'hvc1', in "
		    "this process's VideoToolbox registry, so it is visible to the dyld shared cache's "
		    "AVAssetWriter and to /usr/libexec/replayd alike");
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
	char bundles[32][256];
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
			if (vayu_register_encoder('avc1', bundles[i], create_symbols[j],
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

/*
 * A copy of the encoder specification without the hardware-only keys, or NULL when there is
 * nothing to remove (in which case the caller passes the original through untouched). The keys are
 * selection hints, not stream properties: RequireHardwareAcceleratedVideoEncoder=true is exactly
 * what makes a software-only process fail with -12100 before it ever looks for VCPHEVC.
 */
static CFMutableDictionaryRef
vayu_specification_without_hw_only(CFDictionaryRef specification, int *removed)
{
	CFMutableDictionaryRef copy = NULL;
	CFIndex i, count;
	const void **keys;
	const void **values;

	*removed = 0;
	if (specification == NULL) {
		return NULL;
	}
	count = CFDictionaryGetCount(specification);
	if (count <= 0) {
		return NULL;
	}
	keys = (const void **)calloc((size_t)count, sizeof(*keys));
	values = (const void **)calloc((size_t)count, sizeof(*values));
	if (keys == NULL || values == NULL) {
		free((void *)keys);	/* the arrays are ours; the const is only for the API */
		free((void *)values);
		return NULL;
	}
	CFDictionaryGetKeysAndValues(specification, keys, values);
	for (i = 0; i < count; i++) {
		char key_text[128];

		if (keys[i] == NULL || CFGetTypeID(keys[i]) != CFStringGetTypeID()) {
			continue;
		}
		if (!vayu_replay_is_hw_only_prop(vayu_key_text(keys[i], key_text, sizeof(key_text)))) {
			continue;
		}
		if (copy == NULL) {
			copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, count, specification);
			if (copy == NULL) {
				break;
			}
		}
		CFDictionaryRemoveValue(copy, keys[i]);
		(*removed)++;
		vayu_log("session: %s removed from the encoder specification (hardware-only, a software "
		    "encoder cannot answer it)", key_text);
	}
	free((void *)keys);
	free((void *)values);
	return copy;
}

/*
 * -12100 on a software session for a hardware-only tuning key: the caller is told the property was
 * taken, and the log says what was really answered. Everything else is passed through untouched,
 * because a masked allocation or invalid-session error is a broken file, not a saved one.
 */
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
	if (software == 1 && vayu_replay_is_hw_only_prop(text) &&
	    vayu_replay_should_soften_status((int32_t)status, software)) {
		vayu_log("session: %s on a software session answered %d; reported as success (the key "
		    "tunes hardware that is not there)", text, (int)status);
		return noErr;
	}
	return status;
}

/*
 * The create hook. Three things happen here: the hardware-only keys come out of the specification,
 * an 'avc1' request that fails for want of an encoder is retried as 'hvc1', and the session is
 * remembered as software or hardware so that the property hook above can tell.
 */
static OSStatus
vayu_compression_session_create(CFAllocatorRef allocator, int32_t width, int32_t height,
    CMVideoCodecType codec_type, CFDictionaryRef encoder_specification,
    CFDictionaryRef source_image_buffer_attributes, CFAllocatorRef compressed_data_allocator,
    VTCompressionOutputCallback output_callback, void *output_callback_refcon,
    VTCompressionSessionRef *session_out)
{
	CFMutableDictionaryRef cleaned;
	CFDictionaryRef specification = encoder_specification;
	CFTypeRef hardware = NULL;
	OSStatus status, retry;
	char codec_text[8];
	int removed = 0, software = 1, fell_back = 0;

	if (vayu_original_create == NULL) {
		return -12908;	/* kVTCouldNotFindVideoEncoderErr: no original, no session */
	}
	cleaned = vayu_specification_without_hw_only(encoder_specification, &removed);
	if (cleaned != NULL) {
		specification = cleaned;
	}
	status = vayu_original_create(allocator, width, height, codec_type, specification,
	    source_image_buffer_attributes, compressed_data_allocator, output_callback,
	    output_callback_refcon, session_out);
	if (vayu_replay_should_fallback_codec((int32_t)status, codec_type == kCMVideoCodecType_H264,
	    &vayu_cfg)) {
		vayu_log("session: '%s' %dx%d failed %d; retrying as 'hvc1' (VCPHEVC.videocodec)",
		    vayu_fourcc(codec_type, codec_text), (int)width, (int)height, (int)status);
		retry = vayu_original_create(allocator, width, height, kCMVideoCodecType_HEVC, specification,
		    source_image_buffer_attributes, compressed_data_allocator, output_callback,
		    output_callback_refcon, session_out);
		if (retry == noErr) {
			vayu_log("session: the 'hvc1' retry made the session; the recording can proceed "
			    "as HEVC");
			status = retry;
			fell_back = 1;
			codec_type = kCMVideoCodecType_HEVC;
		} else {
			vayu_log("session: the 'hvc1' retry failed too (%d); reporting the original %d",
			    (int)retry, (int)status);
		}
	}
	if (cleaned != NULL) {
		CFRelease(cleaned);
	}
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
	if (removed > 0 || fell_back) {
		software = 1;	/* we changed what was asked for, so the session is ours to soften */
	}
	vayu_session_note(*session_out, software);
	vayu_log("session: '%s' %dx%d created (%s%s)", vayu_fourcc(codec_type, codec_text), (int)width,
	    (int)height, software ? "software" : "hardware",
	    removed > 0 ? ", hardware-only keys dropped" : "");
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
	uint32_t *island;

	if (vayu_page_size == 0) {
		vayu_page_size = (size_t)getpagesize();
	}
	if (vayu_island_page == NULL) {
		void *page = mmap(NULL, vayu_page_size, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (page == MAP_FAILED) {
			vayu_log("patch: mmap for the island page: %s", strerror(errno));
			return NULL;
		}
		vayu_island_page = (uint32_t *)page;
		vayu_island_used = 0;
	}
	if (vayu_island_used + VMG_PATCH_BYTES * 2 > vayu_page_size) {
		vayu_log("patch: the island page is full");
		return NULL;
	}
	island = (uint32_t *)((uint8_t *)vayu_island_page + vayu_island_used);
	vayu_island_used += VMG_PATCH_BYTES * 2;	/* island + its literal, 32 bytes */
	return island;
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
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | VM_PROT_COPY);
	if (result != KERN_SUCCESS) {
		result = vm_protect(mach_task_self(), (vm_address_t)page,
		    (vm_size_t)(end - page), FALSE,
		    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE);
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
		*original = island;
	}
	vayu_log("patch: %s patched (%s%s) -> %p; original island at %p runs the saved prologue and "
	    "continues at %p", symbol, why != NULL ? why : "?",
	    prologue.pac ? ", arm64e entry" : "", hook, (void *)island,
	    (void *)((uintptr_t)target + VMG_PATCH_BYTES));
	return true;
}

/*
 * The hooks are taken through void* and cast to their own types here, so that the engine never has
 * to write through a void** that aliases a function pointer.
 */
static void
vayu_install_hooks(void)
{
	void *original = NULL;

	/* The patch is what both kinds of caller see. __DATA,__interpose is deliberately not used on
	 * these symbols: with a patch in place the interposed copy would be the function our own hook
	 * calls, and the recursion would end in a crash rather than a recording. */
	if (vayu_patch_install("VTCompressionSessionCreate", (void *)vayu_compression_session_create,
	    &original)) {
		vayu_original_create = (vayu_compression_create_fn)original;
	} else {
		vayu_log("patch: VTCompressionSessionCreate is NOT hooked; the registry alone will have "
		    "to do (property softening and the 'avc1' retry are off)");
	}
	original = NULL;
	if (vayu_patch_install("VTSessionSetProperty", (void *)vayu_session_set_property, &original)) {
		vayu_original_set_property = (vayu_session_set_property_fn)original;
	} else {
		vayu_log("patch: VTSessionSetProperty is NOT hooked; -12100 from a software session will "
		    "reach the caller as it is");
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
	vayu_log("armed: %s (pid %d), enc=1 threads=%d hevc_fallback=%d%s%s", program != NULL ?
	    program : "?", (int)getpid(), vayu_cfg.threads, vayu_cfg.hevc_fallback,
	    vayu_cfg.enc_given ? "" : " (default)", vayu_cfg.hevc_fallback_given ? "" : " (default)");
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
	vayu_scan_video_codecs();
	vayu_log_encoder_list();
	vayu_install_hooks();
	vayu_log("ready: the registry carries the software encoders, and the two patch hooks%s",
	    vayu_original_create != NULL && vayu_original_set_property != NULL ? " are in place" :
	    " are partly or wholly absent (see above)");
}
