/*
 * vayu_screenrec: what the screen recorder's encoders are, whether they can encode, and whether
 * ReplayKit can record the screen -- with no app in between.
 *
 * usage: vayu_screenrec [--root] list
 *        vayu_screenrec [--root] vt [out.mp4]
 *        vayu_screenrec [--root] replay [seconds] [out.mp4]
 *
 *   list    every encoder VideoToolbox has registered in this process (codec, EncoderID,
 *           IsHardwareAccelerated, EncoderName), then every .videocodec in
 *           /System/Library/VideoCodecs/ with the encoder entry points it exports. Run it with
 *           libhakios-replay.dylib injected and the software VCPHEVC encoder appears at the top of
 *           the list -- that is the dylib's proof, from outside.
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
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define VAYU_CODEC_DIRECTORY	"/System/Library/VideoCodecs"
#define VAYU_REPLAYKIT		"/System/Library/Frameworks/ReplayKit.framework/ReplayKit"
#define VAYU_LOG_PATH		"/private/var/tmp/vayu-replay.log"
#define VAYU_MOBILE_ID		501
#define VAYU_WIDTH		540
#define VAYU_HEIGHT		1200
#define VAYU_FRAMES		90
#define VAYU_FRAME_RATE		30
#define VAYU_VT_ALARM		240
#define VAYU_REPLAY_DEFAULT	5.0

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
	vayu_say("RPScreenRecorder: isAvailable=%d isScreenRecordingAvailable=%d isRecording=%d",
	    (int)((BOOL (*)(id, SEL))objc_msgSend)(recorder, is_available),
	    (int)((BOOL (*)(id, SEL))objc_msgSend)(recorder, is_screen_available),
	    (int)((BOOL (*)(id, SEL))objc_msgSend)(recorder, is_recording));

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
	    "       vayu_screenrec [--root] replay [seconds] [out.mp4]\n");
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
		NSMutableDictionary *enc_spec = [NSMutableDictionary dictionary];
		enc_spec[@"EnableHardwareAcceleratedVideoEncoder"] = @NO;
		enc_spec[@"RequireHardwareAcceleratedVideoEncoder"] = @NO;
		if (codecs[i] == kCMVideoCodecType_HEVC) {
			enc_spec[@"EncoderID"] = @"com.apple.videotoolbox.videoencoder.hevc.vcp.sw";
		}
		OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, VAYU_WIDTH, VAYU_HEIGHT,
		    codecs[i], (__bridge CFDictionaryRef)enc_spec, (__bridge CFDictionaryRef)pb_attrs, NULL, vayu_vtraw_cb, &ctx, &sess);
		if (st != noErr) {
			/* Retry without explicit EncoderID in case system registered under another ID */
			[enc_spec removeObjectForKey:@"EncoderID"];
			st = VTCompressionSessionCreate(kCFAllocatorDefault, VAYU_WIDTH, VAYU_HEIGHT,
			    codecs[i], (__bridge CFDictionaryRef)enc_spec, (__bridge CFDictionaryRef)pb_attrs, NULL, vayu_vtraw_cb, &ctx, &sess);
		}
		vayu_say("vtraw %s: VTCompressionSessionCreate -> %d (sess=%p)", names[i], (int)st, (void *)sess);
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
	bool stay_root = false;
	const char *command;
	int result;

	while (argument < argc && strncmp(argv[argument], "--", 2) == 0) {
		if (strcmp(argv[argument], "--root") == 0) {
			stay_root = true;
			argument++;
		} else if (strcmp(argv[argument], "--help") == 0) {
			vayu_usage();
			return 0;
		} else {
			vayu_say("unknown option %s", argv[argument]);
			vayu_usage();
			return 2;
		}
	}
	if (argument >= argc) {
		vayu_usage();
		return 2;
	}
	command = argv[argument++];
	if (strcmp(command, "list") != 0 && strcmp(command, "vt") != 0 && strcmp(command, "vtraw") != 0 && strcmp(command, "replay") != 0) {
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
