/*
 * vayu_screenrec: what the screen recorder's encoders are, whether they can encode, and whether
 * ReplayKit can record the screen -- with no app in between.
 *
 * usage: vayu_screenrec [--root] list
 *        vayu_screenrec [--root] vt [out.mp4]
 *        vayu_screenrec [--root] vtraw [out.mp4]
 *        vayu_screenrec [--root] replay [seconds] [out.mp4]
 *        vayu_screenrec [--root] cc-probe        (or: vayu_screenrec [--root] --cc-probe)
 *
 *   list    every encoder VideoToolbox has registered in this process (codec, EncoderID,
 *           IsHardwareAccelerated, EncoderName), then every .videocodec in
 *           /System/Library/VideoCodecs/ with the encoder entry points it exports. Run it with
 *           libhakios-replay.dylib injected and the software VCPHEVC encoder appears at the top of
 *           the list -- that is the dylib's proof, from outside.
 *
 *   cc-probe  everything the native "tap the Screen Recording tile in Control Center" path needs,
 *           with no recording started and nothing written:
 *             - Control Center's module configuration: ModuleConfiguration.plist,
 *               ModuleConfiguration_v2.plist and DefaultModuleOrder~iphone.plist are read, each one
 *               is classified (missing / XML / binary), the presence of
 *               com.apple.replaykit.controlcenter.screencapture is reported, and
 *               vayu_cc_module_config_patch() is run as a dry-run so the exact status and byte
 *               count vayu_preboot would produce is known before anything is seeded;
 *             - replayd: whether /usr/libexec/replayd exists, whether a process of that name is
 *               visible, whether its launchd Mach service answers bootstrap_look_up (looked up
 *               with dlsym, so no SDK that has dropped the header breaks the build), and whether
 *               ReplayKit's own XPC client class (RPDaemonProxy) is in the image;
 *             - ReplayKit: RPScreenRecorder.sharedRecorder availability (isAvailable,
 *               isScreenRecordingAvailable, isRecording), the private start/stop selectors this
 *               image actually has, and whether Control Center's module class
 *               (RPControlCenterModuleHQLR) is present;
 *             - the photo library and DCIM (100APPLE writable, free space, how many
 *               ScreenRecording_*.mp4 are there) and the dylib's own state (the vayu_replay_* boot
 *               args as parsed by vayu_replay_policy.h, plus /private/var/tmp/vayu-replay.log).
 *           Nothing is recorded, nothing is patched, nothing is written: it is the "why did the
 *           tile do nothing" report.
 *
 *   vt      90 frames of a 540x1200 animated gradient with a bar moving across it, 30 fps, through
 *           AVAssetWriter, first as HEVC (AVVideoCodecTypeHEVC) and -- when that fails -- as H.264
 *           (AVVideoCodecTypeH264). The file is then inspected: its size, its top-level atoms (a
 *           'moov' is what makes it playable) and the wall-clock frames per second the encoder
 *           really managed.
 *
 *   replay  the native iOS ReplayKit, through RPScreenRecorder: the system recording is started
 *           (startSystemRecordingWithMicrophoneEnabled:handler:, or the public
 *           startRecordingWithMicrophoneEnabled:handler: when the private selector is not there),
 *           left running for `seconds`, stopped (stopSystemRecordingWithURLHandler:, then
 *           stopSystemRecordingWithHandler:, then the public stopRecordingWithHandler:), and the
 *           file ReplayKit saved is copied to out.mp4. Every NSError is printed with its domain,
 *           code and userInfo.
 *
 * Why the blocks in `replay` take one `id` and not a typed NSError: the stop selectors of
 * RPScreenRecorder are not in any SDK, and their handlers are declared differently by different
 * iOS versions ((NSError *), (NSURL *, NSError *), (RPPreviewViewController *, NSError *)). A block
 * that declares fewer parameters than the caller passes is safe (the extra arguments are simply not
 * read); one that declares more reads registers nobody wrote. So the block reads exactly the first
 * argument and decides what it is, and the URL is taken from it when it is a URL.
 *
 * The tool is meant to run as mobile (501): if it is started as root it drops to mobile first, which
 * is what ReplayKit and the media daemons expect. --root keeps it as it is, which is useful for
 * `list` on a device where the bootstrap has no mobile user yet.
 *
 * Build (macbuild, clang, iOS SDK):
 *   clang -arch arm64 -arch arm64e -fobjc-arc -fmodules -miphoneos-version-min=16.0 \
 *         -isysroot <iPhoneOS.sdk> -framework Foundation -framework AVFoundation \
 *         -framework CoreMedia -framework CoreVideo -framework VideoToolbox \
 *         -I out out/vayu_screenrec.m -o out/vayu_screenrec
 *   ldid -Sout/vayu_screenrec.entitlements out/vayu_screenrec
 */
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/task.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "vayu_cc_config.h"		/* the Control Center module-config patcher, cc-probe reads it */
#include "vayu_replay_policy.h"		/* the vayu_replay_* boot-arg parse and the retry policy */

#define VAYU_CODEC_DIRECTORY	"/System/Library/VideoCodecs"
#define VAYU_REPLAYKIT		"/System/Library/Frameworks/ReplayKit.framework/ReplayKit"
#define VAYU_LOG_PATH		"/private/var/tmp/vayu-replay.log"
#define VAYU_REPLAYD		"/usr/libexec/replayd"
#define VAYU_MOBILE_ID		501
#define VAYU_WIDTH		540
#define VAYU_HEIGHT		1200
#define VAYU_FRAMES		90
#define VAYU_FRAME_RATE		30
#define VAYU_VT_ALARM		240
#define VAYU_REPLAY_DEFAULT	5.0
#define VAYU_CC_PROBE_BYTES	65536	/* one ModuleConfiguration.plist is a few hundred bytes */

static const char *volatile vayu_step = "start";

static void
vayu_say(const char *format, ...)
{
	char line[1024];	/* a log line, not a boot-arg buffer */
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fprintf(stderr, "vayu_screenrec: %s\n", line);
	fflush(stderr);
}

/*
 * The watchdog handler reads this after the function that set it has returned, so the text is kept
 * in a static buffer of our own and only complete strings are handed over.
 */
static void
vayu_step_set(const char *step)
{
	static char copy[192];

	snprintf(copy, sizeof(copy), "%s", step);
	vayu_step = copy;
	vayu_say("step: %s", step);
}

static void
vayu_died(int signal_number)
{
	char line[160];
	int length = snprintf(line, sizeof(line), "vayu_screenrec: %s in step \"%s\"\n",
	    signal_number == SIGALRM ? "TIMED OUT" : signal_number == SIGSEGV ? "SIGSEGV" :
	    signal_number == SIGBUS ? "SIGBUS" : "SIGABRT", vayu_step);

	if (length > 0 && length < (int)sizeof(line)) {
		(void)write(2, line, (size_t)length);
	}
	_exit(signal_number == SIGALRM ? 3 : 4);
}

static const char *
vayu_fourcc(uint32_t codec, char *buffer)
{
	unsigned int i;

	for (i = 0; i < 4; i++) {
		unsigned char c = (unsigned char)(codec >> (24 - 8 * i));

		buffer[i] = c >= 0x20 && c < 0x7f ? (char)c : '?';
	}
	buffer[4] = '\0';
	return buffer;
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

/* ---- list -------------------------------------------------------------------------------------- */

static void
vayu_list_codecs_directory(void)
{
	static const char *const symbols[] = {
		"HEVCVideoEncoder_CreateInstance",
		"H264VideoEncoder_CreateInstance",
		"AVCVideoEncoder_CreateInstance",
		"VCPH264RegisterEncoder",
		"HEVCVideoDecoder_CreateInstance",
	};
	DIR *directory;
	struct dirent *entry;

	printf("\n%s:\n", VAYU_CODEC_DIRECTORY);
	directory = opendir(VAYU_CODEC_DIRECTORY);
	if (directory == NULL) {
		printf("  cannot be read: %s\n", strerror(errno));
		return;
	}
	while ((entry = readdir(directory)) != NULL) {
		const size_t suffix = sizeof(".videocodec") - 1;
		size_t length = strlen(entry->d_name);
		char path[512];
		void *handle;
		size_t i;
		int printed = 0;

		if (length <= suffix || strcmp(entry->d_name + length - suffix, ".videocodec") != 0) {
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s", VAYU_CODEC_DIRECTORY, entry->d_name);
		printf("  %s\n", entry->d_name);
		handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
		if (handle == NULL) {
			printf("      dlopen: %s\n", dlerror() != NULL ? dlerror() : "failed");
			continue;
		}
		printf("      exports:");
		for (i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++) {
			if (dlsym(handle, symbols[i]) != NULL) {
				printf(" %s", symbols[i]);
				printed = 1;
			}
		}
		printf("%s\n", printed ? "" : " (none of the encoder or decoder entry points)");
	}
	closedir(directory);
}

static int
vayu_list_command(void)
{
	CFArrayRef list = NULL;
	OSStatus status = VTCopyVideoEncoderList(NULL, &list);
	CFIndex i, count;
	struct stat log_status;

	if (status != noErr || list == NULL) {
		vayu_say("VTCopyVideoEncoderList: %d", (int)status);
		return 1;
	}
	count = CFArrayGetCount(list);
	printf("VideoToolbox: %ld encoder(s) in this process\n", (long)count);
	for (i = 0; i < count; i++) {
		CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
		CFTypeRef codec_value, identifier, name, display, hardware;
		char codec_text[8], identifier_text[256], name_text[256], display_text[256];
		uint32_t codec = 0;
		const char *hardware_text = "?";

		if (entry == NULL || CFGetTypeID(entry) != CFDictionaryGetTypeID()) {
			continue;
		}
		codec_value = CFDictionaryGetValue(entry, kVTVideoEncoderList_CodecType);
		if (codec_value != NULL && CFGetTypeID(codec_value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)codec_value, kCFNumberSInt32Type, &codec);
		}
		identifier = CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderID);
		name = CFDictionaryGetValue(entry, kVTVideoEncoderList_EncoderName);
		display = CFDictionaryGetValue(entry, CFSTR("DisplayName"));
		hardware = CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated);
		if (hardware != NULL && CFGetTypeID(hardware) == CFBooleanGetTypeID()) {
			hardware_text = CFBooleanGetValue((CFBooleanRef)hardware) ? "yes" : "no";
		}
		printf("  codec '%s'  EncoderID %s  IsHardwareAccelerated %s\n", vayu_fourcc(codec, codec_text),
		    vayu_cftext(identifier, identifier_text, sizeof(identifier_text)), hardware_text);
		printf("      EncoderName %s\n", vayu_cftext(name, name_text, sizeof(name_text)));
		if (display != NULL) {
			printf("      DisplayName %s\n", vayu_cftext(display, display_text, sizeof(display_text)));
		}
	}
	CFRelease(list);
	vayu_list_codecs_directory();
	if (stat(VAYU_LOG_PATH, &log_status) == 0) {
		printf("\n%s: %lld bytes (the dylib's own account)\n", VAYU_LOG_PATH,
		    (long long)log_status.st_size);
	} else {
		printf("\n%s: not there (libhakios-replay.dylib is not injected, or vayu_replay_enc=0)\n",
		    VAYU_LOG_PATH);
	}
	return 0;
}

/* ---- vt ---------------------------------------------------------------------------------------- */

/*
 * One BGRA frame: a gradient that moves with the frame number, and a 24-pixel bar that walks across
 * it. A still picture would let a hardware encoder cache everything; this cannot be predicted, and
 * it costs nothing to make.
 */
static void
vayu_fill_frame(CVPixelBufferRef pixel, int frame)
{
	uint8_t *base;
	size_t stride, width, height, x, y;
	int bar;

	CVPixelBufferLockBaseAddress(pixel, 0);
	base = (uint8_t *)CVPixelBufferGetBaseAddress(pixel);
	stride = CVPixelBufferGetBytesPerRow(pixel);
	width = CVPixelBufferGetWidth(pixel);
	height = CVPixelBufferGetHeight(pixel);
	for (y = 0; y < height; y++) {
		uint8_t *row = base + y * stride;

		for (x = 0; x < width; x++) {
			uint8_t *p = row + x * 4;

			p[0] = (uint8_t)((x * 255 / width + (size_t)frame * 3) & 0xff);
			p[1] = (uint8_t)((y * 255 / height + (size_t)frame * 5) & 0xff);
			p[2] = (uint8_t)(((x + y) * 255 / (width + height) + (size_t)frame * 7) & 0xff);
			p[3] = 255;
		}
	}
	bar = (frame * 9) % (int)width;
	for (y = 0; y < height; y++) {
		uint8_t *row = base + y * stride;

		for (x = 0; x < 24; x++) {
			uint8_t *p = row + ((size_t)(bar + (int)x) % width) * 4;

			p[0] = 255;
			p[1] = 255;
			p[2] = 255;
			p[3] = 255;
		}
	}
	CVPixelBufferUnlockBaseAddress(pixel, 0);
}

/*
 * 90 frames through AVAssetWriter as `codec`. True when the writer finished; errno-of-Foundation in
 * *error_out otherwise. The wall-clock rate the encoder managed goes to *fps_out.
 */
static bool
vayu_write_movie(NSURL *url, NSString *codec, int frames, double *fps_out, NSError **error_out)
{
	NSDictionary *settings, *compression, *attributes;
	AVAssetWriter *writer;
	AVAssetWriterInput *input;
	AVAssetWriterInputPixelBufferAdaptor *adaptor;
	dispatch_semaphore_t finished;
	CFAbsoluteTime started, elapsed;
	int frame;
	bool ok = true;

	*error_out = nil;
	*fps_out = 0.0;
	compression = @{
		AVVideoAverageBitRateKey: @(6000000),
		AVVideoExpectedSourceFrameRateKey: @(VAYU_FRAME_RATE),
		AVVideoMaxKeyFrameIntervalKey: @(VAYU_FRAME_RATE),
	};
	settings = @{
		AVVideoCodecKey: codec,
		AVVideoWidthKey: @(VAYU_WIDTH),
		AVVideoHeightKey: @(VAYU_HEIGHT),
		AVVideoCompressionPropertiesKey: compression,
	};
	attributes = @{
		(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
		(__bridge NSString *)kCVPixelBufferWidthKey: @(VAYU_WIDTH),
		(__bridge NSString *)kCVPixelBufferHeightKey: @(VAYU_HEIGHT),
	};

	vayu_step_set("vt: AVAssetWriter");
	writer = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeMPEG4 error:error_out];
	if (writer == nil) {
		return false;
	}
	input = [[AVAssetWriterInput alloc] initWithMediaType:AVMediaTypeVideo outputSettings:settings];
	input.expectsMediaDataInRealTime = NO;
	if (![writer canAddInput:input]) {
		vayu_say("the writer will not take a video input for %s", [[codec description] UTF8String]);
		return false;
	}
	[writer addInput:input];
	adaptor = [[AVAssetWriterInputPixelBufferAdaptor alloc]
	    initWithAssetWriterInput:input sourcePixelBufferAttributes:attributes];
	if (![writer startWriting]) {
		*error_out = writer.error;
		return false;
	}
	[writer startSessionAtSourceTime:kCMTimeZero];
	vayu_step_set("vt: 90 frames");
	started = CFAbsoluteTimeGetCurrent();
	for (frame = 0; frame < frames && ok; frame++) {
		CVPixelBufferRef pixel = NULL;
		CVReturn created = CVPixelBufferCreate(kCFAllocatorDefault, VAYU_WIDTH, VAYU_HEIGHT,
		    kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)attributes, &pixel);

		if (created != kCVReturnSuccess || pixel == NULL) {
			vayu_say("CVPixelBufferCreate: %d at frame %d", (int)created, frame);
			*error_out = writer.error;
			ok = false;
			break;
		}
		vayu_fill_frame(pixel, frame);
		while (!input.readyForMoreMediaData && writer.status == AVAssetWriterStatusWriting) {
			usleep(2000);
		}
		if (![adaptor appendPixelBuffer:pixel withPresentationTime:CMTimeMake(frame, VAYU_FRAME_RATE)]) {
			*error_out = writer.error;
			vayu_say("appendPixelBuffer failed at frame %d", frame);
			ok = false;
		}
		CVPixelBufferRelease(pixel);
	}
	if (!ok) {
		[writer cancelWriting];
		return false;
	}
	vayu_step_set("vt: finishWriting");
	[input markAsFinished];
	finished = dispatch_semaphore_create(0);
	[writer finishWritingWithCompletionHandler:^{
		dispatch_semaphore_signal(finished);
	}];
	dispatch_semaphore_wait(finished, dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_SEC));
	elapsed = CFAbsoluteTimeGetCurrent() - started;
	if (writer.status != AVAssetWriterStatusCompleted) {
		*error_out = writer.error;
		vayu_say("the writer ended in status %ld", (long)writer.status);
		return false;
	}
	*fps_out = elapsed > 0.0 ? (double)frames / elapsed : 0.0;
	return true;
}

/* the file's top-level atoms: 'ftyp', 'mdat', and the 'moov' without which nothing can play it */
static bool
vayu_inspect_movie(const char *path, unsigned long long *size_out, bool *moov_out, int *atoms_out)
{
	uint8_t header[16];
	struct stat status;
	unsigned long long at = 0;
	int fd;
	bool moov = false;
	int atoms = 0;

	*size_out = 0;
	*moov_out = false;
	*atoms_out = 0;
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		vayu_say("open(%s): %s", path, strerror(errno));
		return false;
	}
	if (fstat(fd, &status) != 0) {
		vayu_say("fstat(%s): %s", path, strerror(errno));
		close(fd);
		return false;
	}
	*size_out = (unsigned long long)status.st_size;
	while (at + 8 <= (unsigned long long)status.st_size) {
		uint32_t word;
		unsigned long long box;
		char type[5];
		size_t header_size = 8;

		if (pread(fd, header, sizeof(header), (off_t)at) < 8) {
			break;
		}
		word = ((uint32_t)header[0] << 24) | ((uint32_t)header[1] << 16) |
		    ((uint32_t)header[2] << 8) | (uint32_t)header[3];
		memcpy(type, header + 4, 4);
		type[4] = '\0';
		box = word;
		if (word == 1) {
			if (pread(fd, header, sizeof(header), (off_t)at) < 16) {
				break;
			}
			box = 0;
			for (size_t i = 0; i < 8; i++) {
				box = (box << 8) | header[8 + i];
			}
			header_size = 16;
		} else if (word == 0) {
			box = (unsigned long long)status.st_size - at;
		}
		if (box < header_size) {
			break;
		}
		printf("  atom '%s' %llu bytes at %llu\n", type, box, at);
		if (strcmp(type, "moov") == 0) {
			moov = true;
		}
		atoms++;
		at += box;
	}
	close(fd);
	*moov_out = moov;
	*atoms_out = atoms;
	return true;
}

static int
vayu_vt_command(const char *output)
{
	NSString *codecs[2] = { AVVideoCodecTypeHEVC, AVVideoCodecTypeH264 };
	const char *names[2] = { "HEVC", "H.264" };
	NSString *path = [NSString stringWithUTF8String:output];
	NSURL *url;
	size_t i;

	if (path == nil) {
		vayu_say("%s is not valid UTF-8", output);
		return 2;
	}
	url = [NSURL fileURLWithPath:path];

	for (i = 0; i < 2; i++) {
		NSError *error = nil;
		unsigned long long size = 0;
		bool moov = false;
		int atoms = 0;
		double fps = 0.0;
		char label[64];

		[[NSFileManager defaultManager] removeItemAtURL:url error:NULL];
		snprintf(label, sizeof(label), "vt %s: 90 frames, %dx%d", names[i], VAYU_WIDTH, VAYU_HEIGHT);
		vayu_step_set(label);
		printf("\n%s: %d frames, %dx%d, %d fps, AVAssetWriter\n", names[i], VAYU_FRAMES, VAYU_WIDTH,
		    VAYU_HEIGHT, VAYU_FRAME_RATE);
		if (!vayu_write_movie(url, codecs[i], VAYU_FRAMES, &fps, &error)) {
			vayu_say("%s: the writer failed: domain=%s code=%ld %s", names[i],
			    error != nil ? [[error domain] UTF8String] : "(none)",
			    error != nil ? (long)[error code] : 0,
			    error != nil ? [[error localizedDescription] UTF8String] : "no NSError");
			if (error != nil && [error userInfo].count != 0) {
				vayu_say("%s: userInfo %s", names[i],
				    [[[error userInfo] description] UTF8String]);
			}
			vayu_say("%s: hint: the writer must be able to create %s; as mobile, a directory "
			    "like /var/mobile is writable and / is not", names[i], output);
			continue;
		}
		vayu_step_set("vt: inspect the file");
		printf("  encoded %.1f fps (wall clock)\n", fps);
		if (!vayu_inspect_movie(output, &size, &moov, &atoms)) {
			continue;
		}
		printf("  %s: %llu bytes, %d atom(s), moov %s\n", output, size, atoms,
		    moov ? "present" : "MISSING");
		if (size == 0 || !moov) {
			vayu_say("%s: the file is not a playable movie", names[i]);
			continue;
		}
		if (i > 0) {
			vayu_say("the H.264 fallback wrote the file; HEVC could not (see above)");
		}
		return 0;
	}
	vayu_say("neither HEVC nor H.264 could be encoded; nothing was written");
	return 1;
}

/* ---- replay ------------------------------------------------------------------------------------ */

static void
vayu_print_error(const char *what, NSError *error)
{
	if (error == nil) {
		vayu_say("%s: no NSError", what);
		return;
	}
	vayu_say("%s: NSError domain=%s code=%ld description=%s", what,
	    [[error domain] UTF8String] != NULL ? [[error domain] UTF8String] : "(none)",
	    (long)[error code],
	    [[error localizedDescription] UTF8String] != NULL ?
	    [[error localizedDescription] UTF8String] : "(no description)");
	if ([error userInfo].count != 0) {
		vayu_say("%s: userInfo %s", what, [[[error userInfo] description] UTF8String]);
	}
}

/* the newest ScreenRecording_*.mp4 ReplayKit left in the photo library, or nil */
static NSURL *
vayu_newest_screen_recording(void)
{
	NSFileManager *manager = [NSFileManager defaultManager];
	NSMutableArray<NSURL *> *candidates = [NSMutableArray array];
	NSDirectoryEnumerator<NSString *> *entries =
	    [manager enumeratorAtPath:@"/var/mobile/Media/DCIM"];
	NSString *relative;
	NSURL *newest = nil;
	NSDate *newest_date = nil;

	while ((relative = [entries nextObject]) != nil) {
		if (![[relative lastPathComponent] hasPrefix:@"ScreenRecording_"] ||
		    ![[relative pathExtension] isEqualToString:@"mp4"]) {
			continue;
		}
		[candidates addObject:[NSURL fileURLWithPath:
		    [@"/var/mobile/Media/DCIM" stringByAppendingPathComponent:relative]]];
	}
	for (NSURL *candidate in candidates) {
		NSDictionary *attributes = [manager attributesOfItemAtPath:[candidate path] error:NULL];
		NSDate *date = attributes[NSFileModificationDate];

		if (date != nil && (newest_date == nil || [date compare:newest_date] == NSOrderedDescending)) {
			newest_date = date;
			newest = candidate;
		}
	}
	if (newest != nil) {
		vayu_say("the photo library has %lu screen recording(s); newest %s",
		    (unsigned long)candidates.count, [[newest path] UTF8String] != NULL ?
		    [[newest path] UTF8String] : "?");
	} else {
		vayu_say("no ScreenRecording_*.mp4 in /var/mobile/Media/DCIM");
	}
	return newest;
}

/* ---- cc-probe: the native "tap the tile" path, looked at and left alone ------------------------ */

/*
 * Read a whole small file. Returns the bytes read (the buffer is always NUL-terminated), -1 when it
 * cannot be opened, -2 when the read itself failed; errno is untouched for the caller. *truncated is
 * set when the file is larger than the buffer, which for a module configuration means "not ours".
 */
static long
vayu_read_small_file(const char *path, char *buffer, size_t capacity, bool *truncated)
{
	int descriptor;
	size_t total = 0;

	if (truncated != NULL) {
		*truncated = false;
	}
	descriptor = open(path, O_RDONLY);
	if (descriptor < 0) {
		return -1;
	}
	while (total + 1 < capacity) {
		ssize_t got = read(descriptor, buffer + total, capacity - 1 - total);

		if (got < 0) {
			if (errno == EINTR) {
				continue;
			}
			close(descriptor);
			return -2;
		}
		if (got == 0) {
			break;
		}
		total += (size_t)got;
	}
	if (total + 1 >= capacity) {
		if (truncated != NULL) {
			*truncated = true;
		}
	}
	buffer[total] = '\0';
	close(descriptor);
	return (long)total;
}

static int
vayu_count_screen_recordings(void)
{
	DIR *directory = opendir("/var/mobile/Media/DCIM");
	struct dirent *entry;
	int count = 0;

	if (directory == NULL) {
		return -1;
	}
	while ((entry = readdir(directory)) != NULL) {
		char child[512];
		struct stat status;

		if (entry->d_name[0] == '.') {
			continue;
		}
		snprintf(child, sizeof(child), "%s/%s", "/var/mobile/Media/DCIM", entry->d_name);
		if (stat(child, &status) != 0) {
			continue;
		}
		if (S_ISDIR(status.st_mode)) {
			DIR *nested = opendir(child);
			struct dirent *file;

			if (nested == NULL) {
				continue;
			}
			while ((file = readdir(nested)) != NULL) {
				if (strncmp(file->d_name, "ScreenRecording_", 16) == 0) {
					count++;
				}
			}
			closedir(nested);
		} else if (strncmp(entry->d_name, "ScreenRecording_", 16) == 0) {
			count++;
		}
	}
	closedir(directory);
	return count;
}

/* whether a process of this name is visible; "not visible" is never reported as "not running" */
static bool
vayu_process_visible(const char *name, int *visible)
{
	int mib[4];
	struct kinfo_proc *processes;
	size_t length = 0, count, i;
	bool found = false;

	if (visible != NULL) {
		*visible = 0;
	}
	mib[0] = CTL_KERN;
	mib[1] = KERN_PROC;
	mib[2] = KERN_PROC_ALL;
	mib[3] = 0;
	if (sysctl(mib, 4, NULL, &length, NULL, 0) != 0 || length == 0) {
		return false;
	}
	processes = (struct kinfo_proc *)malloc(length);
	if (processes == NULL) {
		return false;
	}
	if (sysctl(mib, 4, processes, &length, NULL, 0) != 0) {
		free(processes);
		return false;
	}
	count = length / sizeof(struct kinfo_proc);
	if (visible != NULL) {
		*visible = (int)count;
	}
	for (i = 0; i < count; i++) {
		if (strcmp(processes[i].kp_proc.p_comm, name) == 0) {
			found = true;
			break;
		}
	}
	free(processes);
	return found;
}

/*
 * The launchd Mach service behind ReplayKit. bootstrap_look_up answers whether replayd has checked in
 * with launchd at all -- no message is sent, nothing is asked of replayd -- and it is resolved with
 * dlsym() so that a later SDK that has dropped <servers/bootstrap.h> still builds this tool.
 */
typedef kern_return_t (*vayu_bootstrap_look_up_fn)(mach_port_t bootstrap, const char *service,
    mach_port_t *port);

static void
vayu_mach_service_state(const char *service)
{
	static vayu_bootstrap_look_up_fn lookup;
	static bool resolved;
	mach_port_t bootstrap = MACH_PORT_NULL, port = MACH_PORT_NULL;
	kern_return_t result;

	if (!resolved) {
		resolved = true;
		lookup = (vayu_bootstrap_look_up_fn)dlsym(RTLD_DEFAULT, "bootstrap_look_up");
	}
	if (lookup == NULL) {
		vayu_say("%s: bootstrap_look_up is not reachable in this image; not checked", service);
		return;
	}
	if (task_get_bootstrap_port(mach_task_self(), &bootstrap) != KERN_SUCCESS ||
	    bootstrap == MACH_PORT_NULL) {
		vayu_say("%s: this process has no bootstrap port; not checked", service);
		return;
	}
	result = lookup(bootstrap, service, &port);
	if (result == KERN_SUCCESS && port != MACH_PORT_NULL) {
		vayu_say("%s: REGISTERED with launchd (replayd is up)", service);
		(void)mach_port_deallocate(mach_task_self(), port);
	} else {
		vayu_say("%s: not registered (bootstrap_look_up %d)", service, (int)result);
	}
}

/*
 * One Control Center module-configuration file: what it is, whether the Screen Recording module is in
 * it, and what vayu_cc_module_config_patch() would do. True when the module is already there.
 */
static bool
vayu_cc_probe_file(const char *path, const char *label)
{
	static char content[VAYU_CC_PROBE_BYTES];
	struct vayu_cc_patch_info info;
	struct stat status;
	bool truncated = false, present = false;
	long length;
	int patch;

	printf("\n  %s\n    %s\n", label, path);
	if (stat(path, &status) != 0) {
		printf("    not there: %s%s\n", strerror(errno),
		    errno == ENOENT ? " -- Control Center has never been configured, so this is the file"
		    " vayu_preboot generates" : "");
		return false;
	}
	length = vayu_read_small_file(path, content, sizeof(content), &truncated);
	if (length < 0) {
		printf("    cannot be read: %s\n", strerror(errno));
		return false;
	}
	printf("    %lld bytes, uid %d, mode %04o%s\n", (long long)status.st_size, (int)status.st_uid,
	    (unsigned int)(status.st_mode & 07777),
	    truncated ? " (only the first 65535 bytes were read)" : "");
	if (length >= 6 && memcmp(content, "bplist", 6) == 0) {
		printf("    format: binary plist -- the XML patcher refuses it (VAYU_CC_ERR_MALFORMED),"
		    " it has to be regenerated\n");
		return false;
	}
	if (length == 0 || content[0] != '<') {
		printf("    format: neither XML nor a binary plist\n");
		return false;
	}
	printf("    format: XML plist\n");
	printf("    %s: %s (plain text scan)\n", VAYU_CC_MODULE_ID,
	    vayu_cc_plist_mentions_module(content, (size_t)length) ? "PRESENT" : "absent");
	patch = vayu_cc_module_config_patch(content, (size_t)length, NULL, 0, &info);
	if (patch != VAYU_CC_OK) {
		printf("    patch: cannot be computed (status %d)\n", patch);
		return false;
	}
	present = info.already_present;
	printf("    patch dry run: %zu byte(s), %s\n", info.length,
	    info.created ? "a fresh plist would be generated" :
	    info.already_present ? "already there, a byte copy would be written" :
	    info.inserted_key ? "<key>" VAYU_CC_MODULE_KEY "</key> + <array> would be added" :
	    "the module string would be inserted into the existing array");
	return present;
}

/* the class table and recorder flags the tile actually needs */
static const char *
vayu_class_state(const char *name)
{
	return objc_getClass(name) != NULL ? "present" : "absent";
}

static BOOL
vayu_bool_selector(id object, const char *name)
{
	SEL selector = sel_registerName(name);

	if (object == nil || ![object respondsToSelector:selector]) {
		return NO;
	}
	return ((BOOL (*)(id, SEL))objc_msgSend)(object, selector);
}

/*
 * RPScreenRecorder, its private selectors, and the Control Center module class. Prints, never starts
 * anything: this is the "is the tile even possible here" half of cc-probe.
 */
static void
vayu_replay_preflight(void)
{
	static const char *const classes[] = {
		"RPScreenRecorder",
		"RPDaemonProxy",
		"RPControlCenterModuleHQLR",
		"RPControlCenterMenuModuleViewController",
		"RPScreenRecorderCameraCaptureSession",
	};
	static const char *const selectors[] = {
		"startSystemRecordingWithMicrophoneEnabled:handler:",
		"startRecordingWithMicrophoneEnabled:handler:",
		"stopSystemRecordingWithURLHandler:",
		"stopSystemRecordingWithHandler:",
		"stopRecordingWithHandler:",
	};
	Class recorder_class;
	id recorder;
	size_t i;

	printf("\nReplayKit:\n");
	for (i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
		printf("  class %-42s %s\n", classes[i], vayu_class_state(classes[i]));
	}
	recorder_class = objc_getClass("RPScreenRecorder");
	if (recorder_class == NULL) {
		printf("  RPScreenRecorder is not in this image: no ReplayKit screen recording here\n");
		return;
	}
	recorder = ((id (*)(id, SEL))objc_msgSend)(recorder_class,
	    sel_registerName("sharedRecorder"));
	if (recorder == nil) {
		printf("  +[RPScreenRecorder sharedRecorder] returned nil\n");
		return;
	}
	printf("  isAvailable=%d isScreenRecordingAvailable=%d isRecording=%d\n",
	    (int)vayu_bool_selector(recorder, "isAvailable"),
	    (int)vayu_bool_selector(recorder, "isScreenRecordingAvailable"),
	    (int)vayu_bool_selector(recorder, "isRecording"));
	printf("  isMicrophoneEnabled=%d isRecordingPaused=%d\n",
	    (int)vayu_bool_selector(recorder, "isMicrophoneEnabled"),
	    (int)vayu_bool_selector(recorder, "isRecordingPaused"));
	for (i = 0; i < sizeof(selectors) / sizeof(selectors[0]); i++) {
		printf("  selector %-46s %s\n", selectors[i],
		    [recorder respondsToSelector:sel_registerName(selectors[i])] ?
		    "present" : "absent");
	}
	if (!vayu_bool_selector(recorder, "isAvailable")) {
		printf("  isAvailable is NO: ReplayKit refuses this process. It wants the\n"
		    "    com.apple.ReplayKit.* entitlement (see vayu_screenrec.entitlements), replayd\n"
		    "    reachable, and a caller that is not sandboxed away from the screen\n");
	}
}

/* where a recording would land, and whether it could: DCIM, the photo library, free space */
static void
vayu_dcim_report(void)
{
	static const char *const directories[] = {
		"/var/mobile/Media/DCIM",
		"/var/mobile/Media/DCIM/100APPLE",
		"/var/mobile/Library/ReplayKit",
	};
	struct statfs space;
	size_t i;
	int recordings;

	printf("\nphoto library:\n");
	for (i = 0; i < sizeof(directories) / sizeof(directories[0]); i++) {
		struct stat status;

		if (stat(directories[i], &status) != 0) {
			printf("  %-40s not there (%s)\n", directories[i], strerror(errno));
			continue;
		}
		printf("  %-40s %s, writable %s\n", directories[i],
		    S_ISDIR(status.st_mode) ? "directory" : "NOT a directory",
		    access(directories[i], W_OK) == 0 ? "yes" : "no");
	}
	if (statfs("/var/mobile/Media", &space) == 0) {
		printf("  /var/mobile/Media: %.1f MB free of %.1f MB\n",
		    (double)space.f_bavail * (double)space.f_bsize / (1024.0 * 1024.0),
		    (double)space.f_blocks * (double)space.f_bsize / (1024.0 * 1024.0));
	}
	recordings = vayu_count_screen_recordings();
	if (recordings < 0) {
		printf("  ScreenRecording_*.mp4: DCIM cannot be listed\n");
	} else {
		printf("  ScreenRecording_*.mp4 in DCIM: %d\n", recordings);
	}
}

/* the boot-arg the dylib reads, and the policy decisions it implies on this device */
static void
vayu_bootarg_report(void)
{
	char args[VAYU_REPLAY_BOOTARGS_MAX];
	struct vayu_replay_cfg cfg;
	struct vayu_replay_retry_plan plan;
	struct stat status;
	char fourcc[8];
	size_t size = sizeof(args) - 1;

	memset(args, 0, sizeof(args));
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		args[0] = '\0';
	}
	args[sizeof(args) - 1] = '\0';
	vayu_replay_cfg_parse(args, &cfg);
	printf("\nlibhakios-replay.dylib:\n");
	printf("  vayu_replay_enc=%d%s, vayu_replay_hevc_fallback=%d%s, vayu_replay_threads=%d%s\n",
	    cfg.enc, cfg.enc_given ? "" : " (not given: the default, off)", cfg.hevc_fallback,
	    cfg.hevc_fallback_given ? "" : " (default)", cfg.threads,
	    cfg.threads_given ? "" : " (default)");
	if (cfg.bad_values != 0 || cfg.unknown != 0) {
		printf("  boot-args: %d value(s) not understood, %d vayu_replay_* key(s) unknown\n",
		    cfg.bad_values, cfg.unknown);
	}
	if (vayu_replay_retry_plan_for_failure(&cfg, VAYU_REPLAY_CODEC_HEVC, -12912, 0, NULL,
	    &plan)) {
		printf("  policy: an 'hvc1' create that fails -12912 is retried as '%s' with\n"
		    "    EncoderID=%s, EnableHardwareAcceleratedVideoEncoder=false, "
		    "RequireHardwareAcceleratedVideoEncoder=false\n",
		    vayu_fourcc(plan.codec_type, fourcc), plan.encoder_id);
	} else {
		printf("  policy: no retry is armed (vayu_replay_enc is off): a -12912 stays a "
		    "-12912\n");
	}
	if (stat(VAYU_LOG_PATH, &status) == 0) {
		printf("  %s: %lld bytes (the dylib's own account)\n", VAYU_LOG_PATH,
		    (long long)status.st_size);
	} else {
		printf("  %s: not there (the dylib is not injected, or vayu_replay_enc=0)\n",
		    VAYU_LOG_PATH);
	}
}

/*
 * The whole report. Exit 0 when the Screen Recording module is configured in at least one of the
 * module-configuration files, 1 when none of them has it (which is exactly the state vayu_preboot's
 * seed has to change), so a script can act on the answer.
 */
static int
vayu_cc_probe_command(void)
{
	struct stat status;
	bool present = false;
	int visible = 0, patch;
	struct vayu_cc_patch_info info;

	printf("vayu_screenrec cc-probe: the native Control Center Screen Recording path\n");
	printf("  running as uid %d, euid %d\n", (int)getuid(), (int)geteuid());

	printf("\nControl Center module configuration (%s):\n", VAYU_CC_CONTROL_CENTER_DIR);
	if (stat(VAYU_CC_CONTROL_CENTER_DIR, &status) != 0) {
		printf("  the directory is not there (%s)\n", strerror(errno));
	}
	if (vayu_cc_probe_file(VAYU_CC_MODULE_CONFIG_PATH,
	    "iOS 16.5 and iOS 18-27: the module-identifiers array")) {
		present = true;
	}
	if (vayu_cc_probe_file(VAYU_CC_MODULE_CONFIG_V2_PATH, "iOS 18-27: the v2 layout")) {
		present = true;
	}
	if (vayu_cc_probe_file(VAYU_CC_DEFAULT_MODULE_ORDER_PATH,
	    "iOS 18-27: the default module order")) {
		present = true;
	}
	printf("\n  vayu_preboot seeds %s into the \"%s\" array of\n    %s\n", VAYU_CC_MODULE_ID,
	    VAYU_CC_MODULE_KEY, VAYU_CC_MODULE_CONFIG_PATH);
	patch = vayu_cc_module_config_patch(NULL, 0, NULL, 0, &info);
	if (patch == VAYU_CC_OK) {
		printf("  a generated file would be %zu byte(s), with the module as its only "
		    "identifier\n", info.length);
	}

	printf("\nreplayd:\n");
	if (stat(VAYU_REPLAYD, &status) != 0) {
		printf("  %-40s not there (%s)\n", VAYU_REPLAYD, strerror(errno));
	} else {
		printf("  %-40s %lld bytes, mode %04o\n", VAYU_REPLAYD, (long long)status.st_size,
		    (unsigned int)(status.st_mode & 07777));
	}
	printf("  process replayd: %s (%d process(es) visible to uid %d)\n",
	    vayu_process_visible("replayd", &visible) ? "running" : "not visible", visible,
	    (int)getuid());
	vayu_mach_service_state("com.apple.replayd");

	vayu_replay_preflight();
	vayu_dcim_report();
	vayu_bootarg_report();

	printf("\nverdict: the Screen Recording tile is %s in the Control Center configuration\n",
	    present ? "CONFIGURED" : "NOT configured (seed it with vayu_preboot, then respring)");
	return present ? 0 : 1;
}

static int
vayu_replay_command(double seconds, const char *output)
{
	Class recorder_class;
	id recorder;
	SEL shared = sel_registerName("sharedRecorder");
	SEL is_available = sel_registerName("isAvailable");
	SEL is_screen_available = sel_registerName("isScreenRecordingAvailable");
	SEL is_recording = sel_registerName("isRecording");
	SEL start_system = sel_registerName("startSystemRecordingWithMicrophoneEnabled:handler:");
	SEL start_public = sel_registerName("startRecordingWithMicrophoneEnabled:handler:");
	SEL stop_url = sel_registerName("stopSystemRecordingWithURLHandler:");
	SEL stop_system = sel_registerName("stopSystemRecordingWithHandler:");
	SEL stop_public = sel_registerName("stopRecordingWithHandler:");
	__block NSError *callback_error = nil;
	__block NSURL *recorded = nil;
	__block BOOL stopped = NO;
	NSDate *deadline;
	BOOL started = NO;
	Class proxy_class;
	void *replaykit;

	replaykit = dlopen(VAYU_REPLAYKIT, RTLD_NOW | RTLD_LOCAL);
	proxy_class = objc_getClass("RPDaemonProxy");
	vayu_say("ReplayKit %s; RPDaemonProxy %s", replaykit != NULL ? "loaded" : "NOT loadable",
	    proxy_class != NULL ? "present" : "absent");
	recorder_class = objc_getClass("RPScreenRecorder");
	if (recorder_class == NULL) {
		vayu_say("RPScreenRecorder is not in this image: no ReplayKit screen recording here");
		return 1;
	}
	recorder = ((id (*)(id, SEL))objc_msgSend)(recorder_class, shared);
	if (recorder == nil) {
		vayu_say("+[RPScreenRecorder sharedRecorder] returned nil");
		return 1;
	}
	vayu_replay_preflight();
	vayu_dcim_report();
	vayu_say("RPScreenRecorder: isAvailable=%d isScreenRecordingAvailable=%d isRecording=%d",
	    (int)((BOOL (*)(id, SEL))objc_msgSend)(recorder, is_available),
	    (int)((BOOL (*)(id, SEL))objc_msgSend)(recorder, is_screen_available),
	    (int)((BOOL (*)(id, SEL))objc_msgSend)(recorder, is_recording));
	vayu_step_set("replay: preflight done");

	vayu_step_set("replay: start");
	if ([recorder respondsToSelector:start_system]) {
		vayu_say("start: startSystemRecordingWithMicrophoneEnabled:handler:");
		((void (*)(id, SEL, BOOL, void (^)(id)))objc_msgSend)(recorder, start_system, NO,
		    ^(id result) {
			if (result != nil && [result isKindOfClass:[NSError class]]) {
				callback_error = (NSError *)result;
			}
		});
		started = YES;
	} else if ([recorder respondsToSelector:start_public]) {
		vayu_say("start: startRecordingWithMicrophoneEnabled:handler: (no system recording)");
		((void (*)(id, SEL, BOOL, void (^)(id)))objc_msgSend)(recorder, start_public, NO,
		    ^(id result) {
			if (result != nil && [result isKindOfClass:[NSError class]]) {
				callback_error = (NSError *)result;
			}
		});
		started = YES;
	}
	if (!started) {
		vayu_say("RPScreenRecorder has neither start selector in this image");
		return 1;
	}
	/* the start callback lands on a queue of ReplayKit's; the run loop has to keep turning */
	deadline = [NSDate dateWithTimeIntervalSinceNow:5.0];
	while (callback_error == nil && [deadline timeIntervalSinceNow] > 0 &&
	    !((BOOL (*)(id, SEL))objc_msgSend)(recorder, is_recording)) {
		[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
		    beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
	}
	if (callback_error != nil) {
		vayu_print_error("start", callback_error);
		callback_error = nil;
	}
	vayu_say("recording: isRecording=%d; leaving it running for %.1f s",
	    (int)((BOOL (*)(id, SEL))objc_msgSend)(recorder, is_recording), seconds);
	vayu_step_set("replay: recording");
	deadline = [NSDate dateWithTimeIntervalSinceNow:seconds];
	while ([deadline timeIntervalSinceNow] > 0) {
		[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
		    beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
	}
	vayu_step_set("replay: stop");
	if ([recorder respondsToSelector:stop_url]) {
		vayu_say("stop: stopSystemRecordingWithURLHandler:");
		((void (*)(id, SEL, void (^)(id)))objc_msgSend)(recorder, stop_url, ^(id result) {
			if (result != nil && [result isKindOfClass:[NSURL class]]) {
				recorded = (NSURL *)result;
			} else if (result != nil && [result isKindOfClass:[NSError class]]) {
				callback_error = (NSError *)result;
			}
			stopped = YES;
		});
	} else if ([recorder respondsToSelector:stop_system]) {
		vayu_say("stop: stopSystemRecordingWithHandler:");
		((void (*)(id, SEL, void (^)(id)))objc_msgSend)(recorder, stop_system, ^(id result) {
			if (result != nil && [result isKindOfClass:[NSURL class]]) {
				recorded = (NSURL *)result;
			} else if (result != nil && [result isKindOfClass:[NSError class]]) {
				callback_error = (NSError *)result;
			}
			stopped = YES;
		});
	} else if ([recorder respondsToSelector:stop_public]) {
		vayu_say("stop: stopRecordingWithHandler: (the public one; the URL comes from the library)");
		((void (*)(id, SEL, void (^)(id)))objc_msgSend)(recorder, stop_public, ^(id result) {
			if (result != nil && [result isKindOfClass:[NSError class]]) {
				callback_error = (NSError *)result;
			}
			stopped = YES;
		});
	} else {
		vayu_say("RPScreenRecorder has no stop selector in this image");
		return 1;
	}
	deadline = [NSDate dateWithTimeIntervalSinceNow:60.0];
	while (!stopped && [deadline timeIntervalSinceNow] > 0) {
		[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
		    beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
	}
	if (!stopped) {
		vayu_say("the stop callback never came (60 s)");
	}
	if (callback_error != nil) {
		vayu_print_error("recording", callback_error);
	}
	if (recorded != nil) {
		vayu_say("ReplayKit saved %s", [[recorded path] UTF8String] != NULL ?
		    [[recorded path] UTF8String] : "(no file path)");
	} else {
		recorded = vayu_newest_screen_recording();
	}
	if (recorded == nil) {
		vayu_say("no recording was saved: no URL from ReplayKit, nothing in the photo library");
		return 1;
	}
	{
		NSFileManager *manager = [NSFileManager defaultManager];
		NSString *destination_path = [NSString stringWithUTF8String:output];
		NSURL *destination;
		NSError *error = nil;

		if (destination_path == nil) {
			vayu_say("%s is not valid UTF-8", output);
			return 2;
		}
		destination = [NSURL fileURLWithPath:destination_path];

		[manager removeItemAtURL:destination error:NULL];
		if (![manager copyItemAtURL:recorded toURL:destination error:&error]) {
			vayu_print_error("copy", error);
			return 1;
		}
		vayu_say("copied %s -> %s (%llu bytes)",
		    [[recorded path] UTF8String] != NULL ? [[recorded path] UTF8String] : "?", output,
		    [[[manager attributesOfItemAtPath:[destination path] error:NULL]
		    objectForKey:NSFileSize] unsignedLongLongValue]);
	}
	return 0;
}

/* ---- main -------------------------------------------------------------------------------------- */

static void
vayu_usage(void)
{
	fprintf(stderr,
	    "usage: vayu_screenrec [--root] list\n"
	    "       vayu_screenrec [--root] vt [out.mp4]\n"
	    "       vayu_screenrec [--root] vtraw [out.mp4]\n"
	    "       vayu_screenrec [--root] replay [seconds] [out.mp4]\n"
	    "       vayu_screenrec [--root] cc-probe\n"
	    "       vayu_screenrec [--root] --cc-probe\n");
}

/* the command itself, with the arguments that follow it; the caller has dropped privileges */

/* ---- vtraw: direct VideoToolbox VTCompressionSessionCreate + AVAssetWriter passthrough ---- */
struct vayu_vtraw_ctx {
	AVAssetWriter *writer;
	AVAssetWriterInput *input;
	int encoded_frames;
	unsigned long long encoded_bytes;
	bool writer_started;
	bool failed;
};

static void
vayu_vtraw_cb(void *refcon, void *source_refcon, OSStatus status, VTEncodeInfoFlags flags,
    CMSampleBufferRef sample)
{
	struct vayu_vtraw_ctx *ctx = (struct vayu_vtraw_ctx *)refcon;
	(void)source_refcon;
	(void)flags;
	if (status != noErr || sample == NULL) {
		if (!ctx->failed) {
			vayu_say("vtraw cb: status=%d sample=%p", (int)status, (void *)sample);
			ctx->failed = true;
		}
		return;
	}
	ctx->encoded_frames++;
	CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sample);
	if (bb != NULL) {
		ctx->encoded_bytes += (unsigned long long)CMBlockBufferGetDataLength(bb);
	}
	if (ctx->writer != nil && !ctx->writer_started) {
		CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample);
		ctx->input = [[AVAssetWriterInput alloc] initWithMediaType:AVMediaTypeVideo
		    outputSettings:nil sourceFormatHint:fmt];
		ctx->input.expectsMediaDataInRealTime = NO;
		if ([ctx->writer canAddInput:ctx->input]) {
			[ctx->writer addInput:ctx->input];
			if ([ctx->writer startWriting]) {
				[ctx->writer startSessionAtSourceTime:kCMTimeZero];
				ctx->writer_started = true;
			} else {
				vayu_say("vtraw passthrough writer startWriting failed: %s",
				    [[ctx->writer.error description] UTF8String]);
			}
		}
	}
	if (ctx->writer_started && ctx->input != nil && ctx->input.readyForMoreMediaData) {
		[ctx->input appendSampleBuffer:sample];
	}
}

static int
vayu_vtraw_command(const char *output)
{
	const CMVideoCodecType codecs[2] = { kCMVideoCodecType_HEVC, kCMVideoCodecType_H264 };
	const char *names[2] = { "hvc1", "avc1" };
	NSDictionary *pb_attrs = @{
		(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
		(__bridge NSString *)kCVPixelBufferWidthKey: @(VAYU_WIDTH),
		(__bridge NSString *)kCVPixelBufferHeightKey: @(VAYU_HEIGHT),
	};
	NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:output]];

	for (int i = 0; i < 2; i++) {
		VTCompressionSessionRef sess = NULL;
		struct vayu_vtraw_ctx ctx = { 0 };
		NSError *werr = nil;
		[[NSFileManager defaultManager] removeItemAtURL:url error:NULL];
		ctx.writer = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeMPEG4 error:&werr];
		if (ctx.writer == nil) {
			vayu_say("vtraw %s: AVAssetWriter init error: %s", names[i],
			    werr ? [[werr description] UTF8String] : "nil");
		}
		/*
		 * The f33 policy, by hand, so the harness exercises exactly what the dylib does:
		 * attempt 1 keeps EnableHardwareAcceleratedVideoEncoder explicitly false (never
		 * removed) and has no RequireHardwareAcceleratedVideoEncoder at all; attempt 2 -- on any
		 * of -12912/-12908/-12902 -- asks for 'hvc1' with the software EncoderID the dylib
		 * registers, and both hardware flags explicitly false.
		 */
		NSMutableDictionary *enc_spec = [NSMutableDictionary dictionary];
		enc_spec[@"EnableHardwareAcceleratedVideoEncoder"] = @NO;
		OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, VAYU_WIDTH, VAYU_HEIGHT,
		    codecs[i], (__bridge CFDictionaryRef)enc_spec, (__bridge CFDictionaryRef)pb_attrs, NULL, vayu_vtraw_cb, &ctx, &sess);
		vayu_say("vtraw %s: attempt 1 (EnableHardware=false, no Require) -> %d (sess=%p)",
		    names[i], (int)st, (void *)sess);
		if (st != noErr) {
			NSString *software_id = [NSString stringWithUTF8String:
			    VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID];
			NSMutableDictionary *retry = [enc_spec mutableCopy];
			retry[@"RequireHardwareAcceleratedVideoEncoder"] = @NO;
			if (software_id != nil) {
				retry[@"EncoderID"] = software_id;
			}
			st = VTCompressionSessionCreate(kCFAllocatorDefault, VAYU_WIDTH, VAYU_HEIGHT,
			    kCMVideoCodecType_HEVC, (__bridge CFDictionaryRef)retry, (__bridge CFDictionaryRef)pb_attrs, NULL, vayu_vtraw_cb, &ctx, &sess);
			vayu_say("vtraw %s: attempt 2 ('hvc1' + EncoderID=%s, both hardware flags false) "
			    "-> %d (sess=%p)", names[i], VAYU_REPLAY_SOFTWARE_HEVC_ENCODER_ID,
			    (int)st, (void *)sess);
		}
		if (st != noErr || sess == NULL) {
			continue;
		}
		CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
		int nframes = 60;
		for (int f = 0; f < nframes; f++) {
			CVPixelBufferRef px = NULL;
			if (CVPixelBufferCreate(kCFAllocatorDefault, VAYU_WIDTH, VAYU_HEIGHT,
			    kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)pb_attrs, &px) != kCVReturnSuccess) {
				break;
			}
			vayu_fill_frame(px, f);
			OSStatus est = VTCompressionSessionEncodeFrame(sess, px, CMTimeMake(f, VAYU_FRAME_RATE),
			    CMTimeMake(1, VAYU_FRAME_RATE), NULL, NULL, NULL);
			CVPixelBufferRelease(px);
			if (est != noErr) {
				vayu_say("vtraw %s: EncodeFrame(%d) -> %d", names[i], f, (int)est);
				break;
			}
		}
		OSStatus cst = VTCompressionSessionCompleteFrames(sess, kCMTimeInvalid);
		VTCompressionSessionInvalidate(sess);
		CFRelease(sess);
		double dt = CFAbsoluteTimeGetCurrent() - t0;
		vayu_say("vtraw %s: complete=%d encoded=%d frames bytes=%llu elapsed=%.2fs (%.1f fps) writer_started=%d",
		    names[i], (int)cst, ctx.encoded_frames, ctx.encoded_bytes, dt,
		    dt > 0 ? ctx.encoded_frames / dt : 0.0, ctx.writer_started ? 1 : 0);
		if (ctx.writer_started) {
			[ctx.input markAsFinished];
			dispatch_semaphore_t sem = dispatch_semaphore_create(0);
			[ctx.writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(sem); }];
			dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC));
			unsigned long long fsz = 0;
			bool has_moov = false;
			int natoms = 0;
			vayu_inspect_movie(output, &fsz, &has_moov, &natoms);
			vayu_say("vtraw %s: MP4 status=%ld size=%llu moov=%d atoms=%d",
			    names[i], (long)ctx.writer.status, fsz, has_moov ? 1 : 0, natoms);
			if (ctx.writer.status == AVAssetWriterStatusCompleted && has_moov) {
				return 0;
			}
		}
	}
	return 1;
}

static int
vayu_run(const char *command, int argument, int argc, char **argv)
{
	if (strcmp(command, "list") == 0) {
		return vayu_list_command();
	}
	if (strcmp(command, "cc-probe") == 0) {
		return vayu_cc_probe_command();
	}
	if (strcmp(command, "vtraw") == 0) {
		const char *output = (argument < argc) ? argv[argument] : "/private/var/mobile/Media/vayu-vtraw.mp4";
		alarm(180);
		int vtr = vayu_vtraw_command(output);
		alarm(0);
		return vtr;
	}
	if (strcmp(command, "vt") == 0) {
		const char *output = argument < argc ? argv[argument] : "out.mp4";
		int result;

		alarm(VAYU_VT_ALARM);
		result = vayu_vt_command(output);
		alarm(0);
		return result;
	}
	{
		double seconds = VAYU_REPLAY_DEFAULT;
		const char *output = "out.mp4";
		int result;

		if (argument < argc) {
			seconds = atof(argv[argument]);
			if (seconds <= 0.0) {
				vayu_say("seconds must be more than 0");
				return 2;
			}
			argument++;
		}
		if (argument < argc) {
			output = argv[argument];
		}
		alarm((unsigned int)(seconds + 180.0));
		result = vayu_replay_command(seconds, output);
		alarm(0);
		return result;
	}
}

int
main(int argc, char **argv)
{
	int argument = 1;
	bool stay_root = false, cc_probe_only = false;
	const char *command = NULL;
	int result;

	while (argument < argc && strncmp(argv[argument], "--", 2) == 0) {
		if (strcmp(argv[argument], "--root") == 0) {
			stay_root = true;
			argument++;
		} else if (strcmp(argv[argument], "--help") == 0) {
			vayu_usage();
			return 0;
		} else if (strcmp(argv[argument], "--cc-probe") == 0) {
			/* the same diagnostic the `cc-probe` command runs, spelled with -- */
			cc_probe_only = true;
			argument++;
		} else {
			vayu_say("unknown option %s", argv[argument]);
			vayu_usage();
			return 2;
		}
	}
	if (cc_probe_only) {
		command = "cc-probe";
	} else if (argument < argc) {
		command = argv[argument++];
	} else {
		vayu_usage();
		return 2;
	}
	if (strcmp(command, "list") != 0 && strcmp(command, "vt") != 0 &&
	    strcmp(command, "vtraw") != 0 && strcmp(command, "replay") != 0 &&
	    strcmp(command, "cc-probe") != 0) {
		vayu_say("unknown command %s", command);
		vayu_usage();
		return 2;
	}
	signal(SIGALRM, vayu_died);
	signal(SIGSEGV, vayu_died);
	signal(SIGBUS, vayu_died);
	signal(SIGABRT, vayu_died);
	if (!stay_root && getuid() == 0) {
		if (setgid(VAYU_MOBILE_ID) != 0 || setuid(VAYU_MOBILE_ID) != 0) {
			vayu_say("cannot become mobile (%s); ReplayKit and the media daemons want it",
			    strerror(errno));
			return 1;
		}
		setenv("HOME", "/var/mobile", 1);
		setenv("CFFIXED_USER_HOME", "/var/mobile", 1);
		vayu_say("running as mobile (%d)", VAYU_MOBILE_ID);
	}
	@autoreleasepool {
		result = vayu_run(command, argument, argc, argv);
	}
	return result;
}
