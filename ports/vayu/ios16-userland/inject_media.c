static void flashlight_classes(void);
/*
 * libhakios.media.dylib: code of ours inside mediaserverd (see inject.c for how it gets there).
 *
 * mediaserverd is the audio server, and also the camera's: the capture stack of CMCapture lives
 * in the same process. Soon after it starts, that stack "prewarms" the Core Image filters of the
 * portrait mode, for which Core Image wants an OpenGL ES context; there is no GPU, the context
 * has no functions behind it, and the daemon jumps to address 0 -- every time launchd restarts
 * it. Nobody is going to take a portrait here: the prewarming is skipped.
 *
 * What the daemon is wanted for meanwhile is neither sound nor the camera: it is where
 * VideoToolbox decodes for everybody else (the service com.apple.coremedia.decompressionsession),
 * and a HEIC picture is HEVC inside. Without the daemon ImageIO has "no way to decode a HEIC",
 * and the stock wallpaper of iOS 16, whose layers are four such pictures, is its gradient alone.
 * There is no hardware decoder here; VideoToolbox takes its software one (VCPHEVC.videocodec).
 *
 * The flashlight (only where the kernel has one: torch=3, /dev/hakios-torch): Control Center's
 * button and AVFlashlight reach FigFlashlight in here, which asks the capture stack's device vendor
 * (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the camera device and its back
 * camera's stream, and sets the stream's "TorchLevel" (0 to 1). Without a camera there is no
 * vendor (it is nil), every message to it does nothing, and FigFlashlight says it has set the level
 * when nothing has been. So where there is no vendor, FigFlashlight -- and only FigFlashlight,
 * by where it calls from -- is given one of ours, with a device and a stream whose torch level goes
 * to the kernel (see flashlight_*() below). Everybody else still gets none, as before.
 *
 * The camera (only where the kernel has one: cam=5, /dev/hakios-camera): the vendor is made for
 * everybody, with the create function of our capture device (camera_device.c) in place of the
 * one H10ISP.mediacapture would give for the iPhone's ISP; the capture graph is built around it and
 * its frames reach Camera.app's preview (see camera_device.c). Its stream takes the torch level too,
 * so FigFlashlight would need nothing of its own then (not tried yet).
 *
 * What the capture stack asks of hardware this phone has none of is refused here: there is no ISP
 * processing session, so there can be no video stabilization (see video_stabilization_method below).
 *
 * A movie's sound (vayu_cam_rec_audio=1, default 0): the capture audio session has none on this phone,
 * and Camera.app's session asks for it all the same, so with the argument the audio source node's
 * output is fed from the kernel's microphone on the host clock the video frames are stamped on (see
 * the microphone's section below). Without it the node is told that it started and gives nothing, as
 * before.
 * CMCapture is not loaded yet when this library is: the methods are replaced when its image
 * arrives.
 */
#include <CoreAudioTypes/CoreAudioTypes.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include "vayu_i16_replay_cam_logic.h"
#include <sys/ucontext.h>
#include "cam_05x_f42_logic.h" /* f42_02_inject_media_hdr */
#include "cam_flash_f43_logic.h" /* f43_01_inject_media_hdr */
#include "vayu_cam_05x_f46_logic.h" /* f46_09_inject_media_hdr */
#include <unistd.h>
#include "camera_iris_fix.h" /* f38_n02_isp_livephoto */

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/*
 * Always-on crash reporter for mediaserverd (same idea as inject_app.c: killed(), plus pc/lr/sp/far,
 * dladdr symbol and a lockless ring of recent camera steps). Zero runtime cost when nothing faults.
 */
#define HAKIOS_CRUMBS 32
static volatile const char *hakios_crumbs[HAKIOS_CRUMBS];
static volatile unsigned hakios_crumb_idx;

void
hakios_crumb(const char *what)
{
	unsigned idx = __sync_fetch_and_add(&hakios_crumb_idx, 1);
	hakios_crumbs[idx % HAKIOS_CRUMBS] = what;
}

static void
killed(int number, siginfo_t *info, void *context)
{
	ucontext_t *uc = (ucontext_t *)context;
	uintptr_t pc = 0, lr = 0, sp = 0;
	uintptr_t far = info != NULL ? (uintptr_t)info->si_addr : 0;
	Dl_info sym;
	void *frames[24];
	char line[1024];
	int n, k;

	if (uc != NULL && uc->uc_mcontext != NULL) {
		pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
		sp = (uintptr_t)uc->uc_mcontext->__ss.__sp;
	}
	memset(&sym, 0, sizeof(sym));
	(void)dladdr((void *)pc, &sym);
	k = snprintf(line, sizeof(line),
	    "hakios: mediaserverd: SIGNAL %d far=%#lx pc=%#lx (unslid %#lx %s+%#lx in %s) lr=%#lx (unslid %#lx) sp=%#lx slide=%#lx\n",
	    number, (unsigned long)far, (unsigned long)pc, (unsigned long)(pc - slide),
	    sym.dli_sname ? sym.dli_sname : "?",
	    sym.dli_saddr ? (unsigned long)(pc - (uintptr_t)sym.dli_saddr) : 0UL,
	    sym.dli_fname ? sym.dli_fname : "?",
	    (unsigned long)lr, (unsigned long)(lr - slide), (unsigned long)sp, (unsigned long)slide);
	if (k > 0) write(2, line, (size_t)(k < (int)sizeof(line) ? k : (int)sizeof(line) - 1));

	n = backtrace(frames, 24);
	k = snprintf(line, sizeof(line), "hakios: mediaserverd: stack (unslid):");
	for (int i = 0; i < n && k < (int)sizeof(line) - 24; i++) {
		k += snprintf(line + k, sizeof(line) - (size_t)k, " %#lx",
		    (unsigned long)((uintptr_t)frames[i] - slide));
	}
	if (k < (int)sizeof(line) - 1) line[k++] = '\n';
	write(2, line, (size_t)k);

	unsigned cur = hakios_crumb_idx;
	k = snprintf(line, sizeof(line), "hakios: mediaserverd: crumbs:");
	for (unsigned i = (cur > 12 ? cur - 12 : 0); i < cur && k < (int)sizeof(line) - 48; i++) {
		const char *c = (const char *)hakios_crumbs[i % HAKIOS_CRUMBS];
		if (c != NULL) {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " [%s]", c);
		}
	}
	if (k < (int)sizeof(line) - 1) line[k++] = '\n';
	write(2, line, (size_t)k);

	signal(number, SIG_DFL);
	raise(number);
}

static void
install_crash_reporter(void)
{
	static char altstack_mem[SIGSTKSZ * 2];
	static const int signals[] = { SIGTRAP, SIGABRT, SIGILL, SIGSEGV, SIGBUS, SIGSYS };
	stack_t ss = { .ss_sp = altstack_mem, .ss_size = sizeof(altstack_mem), .ss_flags = 0 };
	struct sigaction act;

	(void)sigaltstack(&ss, NULL);
	memset(&act, 0, sizeof(act));
	act.sa_sigaction = killed;
	act.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER | SA_RESETHAND;
	sigemptyset(&act.sa_mask);
	for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		sigaction(signals[i], &act, NULL);
	}
}

/* +[BWCoreImageFilterRenderer prewarmPortraitFilterVersion:semanticStyleFilters:] */
static void
prewarm_portrait_filter(__unused id self, __unused SEL selector, __unused int version, __unused BOOL styles)
{
}

/* ---- the flashlight ------------------------------------------------------------------------------- */

static int torch = -1;                  /* /dev/hakios-torch */
static bool camera;                     /* /dev/hakios-camera is there */
extern int hakios_camera_device_create(const void *allocator, const void *options, void **out);
static Class vendor_class, device_class, stream_class;
static IMP original_shared_vendor;
static unsigned torch_said;

/*
 * FigFlashlight's functions that ask for the vendor, unslid (20F66): flashlight_IsAvailable,
 * _NotifyForCurrentState and _setupDevice lie together, _teardownDevice apart.
 */
static const struct { uintptr_t from, to; } flashlight_code[] = {
	{ 0x1a1fb0830UL, 0x1a1fb0c5cUL }, { 0x1a1eee5c0UL, 0x1a1eee6e8UL },
};

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] */
static id
shared_vendor(id self, SEL selector)
{
	uintptr_t caller = (uintptr_t)__builtin_return_address(0) - slide;
	id vendor = ((id (*)(id, SEL))original_shared_vendor)(self, selector);
	static id ours, camera_vendor;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

	if (vendor != NULL) {
		return vendor;
	}
	if (!camera && access("/dev/hakios-camera", F_OK) == 0) {
		camera = true;          /* (should the kernel have made it after mediaserverd started) */
		say("hakios: mediaserverd: the kernel has a camera (/dev/hakios-camera)\n");
	}
	if (camera) {
		pthread_mutex_lock(&lock);
		if (camera_vendor == NULL) {
			id made = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("BWFigCaptureDeviceVendor"), sel_registerName("alloc"));

			camera_vendor = ((id (*)(id, SEL, void *))objc_msgSend)(made, sel_registerName("initWithDeviceCreateFunction:"),
			    (void *)hakios_camera_device_create);
			say("hakios: mediaserverd: the camera's device vendor %s\n", camera_vendor ? "made (camera_device.c)" :
			    "CANNOT BE MADE");
		}
		pthread_mutex_unlock(&lock);
		return camera_vendor;
	}
	if (torch < 0 && access("/dev/hakios-torch", F_OK) == 0) { /* f43_01_lazy_torch_open */
		torch = open("/dev/hakios-torch", O_RDWR);
		if (torch >= 0 && vendor_class == Nil) {
			flashlight_classes();
			say("hakios: mediaserverd: lazy-opened /dev/hakios-torch for FigFlashlight\n");
		}
	}
	for (size_t i = 0; torch >= 0 && i < sizeof(flashlight_code) / sizeof(flashlight_code[0]); i++) {
		if (caller >= flashlight_code[i].from && caller < flashlight_code[i].to) {
			if (ours == NULL) {
				ours = class_createInstance(vendor_class, 0);
				say("hakios: mediaserverd: no camera, so no device vendor: FigFlashlight gets the flashlight's own\n");
			}
			return ours;
		}
	}
	return NULL;
}

static void
flashlight_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || torch_said < 40) {
		torch_said++;
		say("hakios: mediaserverd: the flashlight at %u of 1000%s\n", level, written == (ssize_t)sizeof(level) ? "" :
		    " (NOT TAKEN by /dev/hakios-torch)");
	}
}

/* the vendor's: one client, one device, always available to it */
static int
flashlight_register(__unused id self, __unused SEL selector, __unused int pid, __unused id description, __unused int priority,
    __unused BOOL steal, __unused BOOL share, __unused id handler)
{
	return 1;
}

static id
flashlight_copy_device(__unused id self, __unused SEL selector, __unused int client, __unused BOOL inform, int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	return class_createInstance(device_class, 0);
}

static id
flashlight_copy_stream(__unused id self, __unused SEL selector, __unused int position, __unused int type, id device)
{
	return device != NULL && object_getClass(device) == device_class ? class_createInstance(stream_class, 0) : NULL;
}

static void
flashlight_take_back(__unused id self, __unused SEL selector, __unused id device, __unused int client, __unused BOOL inform)
{
	flashlight_set(0);
}

static BOOL
flashlight_active_equals(__unused id self, __unused SEL selector, id device)
{
	return device == NULL || object_getClass(device) == device_class;
}

/* the stream's -supportedProperties: none that FigFlashlight looks for ("HighCurrentTorchEnabled") */
static id
flashlight_stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
flashlight_stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		flashlight_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS node
 * (-[FigCaptureVISPipeline _newVISNodeWithUpstreamOutput:...]) is made with the ISP's processing
 * session, and this device has no such session, so the node comes back nil, the VIS pipeline with
 * it, the movie file sink's tail pipeline with that, and captureSession_buildGraphWithConfiguration
 * tears the whole graph down -- the preview too, for all that the preview has nothing to do with
 * stabilizing a recording. The connection's stabilization method is where the whole stack reads the
 * wish from (+[FigVideoCaptureConnectionConfiguration videoStabilizationMethods:includeIris:] ->
 * cspc_getVideoStabilizationType -> the connections' FigCaptureVideoStabilizationType), and 0 there
 * means none: the graph is then built without a VIS pipeline anywhere
 * (+[FigCaptureVISPipeline visPipelineIsRequiredForFigCaptureVideoStabilizationType:] says no to
 * every type but 2 and 3), and recordings are as steady as the hand that holds the phone.
 */
static int
video_stabilization_method(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 0;
}

/*
 * The type the stack acts on. The connection configuration arrives from the application's
 * AVFoundation with the type in it, which is read straight out of the object and not computed from
 * the method above (-[FigCaptureSessionParsedConfiguration _computeVideoStabilizationTypes] only
 * fills in what the client left out), so the wish has to be refused here as well.
 */
static int
video_stabilization_type(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 0;                       /* kFigCaptureVideoStabilizationType_None */
}

/*
 * The microphone, which the capture stack has none of here. A capture session's sound comes through
 * CoreMedia's own capture audio session -- BWAudioSourceNode's start sets its properties and reads
 * its pull format, all of it through a brokered plug-in of the audio HAL -- and that plug-in is not
 * on this phone: the node's start comes back with 'nope', the HAL's word for "no such thing".
 *
 * Camera.app's session has an audio input in it, because it is a session for photographs and for
 * video both. The graph starts its source nodes late (startDeferredSourceNodesIfNeeded) and takes
 * the first error it gets for the whole graph's, so the session reported AVCaptureSessionRuntimeError
 * to the application, which took the session down and built it again, two seconds later, for ever:
 * the camera's preview came in bursts of five frames with the sensor powering down in between.
 *
 * Without vayu_cam_rec_audio the node is told that it started and produces no sound, which is all a
 * phone with no capture audio has to offer, and the rest of the graph -- the preview, the photograph
 * -- runs. Only that one error is swallowed: a microphone that is there and fails for another reason
 * still takes the session down, as it should. (The kernel's own microphone for AVAudioRecorder and
 * Voice Memos is a different path, the audio HAL's Codec input: audio_plugin.c; nothing here touches
 * it.)
 *
 * With vayu_cam_rec_audio=1 (default 0: the silence above, and a movie with no sound, which is what
 * this phone has had) the same 'nope' is the cue to take the node over: its output is fed here, from
 * the kernel's microphone -- /dev/hakios-mic, 48 kHz, 16-bit, one channel (bsd/dev/vayu_audio.c on
 * this phone, boot-arg vayu_mic=1: the audio DSP's port 0x4001, the codec's TX7/AMIC3) -- in buffers
 * of AUDIO_FRAMES samples, each stamped on the host clock, the one the capture graph's video frames
 * are stamped on (camera_device.c's frame_time()): a movie's picture and its sound are then on one
 * clock and its writer has only to lay them down in order. The kernel's ring hands a reader its
 * samples IOS_RING_KEEP (40 ms) behind the microphone, so the timeline's first sample is 40 ms before
 * the first read; a buffer's worth that the microphone does not give in its 21.3 ms is silence (a
 * movie needs sound throughout, and the DSP's stream is not to be asked to wait), and what it gives
 * over that is kept for the next buffer, the reader never more than one buffer behind.
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */

#define MIC_DEVICE              "/dev/hakios-mic"
#define AUDIO_RATE              48000
#define AUDIO_FRAMES            1024            /* one buffer: 21.3 ms, an AAC access unit's worth */
#define AUDIO_SAMPLE_BYTES      2               /* 16-bit, one channel */
#define AUDIO_PRIME_MS          40              /* (the kernel's ring keeps its reader this far behind the DSP) */
#define AUDIO_LOOK_MS           4               /* (how long one read's worth of waiting is) */
#define AUDIO_DRIFT_MS          40              /* the buffer clock this far from the host's: the timeline is moved */
#define AUDIO_NS                1000000000ull

static bool audio_capture;                      /* vayu_cam_rec_audio=1 */
static bool audio_silence;                      /* vayu_cam_audio_silence=1: a track of silence if no microphone */
static bool audio_wanted;                       /* vayu_cam_rec_audio=1 or vayu_cam_iris=1 */
static bool iris_fix;                           /* vayu_cam_iris_fix=1 or vayu_f38=1 */
static bool audio_mic_lazy;                     /* f38 (vayu_cam_mic_lazy=1): lazy-open + retry /dev/hakios-mic */
static id audio_output;                         /* BWAudioSourceNode output (retained) */
static IMP original_audio_source_start, original_audio_source_stop;
static IMP original_iris_supported;

struct audio_feed {
	id                      node;           /* whose output the buffers go to (retained while the feed runs) */
	pthread_t               thread;
	volatile bool           running;
	int                     device;         /* /dev/hakios-mic */
	CMAudioFormatDescriptionRef format;     /* 48 kHz, 16-bit, one channel, as the kernel's microphone */
	int16_t                 *samples;       /* one buffer's worth, and the microphone's ahead of it */
	int16_t                 *stage;
	size_t                  staged, stage_max;
	uint64_t                buffers;        /* given to the graph */
	uint64_t                anchor_ns;      /* when the movie's first sample was caught, on the host clock */
	uint64_t                silence, skipped, moved, real;
};
static struct audio_feed feed = { .device = -1 };
static bool said_dry;                           /* (the one line about a microphone that gave nothing) */
static __thread bool audio_ours;

static void audio_feed_end(void);

/* the host clock, in nanoseconds and in the units the frames of a movie are stamped in */
static uint64_t
audio_now_ns(void)
{
	static mach_timebase_info_data_t tb;
	uint64_t now = mach_absolute_time();

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return now * tb.numer / tb.denom;
}

static uint64_t
audio_ticks(uint64_t ns)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return ns * tb.denom / tb.numer;
}

/* the buffers' format: the kernel's microphone, 16-bit signed, one channel, packed, at 48 kHz */
static bool
audio_feed_format(void)
{
	AudioStreamBasicDescription asbd;

	if (feed.format != NULL) {
		return true;
	}
	memset(&asbd, 0, sizeof(asbd));
	asbd.mSampleRate = AUDIO_RATE;
	asbd.mFormatID = kAudioFormatLinearPCM;
	asbd.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
	asbd.mBytesPerPacket = AUDIO_SAMPLE_BYTES;
	asbd.mFramesPerPacket = 1;
	asbd.mBytesPerFrame = AUDIO_SAMPLE_BYTES;
	asbd.mChannelsPerFrame = 1;
	asbd.mBitsPerChannel = 8 * AUDIO_SAMPLE_BYTES;
	if (CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, 0, NULL, 0, NULL, NULL, &feed.format) != 0) {
		say("hakios: mediaserverd: the microphone's format cannot be made: the movie has no sound\n");
		return false;
	}
	return true;
}

/*
 * One buffer given to the graph: a block of AUDIO_FRAMES of the microphone's samples, stamped where
 * its first sample was caught. `due_ns' is the host-clock time of that sample (see the feed's thread).
 */
static void
audio_feed_emit(uint64_t due_ns, const int16_t *samples, uint32_t count)
{
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef buffer = NULL;
	CMSampleTimingInfo timing;
	id output;
	size_t bytes = (size_t)count * AUDIO_SAMPLE_BYTES;

	if (feed.format == NULL || feed.node == NULL) {
		return;
	}
	/* (the node's output, as the node itself would hand a buffer on: -[BWNodeOutput emitSampleBuffer:]) */
	output = ((id (*)(id, SEL))objc_msgSend)(feed.node, sel_registerName("output"));
	if (output == NULL) {
		return;
	}
	timing.duration = CMTimeMake(1, AUDIO_RATE);
	timing.presentationTimeStamp = CMClockMakeHostTimeFromSystemUnits(audio_ticks(due_ns));
	timing.decodeTimeStamp = kCMTimeInvalid;
	if (CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, bytes, kCFAllocatorDefault, NULL, 0, bytes,
	    kCMBlockBufferAssureMemoryNowFlag, &block) != 0 || block == NULL) {
		return;
	}
	if (CMBlockBufferReplaceDataBytes(samples, block, 0, bytes) != 0 ||
	    CMSampleBufferCreate(kCFAllocatorDefault, block, true, NULL, NULL, feed.format, (CMItemCount)count, 1, &timing, 0,
	    NULL, &buffer) != 0 || buffer == NULL) {
		CFRelease(block);
		return;
	}
	audio_ours = true;
	((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), buffer);
	audio_ours = false;
	CFRelease(buffer);
	CFRelease(block);
}

/*
 * What the microphone has given and no buffer has taken yet, topped up. A reader more than a buffer
 * behind the DSP is not kept there: the oldest of the stage is let go, so that a microphone running
 * fast never makes the sound fall further and further behind the picture.
 */
static void
audio_feed_read(void)
{
	if (feed.staged + AUDIO_FRAMES > feed.stage_max && feed.staged > AUDIO_FRAMES) {
		size_t drop = feed.staged - AUDIO_FRAMES;

		memmove(feed.stage, feed.stage + drop, (feed.staged - drop) * AUDIO_SAMPLE_BYTES);
		feed.staged -= drop;
		feed.skipped += drop;
	}
	int fd = __atomic_load_n(&feed.device, __ATOMIC_ACQUIRE);
	if (fd < 0) return;
	while (feed.staged < AUDIO_FRAMES * 2 && feed.staged < feed.stage_max) {
		ssize_t n = read(fd, feed.stage + feed.staged,
		    (feed.stage_max - feed.staged) * AUDIO_SAMPLE_BYTES);

		if (n <= 0) {
			if (n < 0 && errno == EINTR) {
				continue;
			}
			if (audio_mic_lazy && n < 0 &&
			    (errno == EBADF || errno == ENODEV || errno == ENXIO || errno == EIO)) {
				int old = __atomic_exchange_n(&feed.device, -1, __ATOMIC_ACQ_REL);
				if (old >= 0) {
					close(old);
				}
				say("hakios: mediaserverd: %s read error (%s): closing fd for lazy reopen\n",
				    MIC_DEVICE, strerror(errno));
			}
			break;
		}
		feed.staged += (size_t)n / AUDIO_SAMPLE_BYTES;
	}
}

/* the buffer's samples: what the microphone gave, and silence for the rest */
static uint32_t
audio_feed_take(int16_t *samples)
{
	uint32_t real = 0;

	audio_feed_read();
	if (feed.staged > 0) {
		real = (uint32_t)(feed.staged < AUDIO_FRAMES ? feed.staged : AUDIO_FRAMES);
		memcpy(samples, feed.stage, (size_t)real * AUDIO_SAMPLE_BYTES);
		memmove(feed.stage, feed.stage + real, (feed.staged - real) * AUDIO_SAMPLE_BYTES);
		feed.staged -= real;
	}
	if (real < AUDIO_FRAMES) {
		memset(samples + real, 0, (size_t)(AUDIO_FRAMES - real) * AUDIO_SAMPLE_BYTES);
		feed.silence += AUDIO_FRAMES - real;
	}
	return real;
}

/*
 * The feed's thread: one buffer every AUDIO_RATEth of 21.3 ms of the host clock, from the first
 * sample's time on. The buffer clock is the host's, not the microphone's: what the DSP's stream does
 * against it is said once if it is more than AUDIO_DRIFT_MS out (a stream that stalls, or a rate that
 * is not quite 48 kHz), and the timeline is moved to the host clock there -- a few tens of ms of a
 * movie's sound, once, rather than a sound that walks away from its picture.
 */
static void *
audio_feed_thread(void *context)
{
	uint64_t buffer_ns = (uint64_t)AUDIO_FRAMES * AUDIO_NS / AUDIO_RATE;
	int mic_retry = 0, mic_lazy_tries = 0;

	(void)context;
	pthread_setname_np("hakios-mic");
	while (feed.running) {
		uint64_t due = feed.anchor_ns + feed.buffers * buffer_ns, now = audio_now_ns();
		int64_t late = (int64_t)(now - due);
		uint32_t real;

		if (late < 0) {
			/* (waited in short steps: the graph stops the feed between two of them, at most) */
			uint64_t wait_us = (uint64_t)(-late) / 1000;

			if (wait_us < 1000) {
				wait_us = 1000;
			} else if (wait_us > AUDIO_LOOK_MS * 1000) {
				wait_us = AUDIO_LOOK_MS * 1000;
			}
			usleep((useconds_t)wait_us);
			continue;
		}
		if (late > (int64_t)AUDIO_DRIFT_MS * 1000000) {
			/*
			 * f15x: NEVER jump feed.anchor_ns forward — a jump puts a hole in the Live Photo audio
			 * track. Discard stale staged mic samples instead and keep timestamps continuous.
			 */
			feed.skipped += feed.staged;
			feed.staged = 0;
			if (feed.moved++ == 0 || feed.moved % 100 == 0) {
				say("hakios: mediaserverd: the movie's sound %lld ms behind host clock: dropped %llu staged sample(s), timeline kept (%llu so far)\n",
				    (long long)(late / 1000000), (unsigned long long)feed.skipped, (unsigned long long)feed.moved);
			}
		}
		/* f20: lazy /dev/hakios-mic retry (~1 Hz) if codec came up after capture session started */
		if (__atomic_load_n(&feed.device, __ATOMIC_ACQUIRE) < 0 && audio_capture) {
			if (mic_retry <= 0) {
				int mfd = open(MIC_DEVICE, O_RDONLY | O_NONBLOCK);
				if (mfd >= 0) {
					int exp = -1;
					if (__atomic_compare_exchange_n(&feed.device, &exp, mfd, 0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
						said_dry = false;
						say("hakios: mediaserverd: %s appeared; movie sound switched from silence to live microphone\n", MIC_DEVICE);
					} else {
						close(mfd);
					}
				}
				if (mic_lazy_tries < 100) mic_lazy_tries++;
				mic_retry = (audio_mic_lazy && mic_lazy_tries < 20) ? 24 : 50;
			} else {
				mic_retry--;
			}
		}
		real = audio_feed_take(feed.samples);
		if (real == 0 && !said_dry) {
			said_dry = true;
			say("hakios: mediaserverd: %s gives nothing: the movie's sound is silence for now\n", MIC_DEVICE);
		}
		audio_feed_emit(due, feed.samples, AUDIO_FRAMES);
		feed.buffers++;
		if (feed.buffers == 1) {
			say("hakios: mediaserverd: the movie's sound begins: %d samples a buffer at %d Hz, one channel, %d ms behind "
			    "the microphone\n", AUDIO_FRAMES, AUDIO_RATE, AUDIO_PRIME_MS);
		}
	}
	return NULL;
}

/* the node's output is fed from now on; false if the microphone is not there to feed it from */
static bool
audio_feed_begin(id node)
{
	audio_feed_end();
	if (!audio_feed_format() || (feed.samples = malloc(AUDIO_FRAMES * AUDIO_SAMPLE_BYTES)) == NULL) {
		return false;
	}
	feed.stage_max = AUDIO_FRAMES * 4;
	if ((feed.stage = malloc(feed.stage_max * AUDIO_SAMPLE_BYTES)) == NULL) {
		free(feed.samples);
		feed.samples = NULL;
		return false;
	}
	feed.device = open(MIC_DEVICE, O_RDONLY | O_NONBLOCK);
	if (feed.device < 0) {
		if (!audio_silence && !(audio_capture && audio_mic_lazy)) {
			free(feed.stage);
			free(feed.samples);
			feed.stage = NULL;
			feed.samples = NULL;
			return false;
		}
		/*
		 * vayu_cam_audio_silence=1 or vayu_cam_mic_lazy=1: no microphone yet, and a movie still needs
		 * its sound track; emit silence on the host clock while audio_feed_thread retries open().
		 */
		say("hakios: mediaserverd: %s not ready yet (%s): silence on host clock until microphone appears\n",
		    MIC_DEVICE, audio_mic_lazy ? "vayu_cam_mic_lazy=1" : "vayu_cam_audio_silence=1");
	}
	feed.node = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("retain"));
	if (iris_fix && feed.format != NULL) {
		/* f38 iris_fix: natively propagate 48 kHz 16-bit mono BWAudioFormat to BWIrisStagingNode */
		id out = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("output"));
		Class fmt_cls = objc_getClass("BWAudioFormat");
		SEL fmt_sel = sel_registerName("formatWithAudioFormatDescription:");
		if (out != nil && fmt_cls != Nil &&
		    ((BOOL (*)(Class, SEL, SEL))objc_msgSend)(fmt_cls, sel_registerName("respondsToSelector:"), fmt_sel)) {
			id bw_fmt = ((id (*)(Class, SEL, CMAudioFormatDescriptionRef))objc_msgSend)(fmt_cls, fmt_sel, feed.format);
			if (bw_fmt != nil) {
				if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(out, sel_registerName("respondsToSelector:"),
				    sel_registerName("setFormat:"))) {
					((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName("setFormat:"), bw_fmt);
				}
				if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(out, sel_registerName("respondsToSelector:"),
				    sel_registerName("makeConfiguredFormatLive"))) {
					((void (*)(id, SEL))objc_msgSend)(out, sel_registerName("makeConfiguredFormatLive"));
					say("hakios: mediaserverd: iris_fix: BWAudioSourceNode liveFormat propagated (48kHz s16 mono)\n");
				}
			}
		}
	}
	feed.staged = feed.buffers = feed.silence = feed.skipped = feed.moved = 0;
	said_dry = false;
	feed.anchor_ns = audio_now_ns() - AUDIO_PRIME_MS * 1000000ull;
	feed.running = true;
	if (pthread_create(&feed.thread, NULL, audio_feed_thread, NULL) != 0) {
		feed.running = false;
		audio_feed_end();
		return false;
	}
	if (feed.device >= 0) {
		say("hakios: mediaserverd: the capture audio session has no sound (%s): the movie's is the kernel's "
		    "microphone, %d Hz, one channel, 21 ms a buffer, on the host clock\n", MIC_DEVICE, AUDIO_RATE);
	}
	return true;
}

/* ... and not from here on: the thread is joined before this returns, so no buffer is handed to a graph that is gone */
static void
audio_feed_end(void)
{
	if (feed.running) {
		feed.running = false;
		pthread_join(feed.thread, NULL);
	}
	{
		int old_fd = __atomic_exchange_n(&feed.device, -1, __ATOMIC_ACQ_REL);
		if (old_fd >= 0) {
			close(old_fd);
		}
	}
	if (feed.node != NULL) {
		((void (*)(id, SEL))objc_msgSend)(feed.node, sel_registerName("release"));
		feed.node = NULL;
	}
	free(feed.stage);
	free(feed.samples);
	feed.stage = feed.samples = NULL;
	feed.staged = feed.stage_max = 0;
	if (feed.buffers != 0) {
		say("hakios: mediaserverd: the movie's sound ends: %llu buffers, %llu samples of silence, %llu skipped, "
		    "%llu move(s) of the timeline\n", (unsigned long long)feed.buffers, (unsigned long long)feed.silence,
		    (unsigned long long)feed.skipped, (unsigned long long)feed.moved);
	}
	feed.buffers = feed.silence = feed.skipped = feed.moved = 0;
}

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = ((BOOL (*)(id, SEL, id *))original_audio_source_start)(self, selector, error);
	id made = error != NULL ? *error : NULL;
	long code = made != NULL ? ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code")) : 0;
	static bool said, said_start;

	if (!said_start) {
		said_start = true;
		if (started) {
			say("hakios: mediaserverd: the capture audio session's source started\n");
		} else if (made == NULL) {
			say("hakios: mediaserverd: the capture audio session's source did not start (no error)\n");
		} else {
			say("hakios: mediaserverd: the capture audio session's source did not start: '%c%c%c%c' (%ld)%s\n",
			    (int)((code >> 24) & 0xff), (int)((code >> 16) & 0xff), (int)((code >> 8) & 0xff), (int)(code & 0xff),
			    code, code == ERROR_NO_SUCH_THING ? " (swallowed)" : "");
		}
	}
	{
		id out = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
		if (out != NULL && out != audio_output) {
			id old_out = audio_output;
			audio_output = ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("retain"));
			if (old_out != NULL) {
				((void (*)(id, SEL))objc_msgSend)(old_out, sel_registerName("release"));
			}
		}
	}
	if (!started && made != NULL && code != ERROR_NO_SUCH_THING) {
		return started;
	}
	if (error != NULL) {
		*error = NULL;
	}
	if (!audio_wanted) {
		if (!said) {
			said = true;
			say("hakios: mediaserverd: there is no capture audio on this phone: the session's audio source gives nothing, "
			    "and the camera runs without it\n");
		}
		return true;
	}
	if (!audio_feed_begin(self) && !said) {
		said = true;
		say("hakios: mediaserverd: no %s: the movie has no sound\n", MIC_DEVICE);
	}
	return true;
}

static BOOL
audio_source_stop(id self, SEL selector, id *error)
{
	audio_feed_end();               /* (before the node's own stop: the graph may be gone once it returns) */
	if (audio_output != NULL) {
		id old_out = audio_output;
		audio_output = NULL;
		((void (*)(id, SEL))objc_msgSend)(old_out, sel_registerName("release"));
	}
	if (original_audio_source_stop != NULL) {
		return ((BOOL (*)(id, SEL, id *))original_audio_source_stop)(self, selector, error);
	}
	return YES;
}

/*
 * A photograph's quality prioritization, "speed" at the most. Asked for "balanced" (Camera.app's) or
 * "quality", the capture device takes a scene for a low-light one whenever a frame was exposed at
 * least as long as the sensor's still image stabilization threshold
 * (-[BWFigVideoCaptureDevice _isLowLightSceneUsingFrameStatisticsByPortType:]) -- a threshold from
 * the sensor's tuning in CameraSetup.plist, 0 for a sensor it has no tuning for, as ours -- and
 * then asks the stream for a bracket of four frames for SIS fusion (captureType 4, BWSISNode), which
 * this port has nothing to fuse with: the photograph never came. With "speed" it asks for one frame
 * (-_resolveStillImageCaptureTypeFromStatisticsByPortType:..., captureType 1), which the stream
 * gives (camera_device.c, StillImageCaptureNow).
 */
static IMP original_quality_prioritization;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = ((int (*)(id, SEL))original_quality_prioritization)(self, selector);
	static bool said;

	if (asked > 1 && !said) {
		said = true;
		say("hakios: mediaserverd: a photograph's quality prioritization %d taken as 1 (speed): one frame, no SIS bracket\n",
		    asked);
	}
	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction (BWGNRNode, between the still image coordinator and the photo
 * encoder) is a FigSampleBufferProcessor of the iPhone's, which is handed the picture and never
 * hands one back here: the photograph stopped there, with no error, and the request with it (the
 * shutter's second press asked for nothing more). The picture goes past it to the node's output as
 * it came, as with no noise reduction to do.
 */
static void
gnr_render(id self, SEL selector, void *sample_buffer, id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	static bool said;

	(void)selector, (void)input;
	if (!said) {
		said = true;
		say("hakios: mediaserverd: a photograph goes past the noise reduction, which has nothing to do it with here\n");
	}
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

static bool
is_node(id node, const char *name)
{
	return node != nil && strcmp(object_getClassName(node), name) == 0;
}

/*
 * How long a photograph's encoding took, from the picture handed to the photo encoder node to the one
 * it hands on (HEVC in software, see register_hevc_encoder below: the slowest step of a photograph).
 */
static void
time_photo_encoder(id output, CMSampleBufferRef sample_buffer)
{
	CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample_buffer);
	static uint64_t began;
	static mach_timebase_info_data_t timebase;
	id connection, input;

	if (image == NULL || CVPixelBufferGetWidth(image) < 2000) {
		return;                 /* not a photograph */
	}
	if (is_node(((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("node")), "BWPhotoEncoderNode")) {
		if (began != 0) {
			if (timebase.denom == 0) {
				mach_timebase_info(&timebase);
			}
			say("hakios: mediaserverd: a photograph of %zux%zu encoded in %.0f ms\n", CVPixelBufferGetWidth(image),
			    CVPixelBufferGetHeight(image), (double)(mach_absolute_time() - began) * timebase.numer / timebase.denom / 1e6);
		}
		began = 0;
		return;
	}
	connection = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("connection"));
	input = connection != nil ? ((id (*)(id, SEL))objc_msgSend)(connection, sel_registerName("input")) : nil;
	if (input != nil && is_node(((id (*)(id, SEL))objc_msgSend)(input, sel_registerName("node")), "BWPhotoEncoderNode")) {
		began = mach_absolute_time();
	}
}

/*
 * A node's output given no sample buffer at all, which no node takes: the session's audio source
 * (-[BWAudioSourceNode _generateSamples]), whose audio unit never started here (see audio_source_start
 * above), fills the silence by a timer with buffers it fails to make and emits them all the same --
 * NULL. Live Photo's staging node added that to an array (-[BWIrisStagingNode renderSampleBuffer:forInput:])
 * and mediaserverd died of the NSInvalidArgumentException, every half a minute with Live Photo on, the
 * preview black for a second each time. A NULL is not passed on.
 */
/*
 * BWMultiFilterThumbnailNode (CMCapture, iOS 16.5 20F66):
 * -[BWMultiFilterThumbnailNode prepareForCurrentConfigurationToBecomeLive] (0x1a1ef7248) ignores
 * failure of its helper that loads FigColorCubeMetalFilter; without a Metal GPU self->_filter is
 * nil, [nil filterDescriptor] returns NULL, and strb wzr, [x0, #8] at 0x1a1ef7370 kills
 * mediaserverd with SIGSEGV (far=0x8) right as Camera.app goes live (~0.5s after preview starts).
 * Call [super prepareForCurrentConfigurationToBecomeLive] directly (same as Apple's own error
 * branch at 0x1a1ef73bc), and guard renderSampleBuffer:forInput: when _filter is nil.
 */
static IMP original_thumbnail_render;

static void
thumbnail_prepare(id self, SEL selector)
{
	static bool said;
	struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };

	if (!said) {
		said = true;
		say("hakios: mediaserverd: BWMultiFilterThumbnailNode skipping Metal filter setup (no FigColorCubeMetalFilter)\n");
	}
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, selector);
}

static void
thumbnail_render(id self, SEL selector, CMSampleBufferRef sample_buffer, id input)
{
	Ivar iv = class_getInstanceVariable(object_getClass(self), "_filter");
	id filter = iv != NULL ? object_getIvar(self, iv) : nil;

	if (filter == nil) {
		return;
	}
	((void (*)(id, SEL, CMSampleBufferRef, id))original_thumbnail_render)(self, selector, sample_buffer, input);
}

static IMP original_emit_sample_buffer;

static IMP original_iris_staging_prepare;
static IMP original_movie_sink_prepare;
static IMP original_iris_enqueue;
static IMP original_iris_render;
static IMP original_iris_open_valve;
static IMP original_will_begin_capture;

/*
 * Live Photo: what the staging node decides on, read off the object by the ivars' own names (the
 * class's offsets, not the 0x188 of the 20F66 dump: the dump is a layout, the runtime has the one this
 * image was built with).
 *
 * -[BWIrisStagingNode enqueueIrisRequest:] (20F66, 0x1a2019590) refuses a request -- and the graph
 * swallows the refusal: the photograph is written, the movie is not, and there is no Live Photo --
 * with -16954 (0xFFFFBDC6) when
 *      irisRequest.settings.settingsID < self->_valveOpenerSettingsID
 * and with -16953 (0xFFFFBDC7) when
 *      !self->_valveOpen || self->_finishingAllEnqueuedRequests || self->_valveDraining .
 * _valveOpen is set by -[BWIrisStagingNode prepareForCurrentConfigurationToBecomeLive]; the number is
 * the settingsID of the request that opened it. (The ivars are the dump's: _valveOpen:B@0x188,
 * _finishingAllEnqueuedRequests:B@0x189, _valveDraining:B@0x18a, _emittedFirstAudio:B@0x18b,
 * _valveOpenerSettingsID:q@0x1a8, _emittedIrisRequestCount:i@0x1c0.)
 */
static bool
iris_byte(id self, const char *name, bool *out)
{
	Class cls;

	for (cls = object_getClass(self); cls != Nil; cls = class_getSuperclass(cls)) {
		Ivar iv = class_getInstanceVariable(cls, name);

		if (iv != NULL) {
			*out = *(const bool *)((const char *)self + ivar_getOffset(iv)) != 0;
			return true;
		}
	}
	return false;
}

static bool
iris_quad(id self, const char *name, int64_t *out)
{
	Class cls;

	for (cls = object_getClass(self); cls != Nil; cls = class_getSuperclass(cls)) {
		Ivar iv = class_getInstanceVariable(cls, name);

		if (iv != NULL) {
			*out = *(const int64_t *)((const char *)self + ivar_getOffset(iv));
			return true;
		}
	}
	return false;
}

static bool
iris_set_byte(id self, const char *name, bool val)
{
	for (Class cls = object_getClass(self); cls != Nil; cls = class_getSuperclass(cls)) {
		Ivar iv = class_getInstanceVariable(cls, name);
		if (iv != NULL) {
			*(bool *)((char *)self + ivar_getOffset(iv)) = val;
			return true;
		}
	}
	return false;
}

static bool
iris_set_quad(id self, const char *name, int64_t val)
{
	for (Class cls = object_getClass(self); cls != Nil; cls = class_getSuperclass(cls)) {
		Ivar iv = class_getInstanceVariable(cls, name);
		if (iv != NULL) {
			*(int64_t *)((char *)self + ivar_getOffset(iv)) = val;
			return true;
		}
	}
	return false;
}

static bool
iris_int(id self, const char *name, int *out)
{
	Class cls;

	for (cls = object_getClass(self); cls != Nil; cls = class_getSuperclass(cls)) {
		Ivar iv = class_getInstanceVariable(cls, name);
		if (iv != NULL) {
			*out = *(const int *)((const char *)self + ivar_getOffset(iv));
			return true;
		}
	}
	return false;
}

static void
iris_staging_state(const char *when, id self)
{
	bool valve = false, finishing = false, draining = false, audio = false;
	int64_t opener = -1;
	int emitted = -1;

	(void)iris_byte(self, "_valveOpen", &valve);
	(void)iris_byte(self, "_finishingAllEnqueuedRequests", &finishing);
	(void)iris_byte(self, "_valveDraining", &draining);
	(void)iris_byte(self, "_emittedFirstAudio", &audio);
	(void)iris_quad(self, "_valveOpenerSettingsID", &opener);
	(void)iris_int(self, "_emittedIrisRequestCount", &emitted);
	say("hakios: mediaserverd: staging node %s: valve %d, opener %lld, firstAudio %d, draining %d, finishing %d, irises %d\n",
	    when, valve ? 1 : 0, (long long)opener, audio ? 1 : 0, draining ? 1 : 0, finishing ? 1 : 0, emitted);
}

static BOOL
iris_supported(id self, SEL selector)
{
	static bool said;
	BOOL answer = ((BOOL (*)(id, SEL))original_iris_supported)(self, selector);

	if (!said) {
		said = true;
		say("hakios: mediaserverd: FigCaptureSourceVideoFormat isIrisSupported = %d\n", answer ? 1 : 0);
	}
	return answer;
}

static bool iris_harden_f39;
static struct vayu_iris_pair_state iris_pair_f39;

static struct {
	CMTime   first, last;
	unsigned pictures, sounds;
	double   worst_ms;
} staging_tally;

static void
iris_staging_prepare(id self, SEL selector)
{
	static bool said_iris;

	if (!said_iris) {
		said_iris = true;
		say("hakios: mediaserverd: Live Photo graph active (%s)\n", object_getClassName(self));
	}
	if (original_iris_staging_prepare != NULL) {
		((void (*)(id, SEL))original_iris_staging_prepare)(self, selector);
	}
	iris_staging_state("is live", self);
}

/* -[BWIrisStagingNode enqueueIrisRequest:]: what it answered, and the state it answered it in */
static int
iris_enqueue(id self, SEL selector, id request)
{
	int result = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);
	static unsigned said;
	bool valve = false, finishing = false, draining = false, audio = false;
	int64_t opener = -1, settings = -1;
	id settings_object;

	settings_object = request != NULL ? ((id (*)(id, SEL))objc_msgSend)(request, sel_registerName("settings")) : nil;
	if (settings_object != nil) {
		settings = ((int64_t (*)(id, SEL))objc_msgSend)(settings_object, sel_registerName("settingsID"));
	}
	/* f38 iris_fix: native BWIrisStagingNode valve/opener recovery state machine */
	for (int attempt = 0; iris_fix && result != 0 && attempt < 2; attempt++) {
		struct iris_staging_snapshot snap;
		enum iris_enqueue_action act;
		memset(&snap, 0, sizeof(snap));
		(void)iris_byte(self, "_valveOpen", &snap.valve_open);
		(void)iris_byte(self, "_finishingAllEnqueuedRequests", &snap.finishing);
		(void)iris_byte(self, "_valveDraining", &snap.draining);
		(void)iris_byte(self, "_emittedFirstAudio", &snap.emitted_first_audio);
		(void)iris_quad(self, "_valveOpenerSettingsID", &snap.opener_id);
		act = iris_fix_enqueue_decision(&snap, settings, result, attempt);
		if (act == IRIS_ACT_OPEN_VALVE_AND_RETRY) {
			int orc = original_iris_open_valve != NULL ?
			    ((int (*)(id, SEL, id))original_iris_open_valve)(self, sel_registerName("openValveWithIrisRequest:"), request) : -1;
			say("hakios: mediaserverd: iris_fix: valve was shut for sid=%lld -> openValve rc=%d, retrying enqueue\n",
			    (long long)settings, orc);
			result = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);
		} else if (act == IRIS_ACT_CLEAR_DRAIN_AND_RETRY) {
			if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"),
			    sel_registerName("closeValve"))) {
				((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("closeValve"));
			}
			(void)iris_set_byte(self, "_valveDraining", false);
			int orc = original_iris_open_valve != NULL ?
			    ((int (*)(id, SEL, id))original_iris_open_valve)(self, sel_registerName("openValveWithIrisRequest:"), request) : -1;
			say("hakios: mediaserverd: iris_fix: cleared stuck drain for sid=%lld -> openValve rc=%d, retrying enqueue\n",
			    (long long)settings, orc);
			result = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);
		} else if (act == IRIS_ACT_SYNC_OPENER_AND_RETRY) {
			(void)iris_set_quad(self, "_valveOpenerSettingsID", settings);
			say("hakios: mediaserverd: iris_fix: synced stale opener %lld -> %lld, retrying enqueue\n",
			    (long long)snap.opener_id, (long long)settings);
			result = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);
		} else {
			break;
		}
	}
	if (result == 0 && said >= 8) {
		return result;
	}
	said++;
	(void)iris_byte(self, "_valveOpen", &valve);
	(void)iris_byte(self, "_finishingAllEnqueuedRequests", &finishing);
	(void)iris_byte(self, "_valveDraining", &draining);
	(void)iris_byte(self, "_emittedFirstAudio", &audio);
	(void)iris_quad(self, "_valveOpenerSettingsID", &opener);
	if (result != 0 && iris_harden_f39 && request != nil) {
		enum vayu_iris_enqueue_recovery act = vayu_iris_eval_enqueue(
		    valve, finishing, draining, opener, settings, result, 0);
		if (act == VAYU_IRIS_ENQ_REOPEN_VALVE && original_iris_open_valve != NULL) {
			(void)((int (*)(id, SEL, id))original_iris_open_valve)(self, sel_registerName("openValveWithIrisRequest:"), request);
			result = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);
			say("hakios: mediaserverd: f39 Iris reopen-valve retry sid=%lld -> rc=%d\n", (long long)settings, result);
		} else if (act == VAYU_IRIS_ENQ_SYNC_OPENER_ID) {
			Class c;
			for (c = object_getClass(self); c != Nil; c = class_getSuperclass(c)) {
				Ivar iv = class_getInstanceVariable(c, "_valveOpenerSettingsID");
				if (iv != NULL) {
					*(int64_t *)((char *)self + ivar_getOffset(iv)) = settings;
					break;
				}
			}
			result = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);
			say("hakios: mediaserverd: f39 Iris sync-opener retry sid=%lld -> rc=%d\n", (long long)settings, result);
		}
	}
	if (result == 0) {
		say("hakios: mediaserverd: Iris request %lld taken (opener %lld, valve %d, audio begun %d)\n",
		    (long long)settings, (long long)opener, valve, audio);
	} else {
		say("hakios: mediaserverd: Iris request %lld REFUSED: %d (%s) -- valve %d, finishing %d, draining %d, "
		    "opener %lld\n", (long long)settings, result,
		    result == -16954 ? "settingsID before the valve opener's" : result == -16953 ?
		    "the valve is shut, draining, or finishing" : "not one of the two of the dump", valve, finishing,
		    draining, (long long)opener);
	}
	return result;
}

/* Read-only trace: -[BWIrisStagingNode openValveWithIrisRequest:] */
static int
iris_open_valve(id self, SEL selector, id request)
{
	int result = ((int (*)(id, SEL, id))original_iris_open_valve)(self, selector, request);
	bool valve = false;
	int64_t opener = -1, sid = -1;
	id settings_object = request != nil ? ((id (*)(id, SEL))objc_msgSend)(request, sel_registerName("settings")) : nil;
	if (settings_object != nil) {
		sid = ((int64_t (*)(id, SEL))objc_msgSend)(settings_object, sel_registerName("settingsID"));
	}
	(void)iris_byte(self, "_valveOpen", &valve);
	(void)iris_quad(self, "_valveOpenerSettingsID", &opener);
	say("hakios: mediaserverd: TRACE openValveWithIrisRequest: sid=%lld result=%d valve=%d opener=%lld\n",
	    (long long)sid, result, valve ? 1 : 0, (long long)opener);
	return result;
}

/* Read-only trace: -[BWFigCaptureSession stillImageCoordinator:willBeginCaptureForSettings:] */
static void
still_will_begin_capture(id self, SEL selector, id coordinator, id resolvedSettings)
{
	static unsigned said;
	if (said < 16) {
		said++;
		id req = nil;
		int movieMode = -1;
		int64_t sid = -1;
		const char *rcls = resolvedSettings != nil ? object_getClassName(resolvedSettings) : "nil";
		const char *qcls = "nil";
		if (resolvedSettings != nil) {
			if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(resolvedSettings, sel_registerName("respondsToSelector:"),
			    sel_registerName("requestedSettings"))) {
				req = ((id (*)(id, SEL))objc_msgSend)(resolvedSettings, sel_registerName("requestedSettings"));
			}
			if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(resolvedSettings, sel_registerName("respondsToSelector:"),
			    sel_registerName("settingsID"))) {
				sid = ((int64_t (*)(id, SEL))objc_msgSend)(resolvedSettings, sel_registerName("settingsID"));
			}
		}
		if (req != nil) {
			qcls = object_getClassName(req);
			if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(req, sel_registerName("respondsToSelector:"),
			    sel_registerName("movieMode"))) {
				movieMode = ((int (*)(id, SEL))objc_msgSend)(req, sel_registerName("movieMode"));
			}
		}
		say("hakios: mediaserverd: TRACE willBeginCaptureForSettings: sid=%lld resolved=%s req=%s movieMode=%d\n",
		    (long long)sid, rcls, qcls, movieMode);
	}
	if (original_will_begin_capture != NULL) {
		((void (*)(id, SEL, id, id))original_will_begin_capture)(self, selector, coordinator, resolvedSettings);
	}
}

/*
 * -[BWIrisStagingNode renderSampleBuffer:forInput:]: what reaches the staging node, on which clock, and
 * with what on it -- the preview's frames, the still's, the sound's. The first few of each, then quiet.
 */
static void
iris_render(id self, SEL selector, CMSampleBufferRef sample_buffer, id input)
{
	static unsigned video_said, other_said;
	int media = input != NULL ? ((int (*)(id, SEL))objc_msgSend)(input, sel_registerName("mediaType")) : 0;
	CMTime pts = sample_buffer != NULL ? CMSampleBufferGetPresentationTimeStamp(sample_buffer) : kCMTimeInvalid;
	CVImageBufferRef image = sample_buffer != NULL ? CMSampleBufferGetImageBuffer(sample_buffer) : NULL;

	if (sample_buffer != NULL && CMTIME_IS_VALID(pts)) {
		uint64_t pts_ns = (uint64_t)(CMTimeGetSeconds(pts) > 0.0 ? CMTimeGetSeconds(pts) * 1e9 : 0.0);
		if (media == 1986618469 /* 'vide' */) {
			if (iris_harden_f39) {
				enum vayu_iris_pair_status pst = vayu_iris_pair_on_video(&iris_pair_f39, pts_ns);
				if (pst == VAYU_IRIS_PAIR_NEED_AUDIO_PRIME && iris_pair_f39.video_frames == VAYU_IRIS_AUDIO_STARVE_FRAMES) {
					say("hakios: mediaserverd: f39 Iris WARN: %u video frames with 0 audio buffers (starved)\n", iris_pair_f39.video_frames);
				} else if (pst == VAYU_IRIS_PAIR_CLOCK_MISMATCH) {
					say("hakios: mediaserverd: f39 Iris WARN: video/audio PTS clock mismatch (skew=%llu ms)\n",
					    (unsigned long long)(iris_pair_f39.max_av_skew_ns / 1000000ULL));
				}
			}
			if (staging_tally.pictures++ == 0) {
				staging_tally.first = pts;
			} else if (CMTIME_IS_VALID(staging_tally.last)) {
				double gap = CMTimeGetSeconds(CMTimeSubtract(pts, staging_tally.last)) * 1000.0;
				if (gap > staging_tally.worst_ms) staging_tally.worst_ms = gap;
			}
			staging_tally.last = pts;
			if (staging_tally.pictures % 60 == 0) {
				say("hakios: mediaserverd: staging: %u pic, %u snd, %.2f s, worst gap %.0f ms\n",
				    staging_tally.pictures, staging_tally.sounds,
				    CMTimeGetSeconds(CMTimeSubtract(staging_tally.last, staging_tally.first)),
				    staging_tally.worst_ms);
				staging_tally.worst_ms = 0;
			}
		} else {
			if (iris_harden_f39) {
				(void)vayu_iris_pair_on_audio(&iris_pair_f39, pts_ns);
			}
			staging_tally.sounds++;
		}
	}
	if (media == 1986618469 /* 'vide' */ && image != NULL) {
		if (video_said < 4) {
			CFDictionaryRef attach = CVBufferGetAttachments(image, kCVAttachmentMode_ShouldPropagate);
			CFStringRef keys[6];
			CFIndex count = attach != NULL ? CFDictionaryGetCount(attach) : 0;
			unsigned shown = 0;

			video_said++;
			if (count > 0 && count <= (CFIndex)(sizeof(keys) / sizeof(keys[0]))) {
				CFDictionaryGetKeysAndValues(attach, (const void **)keys, NULL);
				shown = (unsigned)count;
			}
			say("hakios: mediaserverd: staging <- a picture %zux%zu at %.4f s, %ld attachment(s) in %u:\n",
			    CVPixelBufferGetWidth(image), CVPixelBufferGetHeight(image),
			    CMTimeGetSeconds(pts), (long)count, shown);
			for (unsigned i = 0; i < shown; i++) {
				char name[120] = "?";

				CFStringGetCString(keys[i], name, sizeof(name), kCFStringEncodingUTF8);
				say("hakios: mediaserverd:     %s\n", name);
			}
		}
	} else if (other_said < 4) {
		other_said++;
		say("hakios: mediaserverd: staging <- %c%c%c%c at %.4f s, %ld sample(s)\n", (int)(media >> 24),
		    (int)((media >> 16) & 0xff), (int)((media >> 8) & 0xff), (int)(media & 0xff),
		    sample_buffer != NULL ? CMTimeGetSeconds(pts) : 0.0,
		    sample_buffer != NULL ? (long)CMSampleBufferGetNumSamples(sample_buffer) : 0L);
	}
	if (sample_buffer != NULL && original_iris_render != NULL) {
		((void (*)(id, SEL, CMSampleBufferRef, id))original_iris_render)(self, selector, sample_buffer, input);
	}
}

static void
movie_sink_prepare(id self, SEL selector)
{
	static bool said_movie;
	if (!said_movie) {
		said_movie = true;
		say("hakios: mediaserverd: QuickTime movie sink active (%s)\n", object_getClassName(self));
	}
	if (original_movie_sink_prepare != NULL) {
		((void (*)(id, SEL))original_movie_sink_prepare)(self, selector);
	}
}

static void
emit_sample_buffer(id self, SEL selector, CMSampleBufferRef sample_buffer)
{
	static bool said, said_real;

	if (sample_buffer == NULL) {
		if (!said) {
			said = true;
			say("hakios: mediaserverd: a node's output was given no sample buffer (the silent audio source's): not passed on\n");
		}
		return;
	}
	if (!audio_ours && audio_output != NULL && self == audio_output) {
		if (feed.running) {
			feed.real++;
			return;
		}
		if (!said_real) {
			said_real = true;
			say("hakios: mediaserverd: HAL audio unit sample arrived (%u samples); feed takes over when recording\n",
			    (unsigned)CMSampleBufferGetNumSamples(sample_buffer));
		}
	}
	time_photo_encoder(self, sample_buffer);
	((void (*)(id, SEL, CMSampleBufferRef))original_emit_sample_buffer)(self, selector, sample_buffer);
}

/*
 * The photograph's encoder. Camera.app asks for HEIC -- HEVC inside a HEIF file, which CMPhoto makes
 * through VideoToolbox -- and VideoToolbox here has no HEVC encoder but the iPhone's hardware ones
 * (com.apple.videotoolbox.videoencoder.hevc and .hevc.gva, behind its AVE): the photo encoder node
 * failed with kVTCouldNotFindVideoEncoderErr (-12908). Apple's software HEVC codec is in the system
 * all the same, VCPHEVC.videocodec, whose decoder VideoToolbox takes here for every HEIC picture (see
 * the top), and there is an encoder in it, HEVCVideoEncoder_CreateInstance, that iOS never registers:
 * the codec's VCPHEVCRegisterEncoder is an empty function. It is registered here, as the codec
 * registers its decoder (VTRegisterVideoDecoderWithInfo, not hardware accelerated).
 */
static void
register_hevc_encoder(void)
{
	if (iris_fix) {
		/* f38 iris_fix: set VCPHEVC multi-threading prefs BEFORE loading codec so 3s Live Photo .MOV encodes fast */
		CFPreferencesSetAppValue(CFSTR("threading"), CFSTR("auto"), CFSTR("com.apple.VideoProcessing"));
		CFPreferencesSetAppValue(CFSTR("max-threads"), CFSTR("6"), CFSTR("com.apple.VideoProcessing"));
		CFPreferencesAppSynchronize(CFSTR("com.apple.VideoProcessing"));
	}
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	int status;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: mediaserverd: no software HEVC encoder to register (%s)\n", codec == NULL ? "no VCPHEVC.videocodec" :
		    create == NULL ? "no HEVCVideoEncoder_CreateInstance" : "VideoToolbox without VTRegisterVideoEncoderWithInfo");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);

	status = register_encoder('hvc1', info, create);
	CFRelease(info);
	say("hakios: mediaserverd: the software HEVC encoder of VCPHEVC.videocodec registered for 'hvc1' (%d)\n", status);
}

static int photo_format = -1;
static IMP original_still_output_format, original_still_output_file_type;

static IMP original_movie_video_settings;

/* f38 iris_fix: rewrite 'avc1' -> 'hvc1' in Live Photo / movie recording settings (only VCPHEVC is registered) */
static id
movie_rec_video_settings(id self, SEL selector)
{
	id dict = original_movie_video_settings != NULL ?
	    ((id (*)(id, SEL))original_movie_video_settings)(self, selector) : nil;
	static bool said;
	if (!iris_fix || dict == nil || CFGetTypeID((CFTypeRef)dict) != CFDictionaryGetTypeID()) {
		return dict;
	}
	CFTypeRef codec = CFDictionaryGetValue((CFDictionaryRef)dict, CFSTR("AVVideoCodecKey"));
	if (codec != NULL && CFGetTypeID(codec) == CFStringGetTypeID()) {
		char cstr[32] = "";
		if (CFStringGetCString((CFStringRef)codec, cstr, sizeof(cstr), kCFStringEncodingUTF8) &&
		    iris_fix_should_rewrite_codec_str(cstr)) {
			CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)dict);
			if (copy != NULL) {
				CFDictionarySetValue(copy, CFSTR("AVVideoCodecKey"), CFSTR("hvc1"));
				if (!said) {
					said = true;
					say("hakios: mediaserverd: iris_fix: movie videoSettings codec avc1 -> hvc1 (VCPHEVC)\n");
				}
				return ((id (*)(id, SEL))objc_msgSend)((id)copy, sel_registerName("autorelease"));
			}
		}
	}
	return dict;
}

static int
still_output_format(id self, SEL selector)
{
	int fmt = original_still_output_format != NULL ?
	    ((int (*)(id, SEL))original_still_output_format)(self, selector) : 0;
	int movie_mode = 0, resolved;
	static int said;
	if (iris_fix && self != nil &&
	    ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"),
	    sel_registerName("movieMode"))) {
		movie_mode = ((int (*)(id, SEL))objc_msgSend)(self, sel_registerName("movieMode"));
	}
	resolved = iris_fix_still_format(fmt, photo_format, movie_mode, iris_fix);
	if (photo_format < 0) return fmt;
	if (__sync_bool_compare_and_swap(&said, 0, 1)) {
		say("hakios: mediaserverd: photo outputFormat %d -> %d (movieMode=%d, iris_fix=%d)\n",
		    fmt, resolved, movie_mode, iris_fix ? 1 : 0);
	}
	return resolved;
}

static id
still_output_file_type(id self, SEL selector)
{
	id type = original_still_output_file_type != NULL ?
	    ((id (*)(id, SEL))original_still_output_file_type)(self, selector) : nil;
	if (photo_format != 0) return type;
	return (id)CFSTR("public.jpeg");
}

struct method_spec {
	const char *selector, *types;
	IMP imp;
};

static Class
make_class(const char *name, const struct method_spec *methods, size_t count)
{
	Class cls = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	for (size_t i = 0; i < count; i++) {
		class_addMethod(cls, sel_registerName(methods[i].selector), methods[i].imp, methods[i].types);
	}
	objc_registerClassPair(cls);
	return cls;
}

static void
flashlight_classes(void)
{
	static const struct method_spec vendor[] = {
		{ "registerClientWithPID:clientDescription:clientPriority:canStealFromClientsWithSamePriority:"
		  "deviceSharingWithOtherClientsAllowed:deviceAvailabilityChangedHandler:", "i@:i@iBB@", (IMP)flashlight_register },
		{ "copyDeviceForClient:informClientWhenDeviceAvailableAgain:error:", "@@:iB^i", (IMP)flashlight_copy_device },
		{ "copyStreamForFlashlightWithPosition:deviceType:forDevice:", "@@:ii@", (IMP)flashlight_copy_stream },
		{ "takeBackDevice:forClient:informClientWhenDeviceAvailableAgain:", "v@:@iB", (IMP)flashlight_take_back },
		{ "activeDeviceEquals:", "B@:@", (IMP)flashlight_active_equals },
	}, stream[] = {
		{ "supportedProperties", "@@:", (IMP)flashlight_stream_properties },
		{ "setProperty:value:", "i@:@@", (IMP)flashlight_stream_set },
	};

	vendor_class = make_class("HakiosFlashlightVendor", vendor, sizeof(vendor) / sizeof(vendor[0]));
	device_class = make_class("HakiosFlashlightDevice", NULL, 0);
	stream_class = make_class("HakiosFlashlightStream", stream, sizeof(stream) / sizeof(stream[0]));
}

/*
 * The class methods replaced, each as soon as its class exists. `expected` is the unslid address
 * of the code in iOS 16.5 (20F66): a method that is not what it was is left alone. `original`, where
 * there is one, keeps what was there (the vendor's: given as it is wherever there is one, and where
 * there is none, ours only with the kernel's camera or flashlight).
 */
/* f42_02_fcs_source_info_hook + f43_01_media_flash */
static bool vayu_f42_fcs_fix;
static bool vayu_f43_cam_flash;
static IMP original_fcs_source_info_dicts;
static IMP original_avflashlight_has;

static BOOL
vayu_f43_avflashlight_has(id self, SEL selector)
{
	if (access("/dev/hakios-torch", F_OK) == 0) {
		return YES;
	}
	return original_avflashlight_has != NULL ?
	    ((BOOL (*)(id, SEL))original_avflashlight_has)(self, selector) : NO;
}

static void
vayu_f43_patch_fcs_flash_attrs(CFMutableDictionaryRef attrs)
{
	CFDictionarySetValue(attrs, CFSTR("FlashAvailable"), kCFBooleanTrue);
	CFDictionarySetValue(attrs, CFSTR("TorchAvailable"), kCFBooleanTrue);
	CFDictionarySetValue(attrs, CFSTR("HasFlash"), kCFBooleanTrue);
	CFDictionarySetValue(attrs, CFSTR("HasTorch"), kCFBooleanTrue);
}

static void
vayu_f42_patch_fcs_attrs(CFMutableDictionaryRef attrs)
{
	int dt = VAYU_F42_FCS_DEV_TYPE_DUAL_WIDE;
	int sw = VAYU_F42_SWITCHOVER_INT;
	int c_uw = VAYU_F42_FCS_DEV_TYPE_ULTRAWIDE;
	int c_w = VAYU_F42_FCS_DEV_TYPE_WIDE;
	CFNumberRef ndt = CFNumberCreate(NULL, kCFNumberIntType, &dt);
	CFNumberRef nsw = CFNumberCreate(NULL, kCFNumberIntType, &sw);
	CFNumberRef nuw = CFNumberCreate(NULL, kCFNumberIntType, &c_uw);
	CFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &c_w);
	if (ndt != NULL) {
		CFDictionarySetValue(attrs, CFSTR("DeviceType"), ndt);
		CFRelease(ndt);
	}
	if (nsw != NULL) {
		const void *sw_vals[1] = { nsw };
		CFArrayRef sw_arr = CFArrayCreate(NULL, sw_vals, 1, &kCFTypeArrayCallBacks);
		if (sw_arr != NULL) {
			CFDictionarySetValue(attrs, CFSTR("BravoSwitchOverVideoZoomFactors"), sw_arr);
			CFRelease(sw_arr);
		}
		CFRelease(nsw);
	}
	if (nuw != NULL && nw != NULL) {
		const void *c_vals[2] = { nuw, nw };
		CFArrayRef c_arr = CFArrayCreate(NULL, c_vals, 2, &kCFTypeArrayCallBacks);
		if (c_arr != NULL) {
			CFDictionarySetValue(attrs, CFSTR("SupportedConstituentDeviceTypes"), c_arr);
			CFDictionarySetValue(attrs, CFSTR("ConstituentDeviceTypes"), c_arr);
			CFRelease(c_arr);
		}
	}
	if (nuw != NULL) CFRelease(nuw);
	if (nw != NULL) CFRelease(nw);
	{ /* f46_09_fcs_disp_mult */
		double dm = VAYU_F46_DISPLAY_MULTIPLIER;
		CFNumberRef ndm = CFNumberCreate(NULL, kCFNumberDoubleType, &dm);
		if (ndm != NULL) {
			CFDictionarySetValue(attrs, CFSTR("DisplayVideoZoomFactorMultiplier"), ndm);
			CFRelease(ndm);
		}
	}
}

static id
vayu_f42_fcs_source_info_dicts(id self, SEL selector) /* f43_01_fcs_flash_body */
{
	static bool logged_once;
	id orig = original_fcs_source_info_dicts != NULL ?
	    ((id (*)(id, SEL))original_fcs_source_info_dicts)(self, selector) : nil;
	bool want_flash = vayu_f43_cam_flash && (access("/dev/hakios-torch", F_OK) == 0);
	if ((!vayu_f42_fcs_fix && !want_flash) || orig == nil || CFGetTypeID((CFTypeRef)orig) != CFArrayGetTypeID()) {
		return orig;
	}
	CFArrayRef arr = (CFArrayRef)orig;
	CFIndex cnt = CFArrayGetCount(arr);
	CFMutableArrayRef out = CFArrayCreateMutableCopy(NULL, cnt, arr);
	if (out == NULL) return orig;
	unsigned patched = 0, flash_patched = 0;

	for (CFIndex i = 0; i < cnt; i++) {
		CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
		if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
		CFDictionaryRef d = (CFDictionaryRef)item;
		CFTypeRef sub = CFDictionaryGetValue(d, CFSTR("Attributes"));
		CFDictionaryRef ad = (sub != NULL && CFGetTypeID(sub) == CFDictionaryGetTypeID()) ?
		    (CFDictionaryRef)sub : d;
		CFTypeRef uid_ref = CFDictionaryGetValue(d, CFSTR("UniqueID"));
		if (uid_ref == NULL) uid_ref = CFDictionaryGetValue(ad, CFSTR("UniqueID"));
		CFTypeRef dt_ref = CFDictionaryGetValue(ad, CFSTR("DeviceType"));
		if (dt_ref == NULL) dt_ref = CFDictionaryGetValue(d, CFSTR("DeviceType"));
		CFTypeRef pos_ref = CFDictionaryGetValue(ad, CFSTR("Position"));
		if (pos_ref == NULL) pos_ref = CFDictionaryGetValue(d, CFSTR("Position"));
		char ubuf[128] = "";
		int dt_val = -1, pos_val = 0;
		if (uid_ref != NULL && CFGetTypeID(uid_ref) == CFStringGetTypeID()) {
			(void)CFStringGetCString((CFStringRef)uid_ref, ubuf, sizeof(ubuf), kCFStringEncodingUTF8);
		}
		if (dt_ref != NULL && CFGetTypeID(dt_ref) == CFNumberGetTypeID()) {
			(void)CFNumberGetValue((CFNumberRef)dt_ref, kCFNumberIntType, &dt_val);
		}
		if (pos_ref != NULL && CFGetTypeID(pos_ref) == CFNumberGetTypeID()) {
			(void)CFNumberGetValue((CFNumberRef)pos_ref, kCFNumberIntType, &pos_val);
		}
		if (!logged_once && (ubuf[0] != '\0' || dt_val >= 0)) {
			say("hakios: mediaserverd: f43 sourceInfo[%ld]: uid=%s devType=%d pos=%d\n",
			    (long)i, ubuf[0] ? ubuf : "?", dt_val, pos_val);
		}
		bool do_dw = vayu_f42_fcs_fix && vayu_f42_is_dualwide_fcs_dict(ubuf, dt_val);
		bool do_fl = want_flash && vayu_f43_is_rear_fcs_source(ubuf, pos_val);
		if (do_dw || do_fl) {
			CFMutableDictionaryRef dm = CFDictionaryCreateMutableCopy(NULL, 0, d);
			if (dm != NULL) {
				if (ad != d) {
					CFMutableDictionaryRef am = CFDictionaryCreateMutableCopy(NULL, 0, ad);
					if (am != NULL) {
						if (do_dw) vayu_f42_patch_fcs_attrs(am);
						if (do_fl) vayu_f43_patch_fcs_flash_attrs(am);
						CFDictionarySetValue(dm, CFSTR("Attributes"), am);
						CFRelease(am);
					}
				} else {
					if (do_dw) vayu_f42_patch_fcs_attrs(dm);
					if (do_fl) vayu_f43_patch_fcs_flash_attrs(dm);
				}
				CFArraySetValueAtIndex(out, i, dm);
				CFRelease(dm);
				if (do_dw) patched++;
				if (do_fl) flash_patched++;
			}
		}
	}
	if (!logged_once) {
		logged_once = true;
		say("hakios: mediaserverd: f43 patched FigCaptureSourceBackings dualwide=%u flash=%u of %ld\n",
		    patched, flash_patched, (long)cnt);
	}
	if (patched == 0 && flash_patched == 0) {
		CFRelease(out);
		return orig;
	}
	return ((id (*)(id, SEL))objc_msgSend)((id)out, sel_registerName("autorelease"));
}

static float semantic_tone_bias(id self, SEL _cmd);
static float semantic_warmth_bias(id self, SEL _cmd);
static float semantic_mapped_tone_bias(id self, SEL _cmd);
static float semantic_mapped_warmth_bias(id self, SEL _cmd);

static struct replacement {
	const char *class_name, *selector;
	uintptr_t expected;             /* 0: the method's code is not pinned to this image (taken as it is, said so) */
	IMP replacement, *original;
	bool instance;                  /* an instance method, not a class method */
	bool capture;                   /* only with vayu_cam_rec_audio=1: the microphone's feed (see above) */
	bool done;
	/*
	 * A method the class inherits (an expected address of 0 says its code is not pinned) belongs to
	 * the superclass: method_setImplementation() would then rewrite it for every subclass of that
	 * superclass, which for a BWNode method is every node in the graph. `own' asks for the method to
	 * be in this class's own method list before it is touched. (The zero initializer keeps every
	 * entry above as it was.)
	 */
	bool own;
} replacements[] = {
	{ "BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", 0x1a2115c0cUL,
	  (IMP)prewarm_portrait_filter, NULL, false, false, false },
	{ "BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendor", 0x1a1ef0d04UL,
	  (IMP)shared_vendor, &original_shared_vendor, false, false, false },
	{ "BWAudioSourceNode", "start:", 0x1a1eefa18UL, (IMP)audio_source_start, &original_audio_source_start, true, false,
	  false },
	/*
	 * The node's stop, with the feed: the thread is joined there, before the graph that its buffers go to
	 * is gone. Its code is not pinned here (the selector alone is what is known of it); the method is taken
	 * as it is and said so. Only with vayu_cam_rec_audio=1: without it nothing of the node's is wrapped.
	 */
	{ "BWAudioSourceNode", "stop:", 0, (IMP)audio_source_stop, &original_audio_source_stop, true, true, false },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", 0x1a1e99ef8UL,
	  (IMP)video_stabilization_method, NULL, true, false, false },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationType", 0x1a20d8f48UL,
	  (IMP)video_stabilization_type, NULL, true, false, false },
	{ "FigCaptureStillImageSettings", "qualityPrioritization", 0x1a1f533dcUL,
	  (IMP)quality_prioritization, &original_quality_prioritization, true, false, false },
	{ "BWGNRNode", "renderSampleBuffer:forInput:", 0x1a1ec83b8UL, (IMP)gnr_render, NULL, true, false, false },
	{ "BWMultiFilterThumbnailNode", "prepareForCurrentConfigurationToBecomeLive", 0x1a1ef7248UL,
	  (IMP)thumbnail_prepare, NULL, true, false, false },
	{ "BWMultiFilterThumbnailNode", "renderSampleBuffer:forInput:", 0x1a203d680UL,
	  (IMP)thumbnail_render, &original_thumbnail_render, true, false, false },
	{ "BWNodeOutput", "emitSampleBuffer:", 0x1a1ea37e0UL, (IMP)emit_sample_buffer, &original_emit_sample_buffer, true, false,
	  false },
	{ "BWIrisStagingNode", "prepareForCurrentConfigurationToBecomeLive", 0, (IMP)iris_staging_prepare, &original_iris_staging_prepare, true, false, false },
	{ "BWQuickTimeMovieFileSinkNode", "prepareForCurrentConfigurationToBecomeLive", 0, (IMP)movie_sink_prepare, &original_movie_sink_prepare, true, false, false },
	/*
	 * The semantic style's four getters: the style the plist names (camera_style.c reads it) in place of
	 * Camera.app's, so the native pipeline grades with it. The addresses are 20F66's, and a method that
	 * is not what it was is left alone (see image_added()).
	 */
	{ "FigCaptureSemanticStyle", "toneBias", 0x1a20fa8c8UL, (IMP)semantic_tone_bias, NULL, true, false, false },
	{ "FigCaptureSemanticStyle", "warmthBias", 0x1a20fa8d0UL, (IMP)semantic_warmth_bias, NULL, true, false, false },
	{ "FigCaptureSemanticStyle", "mappedToneBias", 0x1a20fa8e0UL, (IMP)semantic_mapped_tone_bias, NULL, true, false,
	  false },
	{ "FigCaptureSemanticStyle", "mappedWarmthBias", 0x1a20fa8e8UL, (IMP)semantic_mapped_warmth_bias, NULL, true, false,
	  false },
	{ "BWIrisStagingNode", "enqueueIrisRequest:", 0x1a2019590UL, (IMP)iris_enqueue, &original_iris_enqueue, true,
	  true, false },
	{ "BWIrisStagingNode", "openValveWithIrisRequest:", 0, (IMP)iris_open_valve, &original_iris_open_valve, true,
	  false, false },
	{ "BWFigCaptureSession", "stillImageCoordinator:willBeginCaptureForSettings:", 0, (IMP)still_will_begin_capture,
	  &original_will_begin_capture, true, false, false },
	{ "BWIrisStagingNode", "renderSampleBuffer:forInput:", 0, (IMP)iris_render, &original_iris_render, true, true, false,
	  true },
	{ "FigCaptureSourceVideoFormat", "isIrisSupported", 0, (IMP)iris_supported, &original_iris_supported, true,
	  false, false, true },
	{ "FigCaptureStillImageSettings", "outputFormat", 0, (IMP)still_output_format, &original_still_output_format, true,
	  false, false, false },
	{ "FigCaptureStillImageSettings", "outputFileType", 0, (IMP)still_output_file_type, &original_still_output_file_type, true,
	  false, false, false },
	/* f42_02_fcs_repl + f43_01_avfl_repl */
	{ "FigCaptureSourceBackings", "sourceInfoDictionaries", 0, (IMP)vayu_f42_fcs_source_info_dicts,
	  &original_fcs_source_info_dicts, true, false, false, false },
	{ "AVFlashlight", "hasFlashlight", 0, (IMP)vayu_f43_avflashlight_has,
	  &original_avflashlight_has, false, false, false, false },
	{ "FigCaptureMovieFileRecordingSettings", "videoSettings", 0, (IMP)movie_rec_video_settings, &original_movie_video_settings, true,
	  false, false, false },
};

static bool
class_implements_itself(Class cls, const char *selector)
{
	unsigned count = 0, i;
	Method *list = class_copyMethodList(cls, &count);
	bool found = false;

	for (i = 0; list != NULL && i < count && !found; i++) {
		found = sel_isEqual(method_getName(list[i]), sel_registerName(selector));
	}
	free(list);
	return found;
}

/*
 * The Photographic Style Camera.app has chosen, as its values come back out of FigCaptureSemanticStyle
 * (CMCapture, iOS 16.5 20F66): _toneBias at +0x8, _mappedToneBias at +0xc, _warmthBias at +0x10,
 * _mappedWarmthBias at +0x14, _hash at +0x18 (its ivars, from +[FigCaptureSemanticStyle supportsSecureCoding]
 * and the four getters below). The style's numbers reach CMCapture through
 * -[FigCaptureStillImageSettings setSemanticStyle:], and the preview's through
 * +[FigCaptureSemanticStyleSet semanticStyleSetWithSemanticStyles:regions:] -- each region a
 * FigCaptureSemanticStyle and a CGRect, NSValue'd as "{CGRect={CGPoint=dd}{CGSize=dd}}" -- and what
 * the renderer and BWSemanticStyleColorCubeCache read are these getters. A value put here is therefore
 * the value the *native* semantic-style pipeline grades with: the Metal color cube, the regions, the
 * tone and warmth it maps to. There is no second renderer and no look-alike of Apple's.
 *
 * The plist names the style (0 to 8: camera_style.h's), and the two biases are that style's own
 * (style_bias_*): Camera.app's slider still moves the style it believes it has, unless the plist's
 * Hold is 1, where the style is ours and the slider must not shift it.
 */
static float
style_bias_tone(int preset)
{
	static const float tone[9] = { 0.00f, -0.55f, -0.15f, 0.10f, -0.30f, -0.45f, -0.20f, 0.05f, -0.70f };

	return preset < 0 || preset > 8 ? 0.0f : tone[preset];
}

static float
style_bias_warmth(int preset)
{
	static const float warmth[9] = { 0.00f, -0.05f, -0.10f, 0.55f, 0.00f, 0.20f, 0.15f, 0.35f, 0.00f };

	return preset < 0 || preset > 8 ? 0.0f : warmth[preset];
}

/* (a getter of the style's own, mapped the way the two are: the cube's nodes read the mapped ones) */
static float
semantic_tone_bias(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return style_bias_tone(isp_style_prefs_preset());
}

static float
semantic_warmth_bias(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return style_bias_warmth(isp_style_prefs_preset());
}

static float
semantic_mapped_tone_bias(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return style_bias_tone(isp_style_prefs_preset());
}

static float
semantic_mapped_warmth_bias(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return style_bias_warmth(isp_style_prefs_preset());
}

static void
image_added(__unused const struct mach_header *header, __unused intptr_t image_slide)
{
	for (size_t i = 0; i < sizeof(replacements) / sizeof(replacements[0]); i++) {
		struct replacement *r = &replacements[i];
		Class cls;
		Method method;
		IMP original;

		if (r->done || (cls = objc_getClass(r->class_name)) == NULL || (r->capture && !audio_wanted)) {
			continue;
		}
		r->done = true;
		method = r->instance ? class_getInstanceMethod(cls, sel_registerName(r->selector)) :
		    class_getClassMethod(cls, sel_registerName(r->selector));
		original = method ? method_getImplementation(method) : NULL;
		if (r->own && !class_implements_itself(cls, r->selector)) {
			say("hakios: mediaserverd: %c[%s %s] is inherited: left alone\n", r->instance ? '-' : '+',
			    r->class_name, r->selector);
			continue;
		}
		if (original == NULL || (r->expected != 0 && (uintptr_t)original != r->expected + slide)) {
			say("hakios: %c[%s %s]: found %#lx, expected %#lx; left alone\n", r->instance ? '-' : '+', r->class_name,
			    r->selector,
			    original ? (uintptr_t)original - slide : 0, r->expected);
			continue;
		}
		if (r->expected == 0) {
			say("hakios: mediaserverd: %c[%s %s] is at %#lx, not pinned here: taken as it is\n", r->instance ? '-' : '+',
			    r->class_name, r->selector, (uintptr_t)original - slide);
		}
		if (r->original != NULL) {
			*r->original = original;
		}
		method_setImplementation(method, r->replacement);
		say("hakios: mediaserverd: %c[%s %s] replaced\n", r->instance ? '-' : '+', r->class_name, r->selector);
	}
}

__attribute__((constructor))
static void
hakios_media_init(void)
{
	const char *name = getprogname();
	char arguments[VAYU_I16_BOOTARGS_MAX] = "";
	size_t length = 0, size = sizeof(arguments) - 1;

	if (name == NULL || strcmp(name, "mediaserverd") != 0) {
		return;
	}
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	install_crash_reporter();
	/* (the movie's sound, vayu_cam_rec_audio=1; the boot line is ~2.5 KB, so a 1 KB buffer would not do) */
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		bool f15v = strstr(arguments, "vayu_cam_f15=2") != NULL;
		bool f38 = strstr(arguments, "vayu_f38=1") != NULL;
		audio_capture = strstr(arguments, "vayu_cam_rec_audio=1") != NULL || (f15v && strstr(arguments, "vayu_cam_rec_audio=0") == NULL);
		audio_silence = strstr(arguments, "vayu_cam_audio_silence=1") != NULL || (f15v && strstr(arguments, "vayu_cam_audio_silence=0") == NULL);
		audio_mic_lazy = strstr(arguments, "vayu_cam_mic_lazy=1") != NULL || (f38 && strstr(arguments, "vayu_cam_mic_lazy=0") == NULL);
		iris_fix = iris_fix_parse_bootargs(arguments);
		audio_wanted = audio_capture || iris_fix || strstr(arguments, "vayu_cam_iris=1") != NULL ||
		    ((f15v || strstr(arguments, "vayu_cam_f15=1") != NULL) && strstr(arguments, "vayu_cam_iris=0") == NULL);
		if (iris_fix) {
			audio_silence = true;
			say("hakios: mediaserverd: Live Photo fixes active (vayu_cam_iris_fix=1)\n");
		}
		{ /* f42_02_media_bootargs + f43_01_media_bootargs */
			struct vayu_cam_05x_f42_cfg f42m;
			struct vayu_cam_f43_cfg f43m;
			vayu_cam_05x_f42_cfg_parse(arguments, &f42m);
			vayu_cam_f43_cfg_parse(arguments, &f43m);
			vayu_f42_fcs_fix = f42m.fcs_attr_fix;
			vayu_f43_cam_flash = f43m.cam_flash;
			if (vayu_f42_fcs_fix) {
				say("hakios: mediaserverd: f42 DualWide FigCaptureSource attributes active (BravoSwitchOver=@[@2], DeviceType=8)\n");
			}
			if (vayu_f43_cam_flash) {
				say("hakios: mediaserverd: f43 native PM8150L Flash/Torch attributes active (vayu_cam_flash=1)\n");
			}
		}
		if (strstr(arguments, "vayu_cam_photo_jpeg=1") != NULL) {
			photo_format = 0;
		}
		{
			const char *pf = strstr(arguments, "vayu_cam_photo_format=");
			if (pf != NULL) (void)sscanf(pf + strlen("vayu_cam_photo_format="), "%d", &photo_format);
		}
		{
			struct vayu_i16_replay_cfg f39_cfg;
			vayu_i16_replay_cfg_parse(arguments, &f39_cfg);
			iris_harden_f39 = f39_cfg.iris_harden != 0;
			vayu_iris_pair_init(&iris_pair_f39);
		}
	}
	torch = open("/dev/hakios-torch", O_WRONLY);
	camera = access("/dev/hakios-camera", F_OK) == 0;
	if (torch >= 0) {
		flashlight_classes();
		say("hakios: mediaserverd: the kernel has a flashlight (/dev/hakios-torch)\n");
	}
	if (camera) {
		say("hakios: mediaserverd: the kernel has a camera (/dev/hakios-camera)\n");
		register_hevc_encoder();
	}
	if (audio_capture) {
		bool mic_present = access(MIC_DEVICE, F_OK) == 0;
		say("hakios: mediaserverd: the movie's sound is the kernel's microphone (vayu_cam_rec_audio=1, %s)%s\n",
		    MIC_DEVICE, mic_present ? "" : (audio_mic_lazy ? ": waiting for kernel codec (lazy-open armed, vayu_cam_mic_lazy=1)" : ": NOT THERE"));
	}
	_dyld_register_func_for_add_image(image_added);         /* also called for every image already there */
}
