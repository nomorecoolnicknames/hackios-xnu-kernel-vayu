/*
 * The phone's cameras as iOS's capture stack wants them: a FigCaptureDevice with two FigCaptureStreams,
 * the wide camera as the back camera and the front one as the front camera, made for mediaserverd's
 * BWFigCaptureDeviceVendor in place of the device Apple's H10ISP.mediacapture makes of the iPhone's ISP
 * (part of libhakios.media.dylib; inject_media.c gives the vendor our device's create function when
 * the kernel has a camera: cam=5).
 *
 * cam_beauty=1 and cam_hdr=1 (both default 0: the pictures and the camera's behaviour are the ones they
 * were) turn on the two pipelines of camera_isp.c: the beauty one -- the skin-aware white balance, the
 * exposure that settles instead of breathing, the skin smoothing, the halo-free sharpening and the
 * colour denoise -- and the photographs' HDR, which takes cam_hdr_frames=3 (default) frames of the stills
 * mode and merges them. Both are boot arguments of their own: cam_tone=0, which turns the stills' look
 * off, leaves them where they are.
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H10ISP's are laid out in iOS 16.5:
 *   device  RequestStreams, RelinquishStreams (and a processing session and Pearl calibration, not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/hakios-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by. The kernel gives one sensor's frames
 * at a time: a stream that starts stops the other's frames and has the kernel change sensors.
 *
 * The formats the streams offer are named as the iPhone X's cameras' are in CMCapture's
 * D22/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: StillImageCaptureNow asks for one frame of the whole sensor on the StillImage output
 * (the time machine's TimeMachineSuspendNow/ResumeNow are taken and ignored). Focus, where there is
 * a lens motor (the wide camera's): by contrast, continuous, and on the window a tap gives (af_frame()).
 *
 * A movie (boot-arg vayu_cam_rec_fix=1, default 0: the frames' times as the kernel stamps them, as
 * before). The graph sets the stream's VideoRecordingInProgress while it writes one, and the property
 * is answered back as it was set: a read of a property the stream lists and does not answer is how a
 * session's transition fails, as PixelSize's and VideoOutputsColorInfo's notes say. The movie's
 * pictures are the same moving pictures the preview gets, and their presentation times are what its
 * sound is lined up against: the kernel stamps a frame when IFE's write master is done with it (the
 * end of its readout), a sample buffer's time is when the frame's light was caught, and the sound is
 * stamped where the microphone caught it, on the same clock. As it is, every moving picture is a
 * readout behind its sound, its stamp jitters by the kernel's 2 ms poll of the done bit, and a frame
 * the kernel dropped leaves the movie's sample durations uneven. With the argument the readout is
 * taken off each frame (its own lines, in the mode's line time) and the times are rebuilt on the
 * sensor's own period, which the header carries as frame_lines * line_ns: evenly spaced, monotonic,
 * on the sensor's clock, with a gap of whole periods where the kernel dropped a frame or restarted
 * its session (frame_time()). A photograph is not taken while one is recorded (photograph_wanted()):
 * its full-sensor mode ends the kernel's session and the movie with it.
 * The movie's focus (vayu_cam_rec_af=1, default 0: the search as it was). A recording is one long
 * take and the lens's search is in it: while the movie's frames are taken the lens moves in the fine
 * steps only (a 48-step pull shows as a jump on the recording), an automatic search waits for a
 * longer change of the scene, and one is asked for as the recording begins, before its first frames
 * -- a movie that opens out of focus has nothing to correct it, the photograph's settle frames do not
 * exist here. A tap sweeps as it always did.
 * The movie's light (vayu_cam_torch_sync=1, default 0: TorchLevel straight to the flashlight's node,
 * as before): the level alone keeps the LED lit for as long as nothing turns it off, and a movie's
 * light has to be up before its first frame, measured against the frames' own clock, and off when
 * they stop. With the argument the stream asks for it through the kernel's HAKIOS_TORCH_SYNC
 * (movie_light()): the level with a hold, asked for again every few frames, so that the kernel turns
 * the light off by itself when the asks stop, and says in its log how late the module came up after
 * the frame the light was for.
 * The photograph's frame: the kernel's step 6 has two modes per camera -- the usual one (1920x1080
 * rear, 1280x720 front) for the preview, and the full 4:3 one (4000x3000, 2592x1940) for a
 * photograph. A photograph asks the kernel for the full mode (HAKIOS_CAMERA_SENSOR with b = 1); the
 * kernel ends its session and brings the sensor up in that mode, and the frames' headers say which
 * mode they are (mode 1). The first frames of the mode are dropped (cam_still_settle=, 2: the
 * vendor block's exposure is a guess and AE has just been re-seeded for the new line time), the
 * next one is the photograph, and the stream asks for the usual mode again for the preview. The
 * preview is not served from the full mode (cam_still_preview=1 serves it too): a 12 Mpx picture
 * made thirty times a second costs more than the preview can pay. A kernel that refuses the mode
 * (EINVAL), answers the request with the usual mode, or fails the stills session, falls back: the
 * photograph is then made from the preview's frame, as it was before. cam_still_mode=0 turns the
 * whole handshake off.
 *
 * The switch itself: with cam_sync_switch=1 the stream asks the node through its ioctl
 * (HAKIOS_CAMERA_SWITCH: the kernel ends the running session, brings the camera asked for up and
 * comes back once its frames are there), so the next read is already that camera's header; without
 * the argument, and on a kernel without the ioctl, the base's SENSOR write only asks and the loop
 * waits for a header to see it. The kernel can also turn a camera's picture in the sensor itself
 * (vayu_cam_front_fix=1 with vayu_cam_front_orient=: SMIA's 0x0101) and says so in the frames'
 * reserved[0]: the half turn this file makes for the front camera is then left out, and the
 * sensor's turn costs the ISP nothing.
 * Everything asked of the device and the streams that is not answered here is said in mediaserverd's
 * log ("hakios: camera: ..."), once per property.
 */
#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include "vayu_i16_replay_cam_logic.h"
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "camera_isp.h"
#include "camera_hdrplus.h"
#include "camera_portrait.h"
#include "camera_isp_pro.h" /* f38_n02_isp_livephoto */
#include "camera_iris_fix.h"
#include "cam_05x_ui_logic.h" /* f41_02_camdev_hdr */
#include "cam_05x_f42_logic.h"
static bool vayu_dualwide_session; /* f42_02_fwd_dualwide */
 /* f42_02_camdev_hdr */
#include <sys/stat.h>
static const struct vayu_cam_05x_f42_cfg *vayu_f42_cfg_get(void);
struct stream;
static const struct vayu_cam_05x_f41_cfg *vayu_f41_cfg_get(void);
static struct stream *vayu_f41_route_still_stream(struct stream *s);
#include "hakios.torch.h"
#include "cam_flash_f43_logic.h" /* f43_01_camdev_hdr */
#include "vayu_cam_05x_f46_logic.h" /* f46_09_camdev_hdr */
#include "vayu_i16_f47_05_logic.h" /* F47_05_I16_NFCD_CAM */

extern void hakios_crumb(const char *what) __attribute__((weak));
static inline void
crumb(const char *what)
{
	if (hakios_crumb != NULL) {
		hakios_crumb(what);
	}
}

static bool colour_attachments = true;          /* cam_color_att=0: omit YCbCr/Primaries/Transfer attachments */

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

void
hakios_camera_say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n = snprintf(line, sizeof(line), "hakios: camera: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
}
#define say hakios_camera_say

/* ---- CoreMedia's derived objects, as iOS 16.5 lays them out ---------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;

struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
struct device_class {
	uint64_t        version;                /* 3 */
	void *          processing_session_create;
	OSStatus        (*request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (*relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void *          pearl_calibration;
};
struct stream_class {
	uint64_t        version;                /* 2 */
	OSStatus        (*start)(CMBaseObjectRef);
	OSStatus        (*stop)(CMBaseObjectRef);
	OSStatus        (*add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const void *    derived;
};

#define ERR_PARAM               (-12780)
#define ERR_NOT_AVAILABLE       (-12783)
#define ERR_UNSUPPORTED         (-12782)

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*device_class_id)(void);
static CMBaseClassID (*stream_class_id)(void);
static CMBaseClassID (*sync_group_class_id)(void);
static CFStringRef port_back;           /* kFigCapturePortType_BackFacingCamera */
static CFStringRef port_front;          /* kFigCapturePortType_FrontFacingCamera */
static CFStringRef port_uw;             /* kFigCapturePortType_BackFacingSuperWideCamera (iOS 13+; optional) */

/*
 * The ultrawide, as a third stream of this device, only when the kernel carries it (vayu_cam_uw=1:
 * sensor 3, the OV8856 on CSIPHY0) and the run asks for the third stream (cam_uw_dev=1): one
 * experiment, one variable -- a run without cam_uw_dev is the same kernel with the two cameras it
 * had. The port type is iOS 13's super-wide one; if the CMCapture of this image has no such symbol
 * the stream is not made and the device stays exactly the two-camera one it was.
 */
#define CAMERA_MAX      3

static bool
uw_from_boot_args(bool *kernel, bool *dev)
{
	char arguments[4096];         /* the boot line is ~2.5 KB: a 1 KB buffer makes sysctl fail */
	size_t size = sizeof(arguments);

	*kernel = *dev = false;
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return false;
	}
	*kernel = strstr(arguments, "vayu_cam_uw=1") != NULL || strstr(arguments, "vayu_cam_05x=1") != NULL;
	*dev = strstr(arguments, "cam_uw_dev=1") != NULL || strstr(arguments, "vayu_cam_05x=1") != NULL;
	return *kernel && *dev;
}

/*
 * A boot-arg's presence, for this file's own opt-ins (the same sysctl the ultrawide's switch reads).
 * The kernel's image orientation needs none of it: the frames' reserved[0] says what the sensor did.
 */
static bool
boot_arg(const char *want)
{
	char arguments[4096];
	size_t size = sizeof(arguments);

	return sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, want) != NULL;
}

static bool
cam_fast_open_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		char arguments[4096];
		size_t size = sizeof(arguments) - 1;
		memset(arguments, 0, sizeof(arguments));
		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
			bool f38 = strstr(arguments, "vayu_f38=1") != NULL;
			bool on = strstr(arguments, "vayu_cam_fast_open=1") != NULL ||
			    (f38 && strstr(arguments, "vayu_cam_fast_open=0") == NULL);
			cached = on ? 1 : 0;
		} else {
			cached = 0;
		}
	}
	return cached != 0;
}

/*
 * The frames' metadata: what H10ISP's stream attaches to every frame (a dictionary under
 * kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, through the stream's
 * AddAttachmentsToSampleBuffer when the graph defers it), and what the capture device keeps its frame
 * statistics of. -[BWFrameStatisticsByPortType updateWithFrameMetadata:updateFocusDistance:] counts
 * a frame only for a buffer that has it, and -[BWFigVideoCaptureDevice
 * _stillImageCaptureInProgressSubstateForFrameStatisticsByPortType:...] puts a standard photograph
 * off until more than four frames have been counted (then only while AFStatus is 2, a coarse focus
 * scan): without it the shutter's capture was put off on every frame (the retry in
 * _updateStateUsingVideoSampleBuffer:fromCaptureStream:), for ever, and StillImageCaptureNow never
 * came. The dictionary goes on the pixel buffer too, and mutable, as the ISP's does: FigImageControl_Focus
 * (the device's camera controls, on every frame once the sample buffer has metadata) reads it from
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): mediaserverd
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor",
};
static CFStringRef md_key[MD_KEYS];
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */

static bool
find_functions(void)
{
	CFStringRef *port;

	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
	sync_group_class_id = dlsym(RTLD_DEFAULT, "FigCaptureSynchronizedStreamsGroupGetClassID");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingCamera");
	port_back = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_FrontFacingCamera");
	port_front = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingSuperWideCamera");
	port_uw = port != NULL ? *port : NULL;
	if (port_uw == NULL) {
		say("kFigCapturePortType_BackFacingSuperWideCamera is not there: no ultrawide camera");
	}
	port = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_attachment = port != NULL ? *port : NULL;
	for (int i = 0; i < MD_KEYS; i++) {
		port = dlsym(RTLD_DEFAULT, md_names[i]);
		md_key[i] = port != NULL ? *port : NULL;
		if (md_key[i] == NULL) {
			say("%s is not there: the frames' metadata go without it", md_names[i]);
		}
	}
	if (md_attachment == NULL || md_key[MD_PORT] == NULL) {
		say("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary or the port's key is not there: frames without "
		    "metadata, and the shutter will wait for ever");
		md_attachment = NULL;
	}
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL ||
	    port_front == NULL) {
		say("CoreMedia's or CMCapture's functions are not there: no camera");
		return false;
	}
	return true;
}

/* the sensors' names as the tree has them (the tuning files' names, tools/camtuning.py; load_tuning() picks) */
static const char *const hakios_sensor_names[] = { "ov02b10", "s5khm2sd", "ov16a1q", "s5k4h7" };
/*
 * The ultrawide's name is here so that fw/camera-ov8856.isp is looked for at all: with the NULL it had,
 * load_tuning() answered "no tuning file known for sensor 3" and the OV8856 kept -- for every frame of
 * every run -- the identity colour matrix and no lens shading of isp_init(), which is what makes its
 * pictures flat, over-saturated and dark in the corners while the front camera's are not. Nothing else
 * changes: with no fw/camera-ov8856.isp in the image isp_load_tuning() fails and load_tuning() puts the
 * identity matrix and no lens shading in, exactly as before, and says so.
 */
static const char *const vayu_sensor_names[] = { NULL, "imx582", "s5k3t2", "ov8856" };
static const char *const *sensor_names = hakios_sensor_names;

/* ---- what is asked and not answered: said once per name ------------------------------------------- */

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say_value(const char *what, CFStringRef key, CFTypeRef value)
{
	char name[160] = "?", text[300] = "";

	CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);

		if (!CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8)) {
			CFTypeID tid = CFGetTypeID(value);

			if (tid == CFArrayGetTypeID()) {
				snprintf(text, sizeof(text), "an array of %ld", (long)CFArrayGetCount(value));
			} else if (tid == CFDictionaryGetTypeID()) {
				snprintf(text, sizeof(text), "a dictionary of %ld", (long)CFDictionaryGetCount(value));
			} else {
				snprintf(text, sizeof(text), "too long to say");
			}
		}
		CFRelease(d);
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	say("%s %s%s%s", what, name, value ? " = " : "", text);
}

static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	bool first = !CFSetContainsValue(said_names, tag);

	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (first) {
		say_value(what, key, value);
	}
}

/* ---- numbers and dictionaries ---------------------------------------------------------------------- */

static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	CFDictionarySetValue(d, k, value);
	CFRelease(k);
	CFRelease(value);
}

static CFDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[128];

	return CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

/* ---- what the device and the stream say they have ---------------------------------------------------- */

/*
 * The capture stack asks only for the properties an object lists in its "SupportedPropertiesDictionary"
 * ({ name: { PropertyType, ReadWriteStatus } }). Listed here: what is answered, and what is taken
 * (and, for now, mostly not acted on) without failing the graph that sets it.
 */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	{ "PortType", "String", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	{ "HighCurrentTorchEnabled", "Boolean", "ReadWrite" }, { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "Number", "ReadWrite" },
	{ "FlashAvailable", "Boolean", "ReadOnly" }, { "TorchAvailable", "Boolean", "ReadOnly" }, /* f43_01_flash_props */
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	/* focus (the wide camera's lens motor; see af_frame()) */
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "PeakTrackingFocusNow", "Collection", "WriteOnly" },
	{ "LockAFNow", "Boolean", "WriteOnly" }, { "ManualFocusNow", "Collection", "WriteOnly" },
	{ "AFWindowParams", "Collection", "ReadWrite" }, { "AutoFocusMode", "Number", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
};

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

/* ---- the formats ----------------------------------------------------------------------------------- */

#define PF_420F         0x34323066      /* '420f' */
#define PF_420V         0x34323076      /* '420v' */
#define PF_BGRA         0x42475241      /* 'BGRA' */

static CFDictionaryRef
output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)new_dict();
	CFNumberRef pf[3] = { number_i(PF_420F), number_i(PF_420V), number_i(PF_BGRA) };
	CFArrayRef pfs = CFArrayCreate(NULL, (const void **)pf, 3, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 3; i++) {
		CFRelease(pf[i]);
	}
	put(o, "SupportedPixelFormats", pfs);
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

/* ---- Live Photo (Iris) capability support (vayu_cam_iris=1) ------------------------------------------ */
#define IRIS_KEYS 8
struct iris_key {
	char *name;
	CFTypeRef value;
};
static struct iris_key iris_fmt[IRIS_KEYS], iris_props[IRIS_KEYS];
static size_t iris_fmt_n, iris_props_n;
static bool iris_capable, props_log, iris_booted, iris_novis, iris_fix;

static const char *
iris_boot_text(const char *arguments, const char *prefix)
{
	const char *at = strstr(arguments, prefix);
	return at != NULL ? at + strlen(prefix) : NULL;
}

static CFTypeRef
iris_parse_val(const char *text, size_t length)
{
	char buf[32];
	if (length == 0 || length >= sizeof(buf)) return NULL;
	memcpy(buf, text, length);
	buf[length] = 0;
	if (length == 1 && (buf[0] == '0' || buf[0] == '1')) {
		return CFRetain(buf[0] == '1' ? kCFBooleanTrue : kCFBooleanFalse);
	}
	return number_f(strtod(buf, NULL));
}

static void
iris_parse_list(struct iris_key *list, size_t *count, const char *text)
{
	while (text != NULL && *text != 0 && *text != ' ' && *count < IRIS_KEYS) {
		const char *end = strchr(text, ','), *eq;
		const char *sp = strchr(text, ' ');
		if (sp != NULL && (end == NULL || sp < end)) end = sp;
		size_t len = end != NULL ? (size_t)(end - text) : strlen(text);
		eq = memchr(text, '=', len);
		if (eq != NULL && eq != text) {
			CFTypeRef v = iris_parse_val(eq + 1, len - (size_t)(eq + 1 - text));
			if (v != NULL) {
				list[*count].name = strndup(text, (size_t)(eq - text));
				list[*count].value = v;
				(*count)++;
			}
		}
		if (end == NULL || *end == ' ') break;
		text = end + 1;
	}
}

static void
iris_boot(void)
{
	char arguments[4096];
	size_t size = sizeof(arguments) - 1;
	if (iris_booted) return;
	iris_booted = true;
	memset(arguments, 0, sizeof(arguments));
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) return;
	if (size >= sizeof(arguments)) size = sizeof(arguments) - 1;
	arguments[size] = 0;
	{
		const char *iv = iris_boot_text(arguments, "vayu_cam_iris=");
		const char *f15 = iris_boot_text(arguments, "vayu_cam_f15=");
		const char *nv = iris_boot_text(arguments, "vayu_cam_iris_novis=");
		iris_capable = (iv != NULL) ? (strtol(iv, NULL, 10) != 0) :
		    (f15 != NULL && strtol(f15, NULL, 10) > 0);
		iris_fix = iris_fix_parse_bootargs(arguments);
		/* f38 iris_fix: VIS is forced off in inject_media.c, so advertise non-VIS Iris cleanly */
		iris_novis = (nv != NULL) ? (strtol(nv, NULL, 10) != 0) : iris_fix;
	}
	props_log = iris_boot_text(arguments, "vayu_cam_props=") != NULL &&
	    iris_boot_text(arguments, "vayu_cam_props=")[0] == '1';
	if (!iris_capable) return;
	iris_parse_list(iris_fmt, &iris_fmt_n, iris_boot_text(arguments, "vayu_cam_iris_fmt="));
	iris_parse_list(iris_props, &iris_props_n, iris_boot_text(arguments, "vayu_cam_iris_props="));
	say("Live Photo (vayu_cam_iris=1): IrisSupported=true, IrisVIS=%s, iris_fix=%d + %zu extra fmt, %zu extra props",
	    iris_novis ? "false" : "true", iris_fix ? 1 : 0, iris_fmt_n, iris_props_n);
}

static CFTypeRef
iris_prop_value(CFStringRef key)
{
	for (size_t i = 0; i < iris_props_n; i++) {
		if (key_is(key, iris_props[i].name)) return iris_props[i].value;
	}
	return NULL;
}

static uint64_t now_ms(void);

/*
 * The iris keys given on the command line (vayu_cam_iris_props=), in a SupportedPropertiesDictionary:
 * the stream's and the device's both list them. Nothing in the 20F66 dump says which of the two the
 * capture graph asks an iris capability of, and a key that neither lists is a key the graph never
 * reads; both answering the same table costs nothing and closes the half of the question that was
 * open. (A video format's own keys are added in format(), below.)
 */
static void
iris_add_supported(CFMutableDictionaryRef supported)
{
	for (size_t i = 0; i < iris_props_n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL,
		    CFGetTypeID(iris_props[i].value) == CFBooleanGetTypeID() ? "Boolean" : "Number",
		    kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, "ReadOnly", kCFStringEncodingUTF8));
		put(supported, iris_props[i].name, one);
	}
}

/*
 * Every key whose name is about Live Photo, said with what was answered for it, whether the graph's
 * property log is on (vayu_cam_props=1) or not. Which of the iris capability's names iOS 16.5
 * actually reads is the one thing the dump does not say; this is what says it, on the next boot.
 */
static void
iris_key_note(const char *who, CFStringRef key, CFTypeRef value)
{
	char name[128];
	static const char *const about[] = { "Iris", "Live", "Movie", "Staging" };

	if (!iris_capable || !CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8)) {
		return;
	}
	for (size_t i = 0; i < sizeof(about) / sizeof(about[0]); i++) {
		if (strstr(name, about[i]) != NULL) {
			say_value(who, key, value);
			return;
		}
	}
}

static CFDictionaryRef
format(int sensor_width, int sensor_height, int max_fps, bool binned, double fov)
{
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;

	{
		CFMutableDictionaryRef ext = (CFMutableDictionaryRef)new_dict();

		CFDictionarySetValue(ext, kCMFormatDescriptionExtension_FullRangeVideo, kCFBooleanTrue);
		CFDictionarySetValue(ext, kCMFormatDescriptionExtension_ColorPrimaries,
		    kCMFormatDescriptionColorPrimaries_ITU_R_709_2);
		CFDictionarySetValue(ext, kCMFormatDescriptionExtension_TransferFunction,
		    kCMFormatDescriptionTransferFunction_sRGB);
		CFDictionarySetValue(ext, kCMFormatDescriptionExtension_YCbCrMatrix,
		    kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4);
		CMVideoFormatDescriptionCreate(NULL, PF_420F, sensor_width, sensor_height, ext, &fd);
		CFRelease(ext);
	}
	if (fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoMaxFrameRate", number_f(max_fps));
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(sensor_width));
	put(f, "VideoMaxHeight", number_i(sensor_height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(sensor_width));
	put(f, "SensorHeight", number_i(sensor_height));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));

	/*
	 * The sensor crop geometry the capture-graph builder reads off this format to resolve non-zero
	 * output dimensions (confirmed by a hook: -[FigCaptureSourceVideoFormat sensorCropDimensions] /
	 * postGDCCropDimensions] return these). Everything spans the full sensor: no GDC crop.
	 */
	put(f, "SensorCropWidth", number_i(sensor_width));
	put(f, "SensorCropHeight", number_i(sensor_height));
	put(f, "PreGDCSensorCropWidth", number_i(sensor_width));
	put(f, "PreGDCSensorCropHeight", number_i(sensor_height));
	put(f, "PostGDCCropWidth", number_i(sensor_width));
	put(f, "PostGDCCropHeight", number_i(sensor_height));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(sensor_width));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(sensor_height));
	if (iris_capable) {
		put(f, "IrisSupported", CFRetain(kCFBooleanTrue));
		put(f, "IrisMovieRecordingSupported", CFRetain(kCFBooleanTrue));
		/* f15x: verified exact 20F66 CMCapture CFString key @ 0x1a2315641 */
		put(f, "IrisVideoStabilizationSupported",
		    CFRetain(iris_novis ? kCFBooleanFalse : kCFBooleanTrue));
		for (size_t ii = 0; ii < iris_fmt_n; ii++) {
			put(f, iris_fmt[ii].name, CFRetain(iris_fmt[ii].value));
		}
	}

	put(outputs, "PrimaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "SecondaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "StillImage", output_info(sensor_width, sensor_height));
	put(f, "SupportedOutputs", outputs);
	return f;
}

/* ---- the stream ------------------------------------------------------------------------------------- */

#define HELD    3               /* the moving pictures kept from the pool after they are given (see deliver) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	bool            said_shape;
	uint64_t        delivered, refused, rendered;   /* (rendered: every picture made, for the timing line every 100) */
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see deliver) */
	unsigned        held_next;
	bool            said_pool;
};

static void let_go(struct output *out);

#define OUTPUTS 3
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        16              /* (the most the iPhone X's wide camera zooms digitally) */

/*
 * The device's cameras, a stream each, as the iPhone X's are in CMCapture's D22/AVCaptureSession.plist
 * (its devices' uniqueIDs, and the stream formats its formats and presets are matched to by sensor size
 * and frame rate): the wide camera as the back camera, the front one as the front camera. The kernel
 * gives one sensor's frames at a time; a stream's frames start with its own sensor's (see worker()).
 */
static struct camera {
	uint32_t        sensor;         /* the kernel's (the frames' sensor, HAKIOS_CAMERA_SENSOR) */
	const char      *name, *unique_id;
	bool            turned;         /* its sensor the other way up from the iPhone's: the pictures turned half round */
	double          focal_length, f_number, pixel_size, fov;
	int             formats[2][3];  /* sensor width, height, frames a second of "Photo" and of a video format */
} cameras[CAMERA_MAX] = {
	{ 1, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 4.0, 1.8, 1.22, 65.0,
	  { { 4032, 3024, 30 }, { 4224, 2376, 60 } } },        /* "Photo", "Video-60" */
	{ 2, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", true, 2.87, 2.2, 1.0, 70.0,
	  { { 3088, 2320, 30 }, { 3840, 2160, 30 } } },        /* "Photo", "Video-30" */
	/*
	 * The ultrawide OV8856 (kernel sensor 3): 8 MP class, ~118 degrees. Its usual mode is the
	 * kernel's binned 1632x1224 (the vendor module's own, ~60 fps) and its stills mode the vendor's
	 * 3264x2448 (res0); the "Photo" size below is the stills mode's, the ISP scales the preview.
	 * A separate AVCaptureDevice; iPhone10,3 knows no super-wide, so Camera.app shows no 0.5x for
	 * it -- a third-party app or camera_avtest picks it by its port type.
	 */
	{ 3, "Back Ultra Wide Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:2", false, 2.2, 2.2, 1.12, 118.0,
	  { { 3264, 2448, 30 }, { 3840, 2160, 30 } } },        /* "Photo", "Video-30" */
};

struct stream {
	CFArrayRef      formats;
	CFDictionaryRef supported;
	CFDictionaryRef colour_info;    /* from VideoOutputsColorInfo */
	CFDictionaryRef metadata;       /* the last frame's (frame_metadata()), for a buffer that has none of its own */
	pthread_mutex_t metadata_lock;  /* (not `lock': AddAttachmentsToSampleBuffer may come while a frame is given out) */
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	int             format_index;
	double          min_fps, max_fps;
	float           zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */
	const struct camera *camera;
	CFStringRef     port;
	bool            af_now;         /* a focus asked for (AutoFocusNow and the like): a search at the next frame */
	bool            af_locked;      /* LockAFNow: no search but one asked for */
	bool            multiple_outputs;       /* MultipleOutputSupportEnabled */
	bool            defer_attachments;      /* DeferAdditionOfAttachments */
	CFArrayRef      af_params;      /* AFWindowParams as set by graph */
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	pthread_t       worker;
	dispatch_queue_t still_queue;   /* the photographs, made off the frame's thread (cam_still_async=0: on it) */
	dispatch_queue_t render_queue;  /* cam_render_pool=1: private concurrent 8-core render pool */
	bool            still_async;
	bool            still_fast;     /* cam_fast_still=1: the photograph's fixed-point rescale (isp.fast.still_fixed) */
	bool            still_keep;     /* cam_still_keep=1: stay in the stills mode while the preview comes from it */
	bool            still_no_copy;  /* cam_fast_still=1: the photograph takes the frame's own buffer */
	bool            still_took_buffer;      /* (that buffer is the last photograph's: the worker takes another) */
	uint32_t        split_big, split_slow;  /* cam_split_big=/cam_split_slow=: the weighted split (5, 3) */
	bool            render_pool;    /* cam_render_pool=1: 5:3 weighted big/little row split */
	uint32_t        pieces;         /* the rows of a picture made at once (cam_pieces=, 8) */
	uint32_t        still_wait_ms;  /* cam_still_wait_ms=: wait for mode-1 12 MP still frame */
	uint64_t        stills_asked_at;
	bool            still_long;     /* cam_still_long=1: honor 0x0340 long exposure on stills */
	uint32_t        still_lines;    /* cam_still_lines= (default 7581 = 100 ms) */
	bool            ae_mode;        /* cam_ae_mode=1: exposure-first AE */
	float           ae_gain_pref;   /* cam_ae_gain_pref= (default 4) */
	bool            hdr_bracket;    /* cam_hdr_bracket=1: real exposure bracket */
	uint32_t        hdr_ms;         /* cam_hdr_ms= (default 400) */
	bool            still_af;       /* cam_still_af=1: wait for AF settled */
	bool            merge;          /* cam_merge=1: RAW burst merge before demosaic */
	uint32_t        still_max_ms;   /* cam_still_max_ms: handheld shutter ceiling (33) */
	uint32_t        still_af_ms;    /* cam_still_af_ms: AF settle deadline (1200) */
	bool            af_check;       /* f15x: nudge AF check on shutter if in AF_WATCH */
	bool            gcam_mhc, gcam_knee, gcam_signed_black, gcam_cnr, gcam_warm_awb;
	volatile bool   running;
	volatile bool   graph_running;  /* the capture graph has started this stream: frames may be given out */
	bool            worker_started;
	bool            sensor_turns;   /* the kernel's 0x0101 turned this camera's picture already: no half turn here */
	int             torch;
	uint64_t        frames, stills_given;
	/*
	 * The stills mode's handshake (see the top comment): the kernel gives one sensor's frames at a
	 * time and one mode's, so a photograph is a session change. frame_mode is the mode of the frames
	 * read last (FRAME_MODE_NONE until the first header); mode_asked the last mode asked for, for the
	 * debounce (the kernel restarts its session on every SENSOR command, so one ask is enough).
	 */
	int             frame_mode;
	int             mode_asked;
	uint64_t        asked_at;       /* ms, the last ask */
	uint64_t        still_since;    /* ms, the first stills ask not yet answered (0: none) */
	uint32_t        mode_frames;    /* frames read of frame_mode */
	bool            still_ok;       /* the kernel takes the stills mode (or has not been asked yet) */
	bool            beauty;         /* cam_beauty=1: the beauty pipeline (camera_isp.c's isp_set_beauty()) */
	bool            hdr;            /* cam_hdr=1: a photograph is cam_hdr_frames frames of the stills mode, merged */
	uint32_t        hdr_frames;     /* cam_hdr_frames= (3, 2 to ISP_HDR_FRAMES) */
	bool            still_preview;  /* serve the preview from the stills mode's frames too (cam_still_preview=1) */
	uint32_t        still_settle;   /* stills-mode frames dropped before the photograph (cam_still_settle=) */
	/*
	 * The movie (see the top comment). rec_fix: the frames' times rebuilt on the sensor's period
	 * (vayu_cam_rec_fix=1), rec_last the last one given, in mach_absolute_time()'s units; rec_have,
	 * rec_said: the timeline has begun, and the one line about it has been said. recording is
	 * VideoRecordingInProgress as the graph set it, given back while rec_fix is on.
	 */
	bool            rec_fix;
	bool            rec_have;
	bool            rec_said;
	uint64_t        rec_last;
	bool            recording;
	bool            rec_af;         /* vayu_cam_rec_af=1: the lens's fine steps and patience in a recording */
	bool            still_in_movie; /* vayu_cam_still_in_movie=1: a photograph may take the stills mode then */
	bool            iris_movie;     /* vayu_cam_iris=1: keep preview frames flowing across still for Live Photo */
	bool            pro_isp;        /* vayu_cam_pro_isp=1 / vayu_f38=1: Pro ISP + still speedups */
	bool            iris_fix;       /* vayu_cam_iris_fix=1 / vayu_f38=1: Live Photo PTS/stream continuity */
	struct iris_pts_tracker iris_pts;
	bool            torch_sync;     /* vayu_cam_torch_sync=1: the movie's light, through HAKIOS_TORCH_SYNC */
	uint32_t        torch_level;    /* TorchLevel as thousandths of Android's current (torch_sync) */
	uint64_t        torch_refreshed; /* ms, the last hold asked of the flashlight for (torch_sync) */
	bool            cam_flash;      /* f43_01_stream_flash: vayu_cam_flash=1 (default 0) */
	int             flash_mode;     /* 0=Off, 1=On, 2=Auto */
	bool            flash_active;   /* true while PM8150L still flash LED is pulsed ON */
	uint64_t        flash_off_at;   /* ms deadline to force flash OFF */
	double          last_green_mean; /* latest st.mean[1] for Auto flash (< 35.0) */
	bool            cam_flash_settle;    /* F47_05_I16_NFCD_CAM: vayu_cam_flash_settle=1 (default 0) */
	uint64_t        flash_armed_at;      /* ms timestamp when flash LED was armed ON */
	uint32_t        flash_settle_frames; /* frames skipped since flash_armed_at */
	int             device_orientation;  /* last stream DeviceOrientation (1..4, 0=unset) */
};

static struct stream *
stream_of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

static int
output_index(CFStringRef name)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (key_is(name, output_names[i])) {
			return i;
		}
	}
	return -1;
}

static OSStatus
stream_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL, extra;

	(void)allocator;
	if (props_log) say_once("stream: get", key, NULL);
	if ((extra = iris_prop_value(key)) != NULL) {
		*(CFTypeRef *)out = CFRetain(extra);
		return 0;
	}
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "TorchLevel")) { /* f43_01_copy_torch */
		value = number_f(s->cam_flash ? (double)s->torch_level / 1000.0 : 0.0);
	} else if (key_is(key, "ExposureBias")) {
		value = number_f(0);
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/*
		 * ReadWrite, but the capture-graph builder READS these back while it builds the graph
		 * (BWMultiStreamCameraSourceNode's _updateOutputsStorage does a getProperty: for
		 * VideoOutputConfigurations, not IfSupported:), and a failed read tears the graph down. Return
		 * what each output holds now.
		 */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs) {
				if (s->out[i].config != NULL) {
					CFDictionarySetValue(d, name, s->out[i].config);
				}
			} else {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		/*
		 * ReadWrite, and the capture graph READS it before it starts the session:
		 * -[BWMultiStreamCameraSourceNode _verifyColorSpacePropertiesForAllOutputs] does a
		 * getProperty:error: for it, and an error there fails the session's transition to running
		 * and tears the whole graph down again. What it holds matters only for an output whose
		 * colour space is not sRGB (_verifyColorSpacePropertiesForOutputID: returns at once when
		 * the output's colour space is 0), and sRGB is the only one this stream offers, so what
		 * the graph set is given back as it is.
		 */
		pthread_mutex_lock(&s->lock);
		value = s->colour_info != NULL ? CFRetain(s->colour_info) : new_dict();
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "VideoRecordingInProgress")) {
		/*
		 * Listed among the stream's properties, and the recording graph asks what it set: an unanswered
		 * read of a property the stream claims to have is how a session's transition fails, as
		 * PixelSize's and VideoOutputsColorInfo's notes above say. Given back as it was set.
		 */
		pthread_mutex_lock(&s->lock);
		value = CFRetain(s->recording ? kCFBooleanTrue : kCFBooleanFalse);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);     /* (the iPhone X's cameras', in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres (the iPhone X cameras'); any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(MAX_ZOOM);
	} else if (key_is(key, "ZoomFactor")) {
		value = number_f(s->zoom);
	} else if (key_is(key, "SupportedColorSpaces")) {
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "FlashMode")) { /* f43_01_copy_flash_mode */
		int fm = 0;
		pthread_mutex_lock(&s->lock);
		fm = s->cam_flash ? s->flash_mode : 0;
		pthread_mutex_unlock(&s->lock);
		value = number_i(fm);
	} else if (key_is(key, "FlashAvailable") || key_is(key, "TorchAvailable")) {
		bool avail = s->cam_flash && s->camera != NULL &&
		    vayu_f43_is_rear_sensor(s->camera->sensor) &&
		    access(HAKIOS_TORCH_DEVICE, F_OK) == 0;
		value = CFRetain(avail ? kCFBooleanTrue : kCFBooleanFalse);
	} else if (key_is(key, "ColorSpace")) {
		value = number_i(0);
	} else if (key_is(key, "DeviceOrientation")) { /* F47_05_I16_NFCD_CAM */
		int orient = 0;
		pthread_mutex_lock(&s->lock);
		orient = s->device_orientation;
		pthread_mutex_unlock(&s->lock);
		value = number_i(orient);
	} else if (key_is(key, "HasAutoFocusPositionSensor") || key_is(key, "HighCurrentTorchEnabled") ||
	    key_is(key, "ChromaNoiseReductionEnabled") || key_is(key, "TemporalNoiseReductionEnabled") ||
	    key_is(key, "FaceDetectionEnabled") || key_is(key, "LimitAERange")) {
		value = CFRetain(kCFBooleanFalse);
	} else if (key_is(key, "DeferAdditionOfAttachments") || key_is(key, "MultipleOutputSupportEnabled")) {
		bool on;

		pthread_mutex_lock(&s->lock);
		on = key_is(key, "DeferAdditionOfAttachments") ? s->defer_attachments : s->multiple_outputs;
		pthread_mutex_unlock(&s->lock);
		value = CFRetain(on ? kCFBooleanTrue : kCFBooleanFalse);
	} else if (key_is(key, "AFWindowParams")) {
		pthread_mutex_lock(&s->lock);
		value = s->af_params != NULL ? CFRetain(s->af_params) : CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "AutoFocusMode")) {
		value = number_i(0);
	} else if (key_is(key, "RegionOfInterestForCameraControls")) {
		CFMutableDictionaryRef r = (CFMutableDictionaryRef)new_dict();

		put(r, "hStart", number_i(0));
		put(r, "vStart", number_i(0));
		put(r, "width", number_i(1000));
		put(r, "height", number_i(1000));
		value = r;
	} else if (key_is(key, "MaxIntegrationTime") || key_is(key, "AEMaxGain") || key_is(key, "AEMinGain") ||
	    key_is(key, "AEMeteringMode") || key_is(key, "MemoryPoolID") || key_is(key, "MaxFrameCoalescingDuration") ||
	    key_is(key, "MaximumAllowedFrameRate")) {
		value = number_i(0);
	} else {
		iris_key_note("stream: no answer for", key, NULL);
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	iris_key_note("stream: answered", key, value);
	*(CFTypeRef *)out = value;
	return 0;
}

static void torch_set(struct stream *s, CFTypeRef value);
static void movie_light(struct stream *s, uint64_t stamp);
static bool torch_flash_set(struct stream *s, uint32_t permille, uint32_t hold_ms); /* f43_01_flash_fwd */

static double
dict_number(CFDictionaryRef d, const char *name, double otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	double n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	}
	return n;
}

/* AFWindowParams: the first window, as fractions of the frame; none (or not one) is the middle */
static void
af_window(struct stream *s, CFTypeRef value)
{
	CFDictionaryRef w = NULL;
	double x0, y0, width, height;

	if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount(value) > 0) {
		w = CFArrayGetValueAtIndex(value, 0);
	}
	if (w == NULL || CFGetTypeID(w) != CFDictionaryGetTypeID() || (width = dict_number(w, "width", 0)) <= 0 ||
	    (height = dict_number(w, "height", 0)) <= 0) {
		s->af_window[0] = s->af_window[1] = 0.3f;
		s->af_window[2] = s->af_window[3] = 0.7f;
		return;
	}
	x0 = dict_number(w, "hStart", 0) / 1000;
	y0 = dict_number(w, "vStart", 0) / 1000;
	width /= 1000;
	height /= 1000;
	if (width > 1.0) width = 1.0;
	if (height > 1.0) height = 1.0;
	/* (at least a tenth of the frame each way, about the middle of what was asked) */
	if (width < 0.1) {
		x0 -= (0.1 - width) / 2;
		width = 0.1;
	}
	if (height < 0.1) {
		y0 -= (0.1 - height) / 2;
		height = 0.1;
	}
	x0 = x0 < 0 ? 0 : x0 > 1 - width ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 > 1 - height ? 1 - height : y0;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	s->af_window[0] = (float)x0;
	s->af_window[1] = (float)y0;
	s->af_window[2] = (float)(x0 + width);
	s->af_window[3] = (float)(y0 + height);
}

static OSStatus
stream_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (props_log) say_once("stream: set", key, value);
	if (iris_prop_value(key) != NULL) return 0;
	if (key_is(key, "FormatIndex")) {
		int64_t i = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt64Type, &i);
		}
		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			return ERR_PARAM;
		}
		s->format_index = (int)i;
		say("stream: format %lld", (long long)i);
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		/*
		 * The zoom: the camera's pictures -- moving and still alike -- made of the middle of the sensor
		 * (src/camera_isp.c, crop()), as the iPhone's ISP crops for it. Digital: no more detail than
		 * that part of the sensor has.
		 */
		double zoom = 1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &zoom);
		}
		zoom = zoom < 1 ? 1 : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;
		if (fabs(zoom - s->zoom) >= 0.25 || (zoom == 1) != (s->zoom == 1)) {
			say("stream: zoom %.2fx", zoom);
		}
		s->zoom = (float)zoom;
		return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate")) {
		double fps = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &fps);
		}
		*(key_is(key, "MinimumFrameRate") ? &s->min_fps : &s->max_fps) = fps;
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");

		say_once("stream: set", key, value);
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		pthread_mutex_lock(&s->lock);
		CFIndex n = CFDictionaryGetCount(value);
		const void **keys = calloc((size_t)n + 1, sizeof(void *)), **values = calloc((size_t)n + 1, sizeof(void *));

		CFDictionaryGetKeysAndValues(value, keys, values);
		for (CFIndex i = 0; i < n; i++) {
			int k = CFGetTypeID(keys[i]) == CFStringGetTypeID() ? output_index(keys[i]) : -1;
			struct output *out;

			if (k < 0) {
				say_once("stream: an output not here:", keys[i], NULL);
				continue;
			}
			out = &s->out[k];
			if (configs) {
				if (out->config != NULL) {
					CFRelease(out->config);
				}
				let_go(out);
				out->config = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ? CFRetain(values[i]) : NULL;
			} else if (enabled) {
				int64_t on = 1;

				if (CFGetTypeID(values[i]) == CFBooleanGetTypeID()) {
					on = CFBooleanGetValue(values[i]);
				} else if (CFGetTypeID(values[i]) == CFNumberGetTypeID()) {
					CFNumberGetValue(values[i], kCFNumberSInt64Type, &on);
				}
				out->enabled = on != 0;
			} else {
				CFTypeRef h = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ?
				    CFDictionaryGetValue(values[i], CFSTR("PixelBufferHandler")) : NULL;
				if (h == kCFNull || (h != NULL && CFGetTypeID(h) == CFNullGetTypeID())) {
					h = NULL;
				}

				if (out->handler != NULL) {
					Block_release(out->handler);
				}
				out->handler = h != NULL ? Block_copy(h) : NULL;
			}
		}
		free(keys);
		free(values);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "DeferAdditionOfAttachments") || key_is(key, "MultipleOutputSupportEnabled")) {
		bool on = value != NULL && (CFGetTypeID(value) != CFBooleanGetTypeID() || CFBooleanGetValue(value));

		pthread_mutex_lock(&s->lock);
		if (key_is(key, "DeferAdditionOfAttachments")) {
			s->defer_attachments = on;
		} else {
			s->multiple_outputs = on;
		}
		pthread_mutex_unlock(&s->lock);
		say("stream: %s %s", key_is(key, "DeferAdditionOfAttachments") ? "DeferAdditionOfAttachments" :
		    "MultipleOutputSupportEnabled", on ? "yes" : "no");
		return 0;
	}
	if (key_is(key, "StillImageCaptureNow")) {
		/*
		 * The shutter: the capture graph's still image coordinator asks for a photograph by writing
		 * this, with what it wants of it (how many pictures, the flash, the settings' number by which
		 * it will know the frames again). One frame of the sensor goes to the StillImage output for
		 * each ask.
		 */
		if (iris_capable && value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
			CFDictionaryRef dict = (CFDictionaryRef)value;
			CFIndex n = CFDictionaryGetCount(dict);
			if (n > 0 && n <= 64) {
				const void *ks[64], *vs[64];
				CFDictionaryGetKeysAndValues(dict, ks, vs);
				for (CFIndex ii = 0; ii < n; ii++) {
					char kn[128];
					if (ks[ii] != NULL && CFGetTypeID(ks[ii]) == CFStringGetTypeID() &&
					    CFStringGetCString((CFStringRef)ks[ii], kn, sizeof(kn), kCFStringEncodingUTF8) &&
					    (strstr(kn, "Iris") != NULL || strstr(kn, "Movie") != NULL)) {
						say_once("iris-capture", (CFStringRef)ks[ii], vs[ii]);
					}
				}
			}
		}
		{ /* f41_02_still_route + f43_01_still_flash */
			struct stream *dst = vayu_f41_route_still_stream(s);
			int fm = 0;
			double lgm = 100.0;
			bool flash_en = false;
			pthread_mutex_lock(&dst->lock);
			flash_en = dst->cam_flash || s->cam_flash;
			fm = dst->flash_mode != 0 ? dst->flash_mode : s->flash_mode;
			lgm = dst->last_green_mean;
			pthread_mutex_unlock(&dst->lock);
			if (flash_en && fm == 0 && value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
				double dfm = dict_number((CFDictionaryRef)value, "FlashMode", 0.0);
				fm = vayu_f43_clamp_flash_mode((int)dfm);
			}
			bool fire_flash = (dst->camera != NULL) &&
			    vayu_f43_should_fire_flash(flash_en, dst->camera->sensor, fm, lgm);
			int f47_src_orient = 0; /* F47_05_I16_NFCD_CAM */
			if (dst != s) {
				pthread_mutex_lock(&s->lock);
				f47_src_orient = s->device_orientation;
				pthread_mutex_unlock(&s->lock);
			}
			bool lit = false;
			if (fire_flash) {
				lit = torch_flash_set(dst, VAYU_F43_FLASH_PERMILLE_DEFAULT, VAYU_F43_FLASH_HOLD_CAP_MS);
			}
			pthread_mutex_lock(&dst->lock);
			if (dst != s && f47_src_orient != 0) {
				dst->device_orientation = f47_src_orient;
			}
			if (lit) {
				uint64_t f47_arm_ms = now_ms();
				dst->flash_active = true;
				dst->flash_off_at = f47_arm_ms + VAYU_F43_FLASH_HOLD_CAP_MS;
				dst->flash_armed_at = f47_arm_ms;
				dst->flash_settle_frames = 0u;
			}
			dst->stills_wanted++;
			dst->stills_asked_at = now_ms();
			dst->af_check = true;
			pthread_mutex_unlock(&dst->lock);
		}
		say_once("stream: a photograph asked for", key, value);
		return 0;
	}
	if (key_is(key, "VideoRecordingInProgress")) {
		/*
		 * A movie is being written: kept, so that the graph's own read of it is given back as it was set
		 * (stream_copy_property), and what follows from it -- the focus asked for before the movie's
		 * first frame (vayu_cam_rec_af=1) and the light (vayu_cam_torch_sync=1, movie_light()).
		 */
		bool on = value != NULL && (CFGetTypeID(value) != CFBooleanGetTypeID() || CFBooleanGetValue(value));
		bool was;

		pthread_mutex_lock(&s->lock);
		was = s->recording;
		s->recording = on;
		pthread_mutex_unlock(&s->lock);
		if (on != was) {
			say("stream: the recording %s", on ? "begins" : "ends");
			if (on && s->rec_af) {
				s->af_now = true;
			}
			if (s->torch_sync) {
				movie_light(s, 0);
			}
		}
		return 0;
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "TorchLevel")) {
		torch_set(s, value);
		return 0;
	}
	if (key_is(key, "FlashMode")) { /* f43_01_set_flash_mode */
		if (s->cam_flash) {
			int64_t raw_fm = 0;
			if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
				CFNumberGetValue(value, kCFNumberSInt64Type, &raw_fm);
			}
			int clamped = vayu_f43_clamp_flash_mode((int)raw_fm);
			pthread_mutex_lock(&s->lock);
			s->flash_mode = clamped;
			pthread_mutex_unlock(&s->lock);
			say("vayu_cam_flash: stream FlashMode=%d (sensor %u)", clamped,
			    s->camera != NULL ? s->camera->sensor : 0u);
		}
		return 0;
	}
	if (key_is(key, "DeviceOrientation")) { /* F47_05_I16_NFCD_CAM */
		int64_t raw_orient = 0;
		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt64Type, &raw_orient);
		}
		pthread_mutex_lock(&s->lock);
		s->device_orientation = (int)raw_orient;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
	    key_is(key, "PeakTrackingFocusNow") || key_is(key, "LockAFNow") || key_is(key, "ManualFocusNow") ||
	    key_is(key, "AFWindowParams") || key_is(key, "AutoFocusMode")) {
		/*
		 * Camera.app's tap: AutoFocusMode "AutoFocusModeWeightedSum", AFWindowParams an array of
		 * { hStart, vStart, width, height, weight } in thousandths of the frame (the first window is
		 * the one taken here; an empty value is the middle), then AutoFocusNow (true). LockAFNow
		 * keeps the lens where it is until focus is asked for again.
		 */
		if (!key_is(key, "AFWindowParams") || (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() &&
		    CFArrayGetCount(value) > 0)) {
			say_value("stream: focus:", key, value);        /* (an empty window, the middle: often, unsaid) */
		}
		if (key_is(key, "AFWindowParams")) {
			af_window(s, value);
			pthread_mutex_lock(&s->lock);
			if (s->af_params != NULL) {
				CFRelease(s->af_params);
			}
			s->af_params = value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() ?
			    CFArrayCreateCopy(NULL, (CFArrayRef)value) : NULL;
			pthread_mutex_unlock(&s->lock);
		} else if (key_is(key, "LockAFNow")) {
			s->af_locked = true;
		} else if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
		    key_is(key, "PeakTrackingFocusNow")) {
			s->af_locked = false;
			s->af_now = true;
		}
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/* the flashlight: TorchLevel (0 to 1) as thousandths to the kernel's /dev/hakios-torch (torch=3) */
static void
torch_set(struct stream *s, CFTypeRef value)
{
	float level = 0;
	uint32_t thousandths;

	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue(value, kCFNumberFloatType, &level);
	}
	level = level < 0 ? 0 : level > 1 ? 1 : level;
	thousandths = (uint32_t)(level * 1000 + 0.5f);
	s->torch_level = thousandths;
	if (s->torch < 0) {
		s->torch = open(HAKIOS_TORCH_DEVICE, s->torch_sync ? O_RDWR : O_WRONLY);
	}
	if (s->torch_sync && s->recording) {
		movie_light(s, 0);      /* (the movie's light: the level with its hold, see there) */
		return;
	}
	if (s->torch < 0 || write(s->torch, &thousandths, sizeof(thousandths)) != (ssize_t)sizeof(thousandths)) {
		say("the flashlight at %u of 1000 NOT TAKEN (no %s)", thousandths, HAKIOS_TORCH_DEVICE);
	} else {
		say("the flashlight at %u of 1000", thousandths);
	}
}

/*
 * The movie's light (vayu_cam_torch_sync=1; see the top comment). The flashlight's node takes a level
 * and keeps it for as long as nothing turns it off; a movie's light has to be up before its first
 * frame, has to be measured against the frames' own clock, and has to be off when they stop -- a
 * light still on after a recording that ended badly is a torch everybody but the phone can see. So
 * the level goes to the kernel's own ioctl with a hold (HAKIOS_TORCH_SYNC, hakios.torch.h): the
 * movie's frames ask for it again every TORCH_LEASE_MS with their own time in `stamp', and the kernel
 * lights the module, says in its log how late after that frame it came up, and puts the light out by
 * itself when an ask is not renewed. `stamp' 0 is an ask that comes from a property (the recording
 * beginning or ending, TorchLevel): the one line said of it.
 */
#define TORCH_LEASE_MS          250     /* (four holds to a second: three may be missed before the light is out) */

static void
movie_light(struct stream *s, uint64_t stamp)
{
	struct hakios_torch_sync sync = {
		.level = s->recording ? s->torch_level : 0,
		.hold_ms = HAKIOS_TORCH_HOLD_LEASE_MS,
		.stamp = stamp,
	};
	static unsigned refused;

	if (s->torch < 0) {
		s->torch = open(HAKIOS_TORCH_DEVICE, O_RDWR);
	}
	if (s->torch < 0 || ioctl(s->torch, HAKIOS_TORCH_SYNC, &sync) != 0) {
		if (refused++ < 3) {
			say("the movie's light NOT TAKEN (no %s, or a kernel without vayu_cam_torch_sync=1)",
			    HAKIOS_TORCH_DEVICE);
		}
		return;
	}
	if (stamp == 0) {
		say("the movie's light: %u of 1000%s", sync.level, sync.level != 0 ? ", held while the frames go on" : ", off");
	}
}

static pthread_mutex_t vayu_f43_torch_io_lock = PTHREAD_MUTEX_INITIALIZER; /* f43_01_torch_flash_set */

/*
 * Safe PM8150L still-flash helper (vayu_cam_flash=1):
 *   - Opens /dev/hakios-torch O_RDWR
 *   - Enforces hardware safety cap hold_ms <= 500 ms and permille <= 1000
 *   - Uses HAKIOS_TORCH_SYNC ioctl; falls back to write(uint32_t) ONLY on errno == ENOTTY
 */
static bool
torch_flash_set(struct stream *s, uint32_t permille, uint32_t hold_ms)
{
	uint32_t lvl = vayu_f43_clamp_flash_permille(permille);
	uint32_t hms = lvl != 0u ? vayu_f43_clamp_flash_hold_ms(hold_ms) : 0u;
	struct hakios_torch_sync sync = {
		.level = lvl,
		.hold_ms = hms,
		.stamp = 0,
	};
	bool ok = false;

	if (s == NULL) {
		return false;
	}
	pthread_mutex_lock(&vayu_f43_torch_io_lock);
	if (s->torch < 0) {
		s->torch = open(HAKIOS_TORCH_DEVICE, O_RDWR);
	}
	if (s->torch >= 0) {
		if (ioctl(s->torch, HAKIOS_TORCH_SYNC, &sync) == 0) {
			ok = true;
		} else if (errno == ENOTTY) {
			ok = (write(s->torch, &lvl, sizeof(lvl)) == (ssize_t)sizeof(lvl));
		}
	}
	pthread_mutex_unlock(&vayu_f43_torch_io_lock);
	if (!ok) {
		say("vayu_cam_flash: pulse %u permille (%u ms) NOT TAKEN (%s)", lvl, hms, strerror(errno));
	} else {
		say("vayu_cam_flash: pulse %u permille (hold %u ms)", lvl, hms);
	}
	return ok;
}

/* ---- the frames ------------------------------------------------------------------------------------- */

struct render_job {
	const struct isp *isp;
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	CVPixelBufferRef pb;
	uint32_t format, width, height, pieces;
	bool still;                     /* the photograph: every pixel of the sensor (isp_render_still_nv12) */
	bool weighted;                  /* cam_render_pool=1 / cam_fast_still=1: the big/little row split */
	/*
	 * The split's weights (cam_split_big=, cam_split_slow=: 5 and 3 by default, the split this file
	 * made before it had the arguments). Half the pieces go to the fast cores and half to the slow
	 * ones, so that both finish together the slow half must get small/slow over big/small of the
	 * rows -- the ratio of the two clusters' speeds, not half the picture each. On an SM8150 (four
	 * Kryo 485 Gold at 2.42-2.96 GHz, four Silver at 1.78) the silver cores are three to four times
	 * slower a core, so 5:3 leaves the slow half the tail of every photograph: 17:3 is what the
	 * hardware asks for (see the report).
	 */
	uint32_t big, slow;
};

static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	uint32_t first, end;

	if (j->weighted && j->pieces >= 4) {
		uint32_t big = (j->pieces + 1) / 2, slow = j->pieces - big, total = j->height;
		uint32_t wb = j->big != 0 ? j->big : 5, ws = j->slow != 0 ? j->slow : 3;
		uint32_t denom = wb * big + ws * slow;
		uint32_t base = (uint32_t)((uint64_t)total * wb * big / denom) & ~1u;
		if (i < big) {
			uint32_t share = (base / big) & ~1u;
			first = (uint32_t)i * share;
			end = (i + 1 == big) ? base : first + share;
		} else {
			uint32_t share = ((total - base) / slow) & ~1u;
			first = base + (uint32_t)(i - big) * share;
			end = (i + 1 == j->pieces) ? total : first + share;
		}
	} else {
		uint32_t rows = (j->height + j->pieces - 1) / j->pieces;
		first = (uint32_t)i * rows;
		end = first + rows;
		first &= ~1u;
		end = i + 1 == j->pieces ? j->height : end & ~1u;
	}
	if (j->width == 0 || first >= end) {
		return;
	}
	if (j->format == PF_BGRA) {
		void *base = CVPixelBufferGetBaseAddress(j->pb);
		if (base == NULL) return;
		isp_render_bgra(j->isp, j->f, j->raw, base, CVPixelBufferGetBytesPerRow(j->pb), j->width,
		    j->height, first, end);
	} else if (j->still) {
		void *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);
		void *p1 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);
		if (p0 == NULL || p1 == NULL) return;
		isp_render_still_nv12(j->isp, j->f, j->raw, p0,
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), p1,
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
	} else {
		void *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);
		void *p1 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);
		if (p0 == NULL || p1 == NULL) return;
		/* (the moving picture: the preview's half-resolution debayer, when the isp's fast path is on) */
		isp_render_nv12_half(j->isp, j->f, j->raw, p0,
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), p1,
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
	}
}

static CVPixelBufferRef
output_buffer(struct output *out)
{
	CVPixelBufferPoolRef pool = NULL;
	CVPixelBufferRef pb = NULL;
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;

	/*
	 * The graph makes the pool itself and hands it over in the output's configuration
	 * (kFigCaptureStreamVideoOutputConfigurationKey_BufferPool), sized and laid out as the node
	 * behind the output wants it (an IOSurface each, extra rows at the bottom where a scaler wants
	 * them, as few buffers as the node holds at once) -- there is nothing for this side to choose,
	 * and a buffer of our own making is not one the graph would take. The configuration carries no
	 * width or height: the pool's buffers have them.
	 */
	if (value != NULL && CFGetTypeID(value) == CVPixelBufferPoolGetTypeID()) {
		pool = (CVPixelBufferPoolRef)value;
	}
	if (pool == NULL) {
		if (!out->said_shape) {
			out->said_shape = true;
			say("%s: no pool of the graph's in the configuration: no pictures", out->name);
		}
		return NULL;
	}
	for (unsigned i = 0; CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess && i < HELD; i++) {
		/* a pool that will not grow that far: the oldest picture kept is the one to have */
		unsigned oldest = (out->held_next + i) % HELD;

		if (out->held[oldest] != NULL) {
			CVPixelBufferRelease(out->held[oldest]);
			out->held[oldest] = NULL;
		}
		if (!out->said_pool) {
			out->said_pool = true;
			say("%s: the graph's pool will not grow by %u: fewer pictures kept", out->name, HELD);
		}
	}
	if (pb == NULL) {
		/*
		 * The preview pool holds one buffer (MinimumBufferCount 1): while the graph still has it,
		 * there is none to be had, and this frame is not given out. Said at most every 300th frame.
		 */
		if (out->refused++ % 300 == 0) {
			say("%s: the graph's pool has no buffer to spare (%llu frames so)", out->name,
			    (unsigned long long)out->refused);
		}
		return NULL;
	}
	return pb;
}

typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

static void
let_go(struct output *out)
{
	for (unsigned i = 0; i < HELD; i++) {
		if (out->held[i] != NULL) {
			CVPixelBufferRelease(out->held[i]);
			out->held[i] = NULL;
		}
	}
}

/* ---- the photograph, off the frame's thread ---------------------------------------------------------- */

/* what a photograph needs of the frame it was taken from: the frame's own bytes, and the processor's state at it */
struct still_job {
	struct stream   *stream;
	struct isp      isp;
	struct hakios_camera_frame f;
	uint8_t         *raw;
	uint8_t         *raw_base;      /* (the block free() takes: the copy's, or the worker's own buffer) */
	bool            own_raw;        /* (the frame's bytes are the job's: a bracket's frames are the stack's) */
	struct isp_hdr_stack *stack;    /* cam_hdr=1: the photograph's other frames, freed with the job */
	struct isp_stats st;            /* the frame's levels, as the Exif has them */
	const struct camera *camera;    /* the lens, for the Exif */
	uint32_t        sensor;
	float           lux, cct;
	CVPixelBufferRef pb;            /* ours from the pool: the block hands it over and releases it */
	CFDictionaryRef metadata;
	uint64_t        pts;            /* the frame's presentation time, as the frames' thread gave it (frame_time()) */
	uint32_t        pf, width, height, pieces;
	dispatch_queue_t render_queue;
	bool            weighted;
	uint32_t        big, slow;
	void            *handler;
	int             device_orientation; /* F47_05_I16_NFCD_CAM */
	bool            flash_fired;        /* F47_05_I16_NFCD_CAM */
};

/* the Exif an encoder writes into the file -- JPEG's APP1, HEIF's Exif item -- as it is, from camera_isp.c */
#define EXIF_ATTACHMENT_KEY     "HakiOSExifApp1"

/* the picture's attachments, and the graph's block: the same here and on the capture queue */
static void
hand_over(CVPixelBufferRef pb, CFDictionaryRef metadata, uint64_t time, void *handler)
{
	if (colour_attachments) {
		CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
		CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
		CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB,
		    kCVAttachmentMode_ShouldPropagate);
	}
	if (metadata != NULL) {
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}
	if (handler != NULL) {
		((pixel_buffer_handler)handler)(pb, CMClockMakeHostTimeFromSystemUnits(time));
	}
}

/*
 * The photograph: the whole of the frame it was taken from -- or, cam_hdr=1, the bracket of frames the
 * ISP merges (aligned already: isp_hdr_stack_align() ran before the pieces, which read the stack only)
 * -- once, through the stills' look; and the Exif and the MakerNote of that state on the buffer.
 */
static void
still_job_render(struct still_job *j)
{
	static mach_timebase_info_data_t tb;
	struct render_job job = { &j->isp, &j->f, j->raw, j->pb, j->pf, j->width, j->height, j->pieces, true, j->weighted,
	    j->big, j->slow };
	uint64_t began = mach_absolute_time(), done;
	double ms;

	if (CVPixelBufferLockBaseAddress(j->pb, 0) != kCVReturnSuccess) {
		if (j->handler != NULL) Block_release(j->handler);
		if (j->metadata != NULL) CFRelease(j->metadata);
		CVPixelBufferRelease(j->pb);
		if (j->own_raw) free(j->raw_base);
		isp_hdr_stack_free(j->stack);
		free(j);
		return;
	}
	bool was_raw_merged = false;
	if (j->own_raw && j->raw != NULL &&
	    (j->isp.raw_knobs.hot > 0 || j->isp.raw_knobs.dead > 0 || j->isp.raw_knobs.grgb > 0)) {
		raw_dpc_and_grgb(&j->f, (uint8_t *)j->raw, &j->isp.raw_knobs);
	}
	if (j->isp.lsc_iso) {
		float gain = j->f.gain_unity > 0 ? (float)j->f.gain / (float)j->f.gain_unity : 1.0f;
		isp_lsc_and_ccm_high_iso(&j->isp, gain);
	}
	if (j->stack != NULL && j->stack->n >= 2 && boot_arg("vayu_gcam_hdrplus=1")) {
		struct hdrplus_raw_frame hf[HDRPLUS_MAX_BURST];
		struct hdrplus_sensor_profile hprof;
		struct hdrplus_merge_params hpar;
		struct hdrplus_merge_stats hst;
		uint32_t hn = j->stack->n > HDRPLUS_MAX_BURST ? HDRPLUS_MAX_BURST : j->stack->n;

		hdrplus_profile_defaults(j->sensor, &hprof);
		hpar.ref_index = j->stack->ref < hn ? j->stack->ref : 0u;
		hpar.enable_spatial_wiener = true;
		for (uint32_t hi = 0; hi < hn; hi++) {
			hf[hi].raw = j->stack->frame[hi].raw;
			hf[hi].width = j->stack->frame[hi].f.width;
			hf[hi].height = j->stack->frame[hi].f.height;
			hf[hi].stride = j->stack->frame[hi].f.stride;
			hf[hi].bayer = j->stack->frame[hi].f.bayer;
			hf[hi].black = j->stack->frame[hi].f.black;
			hf[hi].exposure_lines = j->stack->frame[hi].f.exposure_lines;
			hf[hi].line_ns = j->stack->frame[hi].f.line_ns;
			hf[hi].gain = j->stack->frame[hi].f.gain;
			hf[hi].gain_unity = j->stack->frame[hi].f.gain_unity;
		}
		j->isp.merge_plane = hdrplus_burst_merge(hf, hn, &hprof, &hpar, &hst);
		if (j->isp.merge_plane != NULL) {
			j->isp.merge_w = j->f.width;
			j->isp.merge_h = j->f.height;
			j->isp.hdr.on = false;
			was_raw_merged = true;
			say("StillImage: f40 HDR+ merged %u frames (%u/%u tiles rejected)", hn, hst.tiles_rejected, hst.tiles_total);
		}
		j->isp.hdr_stack = NULL;
	} else if (j->stack != NULL && j->isp.merge.frames >= 2 && j->stack->n >= 2) {
		uint32_t mw = 0, mh = 0;

		j->isp.merge_plane = isp_raw_burst_merge(j->stack, &j->isp.merge, &mw, &mh);
		if (j->isp.merge_plane != NULL) {
			j->isp.merge_w = mw;
			j->isp.merge_h = mh;
			j->isp.hdr.on = false;
			was_raw_merged = true;
			say("StillImage: %u frames aligned and merged in RAW, %ux%u above black", j->stack->n, mw, mh);
		}
		/* f15y: keep j->stack alive across dispatch_apply_f because j->raw aliases stack reference
		 * frame and lcon_map()/MHC fallback read j->raw; free j->stack below after unlock. */
		j->isp.hdr_stack = NULL;
	}
	if (j->isp.pro_isp) {
		/* f38: precompute 33x25 local contrast map ONCE before dispatch_apply_f (avoids 8x redundant scan) */
		isp_pro_prepare_lcon(&j->isp, &j->f, j->raw);
	}
	dispatch_apply_f(job.pieces, j->render_queue != NULL ? j->render_queue :
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &job, render_piece);
	if (j->isp.pro_isp) {
		void *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);
		void *p1 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);
		if (p0 != NULL) {
			float gain = j->f.gain_unity > 0 ? (float)j->f.gain / (float)j->f.gain_unity : 1.0f;
			isp_pro_still_postprocess(p0, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
			    p1, p1 != NULL ? CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1) : 0,
			    j->width, j->height, gain, j->render_queue);
		}
	} else if (j->isp.nr_fast) {
		void *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);

		if (p0 != NULL) {
			float gain = j->f.gain_unity > 0 ? (float)j->f.gain / (float)j->f.gain_unity : 1.0f;
			float g = gain < 1 ? 1 : gain > 16 ? 16 : gain;

			look_luma_nr_fast_neon(p0, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), j->width, j->height,
			    0.70f - 0.30f * (g - 1) / 15.0f, 2.0f + 0.30f * (g - 1), j->render_queue);
		}
	}
	if (!j->isp.pro_isp && j->isp.cnr && j->isp.look.nr <= 0 && j->isp.look.sharpen <= 0 && j->isp.look.lcon <= 0 &&
	    j->isp.look.vibrance <= 0 && !j->isp.beauty) {
		void *p1 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);

		if (p1 != NULL) {
			float gain = j->f.gain_unity > 0 ? (float)j->f.gain / (float)j->f.gain_unity : 1.0f;
			look_chroma_nr_fast_neon(p1, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), (j->width + 1) / 2,
			    (j->height + 1) / 2, (int)(10.0f + 4.0f * gain), 48);
		}
	}
	if (j->isp.gcam_style.on) {
		void *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);
		void *p1 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);

		if (p0 != NULL && p1 != NULL) {
			isp_gcam_style_refresh(&j->isp);
			isp_gcam_style_apply_lut17(&j->isp, p0, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), p1,
			    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height);
		}
	}
	if (boot_arg("vayu_gcam_ltm=1")) {
		void *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);
		if (p0 != NULL) {
			(void)hdrplus_fgf_ltm((uint8_t *)p0, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
			    j->width, j->height, NULL);
		}
	}
	if (boot_arg("vayu_portrait_bokeh=1")) {
		void *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);
		void *p1 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);
		if (p0 != NULL) {
			struct portrait_params pp;
			memset(&pp, 0, sizeof(pp));
			if (j->stream != NULL) {
				memcpy(pp.af_window, j->stream->af_window, sizeof(pp.af_window));
			}
			(void)portrait_apply_bokeh_nv12((uint8_t *)p0, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
			    (uint8_t *)p1, p1 != NULL ? CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1) : 0,
			    j->width, j->height, NULL, &pp, NULL);
		}
	}
	CVPixelBufferUnlockBaseAddress(j->pb, 0);
	if (j->isp.merge_plane != NULL) {
		isp_raw_burst_free((uint16_t *)j->isp.merge_plane);
		j->isp.merge_plane = NULL;
	}
	if (j->stack != NULL) {
		isp_hdr_stack_free(j->stack);
		j->stack = NULL;
	}
	done = mach_absolute_time();
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	ms = (double)(done - began) * tb.numer / tb.denom / 1e6;
	{
		struct isp_still_timing timing;

		isp_take_still_timing(&timing);
		say("StillImage: %ux%u made of every pixel in %.0f ms off the frame's thread (on %u thr: conv %.1f, NR %.1f%s, "
		    "sharp %.1f%s, lcon %.1f%s, skin %.1f)%s", j->width, j->height, ms, timing.threads, timing.conv_ms,
		    timing.nr_ms, j->isp.look.nr > 0 ? "" : " (off)", timing.sharpen_ms,
		    j->isp.look.sharpen > 0 ? "" : " (off)", timing.lcon_ms, j->isp.look.lcon > 0 ? "" : " (off)",
		    timing.skin_ms, was_raw_merged ? ", merged from RAW burst" : (j->stack != NULL ? ", merged from the bracket" : ""));
	}
	{
		struct isp_exif info;
		struct isp_exif_blob exif = { 0 };

		memset(&info, 0, sizeof(info));
		info.make = "HakiOS";
		info.model = j->sensor < 4 && sensor_names[j->sensor] != NULL ? sensor_names[j->sensor] : "camera";
		info.focal_length = j->camera != NULL ? j->camera->focal_length : 0;
		info.f_number = j->camera != NULL ? j->camera->f_number : 0;
		info.pixel_size = j->camera != NULL ? j->camera->pixel_size : 0;
		info.width = j->width;
		info.height = j->height;
		info.lux_index = j->lux;
		info.cct = j->cct;
		info.orientation = vayu_f47_05_device_orient_to_exif(j->device_orientation); /* F47_05_I16_NFCD_CAM */
		info.flash_fired = j->flash_fired;
		if (isp_exif_app1(&j->isp, &j->f, &j->st, &info, j->stack, &exif)) {
			CFDataRef data = CFDataCreate(NULL, exif.data, (CFIndex)exif.size);

			if (data != NULL) {
				CVBufferSetAttachment(j->pb, CFSTR(EXIF_ATTACHMENT_KEY), data, kCVAttachmentMode_ShouldPropagate);
				CFRelease(data);
			}
			say("StillImage: the Exif and the MakerNote on the picture (%llu bytes: %u lines of %u ns, gain %u of %u, "
			    "white balance R %.3f B %.3f, lux index %.0f, about %.0f K%s)", (unsigned long long)exif.size,
			    j->f.exposure_lines, j->f.line_ns, j->f.gain, j->f.gain_unity, j->isp.wb[0], j->isp.wb[2], j->lux,
			    j->cct, j->isp.beauty ? ", cam_beauty=1" : "");
		} else {
			say("StillImage: no Exif on the picture");
		}
		isp_exif_blob_free(&exif);
	}
	{
		bool alive = true;
		if (j->stream != NULL) {
			pthread_mutex_lock(&j->stream->lock);
			alive = j->stream->graph_running;
			pthread_mutex_unlock(&j->stream->lock);
		}
		if (alive) {
			crumb("still_job_render: hand_over");
			hand_over(j->pb, j->metadata, j->pts, j->handler);
			crumb("still_job_render: returned");
		} else {
			say("StillImage: stream stopped during render; dropping frame safely");
		}
	}
	if (j->handler != NULL) {
		Block_release(j->handler);
	}
	if (j->metadata != NULL) {
		CFRelease(j->metadata);
	}
	CVPixelBufferRelease(j->pb);
	if (j->own_raw) {
		free(j->raw_base);
	}
	isp_hdr_stack_free(j->stack);
	free(j);
}

/*
 * The frame copied out of the kernel's buffer (the worker reads the next one into it) and queued. With a
 * bracket (cam_hdr=1) the frames are the stack's own bytes: the reference frame is the one the picture is
 * held and measured at, and the stack goes with the job, which frees it.
 */
static bool
still_capture(struct stream *s, struct output *out, const struct isp *isp, const struct hakios_camera_frame *f,
    const uint8_t *raw, CFDictionaryRef metadata, CVPixelBufferRef pb, uint64_t pts, uint32_t pf, uint32_t width,
    uint32_t height, const struct isp_stats *st, float lux, float cct, struct isp_hdr_stack *stack, uint8_t *base)
{
	size_t bytes = (size_t)f->stride * f->height;
	struct still_job *j = calloc(1, sizeof(*j));

	if (j == NULL) {
		return false;
	}
	j->stream = s;
	j->isp = *isp;
	j->isp.tuning = NULL;           /* (the renderer does not read it, and the stream may change it under the block) */
	j->isp.hdr_stack = stack;
	j->f = *f;
	j->st = *st;
	j->camera = s->camera;
	j->sensor = f->sensor;
	j->lux = lux;
	j->cct = cct;
	j->device_orientation = s->device_orientation; /* F47_05_I16_NFCD_CAM */
	j->flash_fired = s->flash_active;
	j->stack = stack;
	if (stack != NULL) {
		j->raw = (uint8_t *)(void *)raw;        /* (the stack's own copy of the reference frame) */
		j->own_raw = false;
	} else if (s->still_no_copy && base != NULL) {
		/*
		 * cam_fast_still=1: the frame's own bytes are the job's, and the worker asks for another buffer
		 * of the same size at once -- it knows the size (the mode has not changed) and so does not have
		 * to read a header and lose a frame for it. What this saves is a 15 MB memcpy of RAW10 off the
		 * frame's thread for every photograph (a 4032 x 3024 frame is 14.5 MiB, and the demosaic that
		 * follows reads all of it back out of a cold cache).
		 */
		j->raw = (uint8_t *)(void *)raw;
		j->raw_base = base;
		j->own_raw = true;
		s->still_took_buffer = true;
	} else if ((j->raw = malloc(bytes)) != NULL) {
		memcpy(j->raw, raw, bytes);
		j->raw_base = j->raw;
		j->own_raw = true;
	} else {
		free(j);
		return false;
	}
	j->pb = pb;
	j->metadata = metadata != NULL ? CFRetain(metadata) : NULL;
	j->pts = pts;
	j->pf = pf;
	j->width = width;
	j->height = height;
	j->pieces = s->pieces;
	j->render_queue = s->render_queue;
	j->weighted = s->render_pool;
	j->big = s->split_big;
	j->slow = s->split_slow;
	j->handler = out->handler != NULL ? Block_copy(out->handler) : NULL;
	dispatch_async(s->still_queue, ^{
		still_job_render(j);
	});
	return true;
}

static void
md_put(CFMutableDictionaryRef m, int key, CFTypeRef value)
{
	if (md_key[key] != NULL && value != NULL) {
		CFDictionarySetValue(m, md_key[key], value);
	}
	if (value != NULL) {
		CFRelease(value);
	}
}

/* a length of time in mach_absolute_time()'s units (the header's are nanoseconds) */
static uint64_t
frame_ticks(uint64_t ns)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	return (ns * tb.denom + tb.numer / 2) / tb.numer;
}

/* the sensor's period, as the header says it: the frame's length in lines of its line time (0: it says nothing) */
static uint64_t
frame_period(const struct hakios_camera_frame *f)
{
	if (f->frame_lines == 0 || f->line_ns == 0) {
		return 0;
	}
	return frame_ticks((uint64_t)f->frame_lines * f->line_ns);
}

/*
 * How long the frame's readout takes: its own lines in the mode's line time (0: the header says
 * nothing). The frame's length in lines is the period, blanking included -- four times the mode's in
 * the usual mode of the kernel's step 6 -- while what IFE's write master spends on the frame is its
 * active lines, which is what the stamp at the end of the readout is late by.
 */
static uint64_t
frame_readout(const struct hakios_camera_frame *f)
{
	if (f->height == 0 || f->line_ns == 0) {
		return 0;
	}
	return frame_ticks((uint64_t)f->height * f->line_ns);
}

/*
 * The frame's presentation time (vayu_cam_rec_fix=1; see the top comment). The kernel stamps a frame
 * when IFE's write master is done with it (its session loop's mach_absolute_time() once the done bit
 * is seen): the end of the frame's readout, while a sample buffer's time is when the frame's light was
 * caught and the movie's sound is stamped at the microphone on the same clock. So the readout is
 * taken off (the frame's start) and the frames are rebuilt on the sensor's period -- monotonic, every
 * next one a whole number of periods after the last, so that the movie's sample durations are even and
 * the kernel's 2 ms poll of the done bit does not show in them -- with a gap of whole periods where
 * the kernel dropped a frame. The period is the mode's own and never changes once the session is up:
 * AE writes the exposure and the gain only (0x0202/0x0204), never the frame's length. A gap of more
 * than four periods (another session, the stills mode's frames) starts the timeline again at the
 * frame's own stamp.
 */
static uint64_t
frame_time(struct stream *s, const struct hakios_camera_frame *f)
{
	uint64_t period, readout, start, last;
	int64_t n;

	if (!s->rec_fix) {
		return f->time;
	}
	period = frame_period(f);
	readout = frame_readout(f);
	if (period == 0 || readout == 0 || f->time < readout) {
		return f->time;
	}
	start = f->time - readout;
	if (s->iris_fix) {
		/* f38 iris_fix: monotonic + drift-bounded PTS so video, still, and audio stay aligned */
		uint64_t synced = iris_fix_pts_sync(&s->iris_pts, start, period, s->recording || s->iris_movie);
		s->rec_have = true;
		s->rec_last = synced;
		return synced;
	}
	last = s->rec_last;
	if (!s->rec_have || start + 4 * period < last || (start > last + 4 * period && !(s->recording || s->iris_movie))) {
		s->rec_have = true;
		s->rec_last = start;
		if (!s->rec_said) {
			s->rec_said = true;
			/* (the phone run's check: the stamp is this far after the frame's start, and frames come this often) */
			say("the movie's time: the kernel's stamp %.2f ms after the frame's start (%u lines of %u ns), a frame "
			    "every %.2f ms (%u lines)", (double)f->height * f->line_ns / 1e6, f->height, f->line_ns,
			    (double)f->frame_lines * f->line_ns / 1e6, f->frame_lines);
		}
		return start;
	}
	/* how many of the frames' periods are between the timeline and this frame, to the nearest one */
	n = ((int64_t)start - (int64_t)last + (int64_t)(period / 2)) / (int64_t)period;
	if (n < 1) {
		n = 1;
	}
	s->rec_last = last + (uint64_t)n * period;
	return s->rec_last;
}

/* the frame's metadata, as H10ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st, CFStringRef port,
    uint64_t pts)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = (CFMutableDictionaryRef)new_dict();
	md_put(m, MD_PORT, CFRetain(port));
	md_put(m, MD_PTS, CMTimeCopyAsDictionary(CMClockMakeHostTimeFromSystemUnits(pts), NULL));
	md_put(m, MD_EXPOSURE, number_f(exposure));
	md_put(m, MD_AGC, number_i((int64_t)(analog * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN, number_i((int64_t)(isp->digital * 256 + 0.5)));
	md_put(m, MD_SENSOR_DGAIN, number_i(256));
	md_put(m, MD_ISO_BASE, number_f(32));
	md_put(m, MD_FRAME_RATE, number_f(fps));
	md_put(m, MD_LUX, number_i((int64_t)(lux + 0.5)));
	md_put(m, MD_SNR, number_f(40 - 10 * log10(total < 1 ? 1 : total)));
	md_put(m, MD_AF_STATUS, number_i(0));
	md_put(m, MD_FOCUSING, number_i(0));
	md_put(m, MD_AE_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AE_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AWB_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AWB_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AF_LOCKED, CFRetain(kCFBooleanFalse));
	/*
	 * The zoom the picture was made with: the source node takes it for what the ISP applied
	 * (-[BWMultiStreamCameraSourceNode _ispAppliedZoomFactorFromSampleBufferMetadataDictionary:outputIndex:])
	 * and would make up the rest of what was asked for itself; without it, a zoomed preview stood still.
	 */
	md_put(m, MD_ZOOM, number_f(isp->zoom));
	return m;
}

static void
deliver(struct stream *s, struct output *out, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata, uint64_t pts, const struct isp_stats *st, float lux, float cct)
{
	CVPixelBufferRef pb = output_buffer(out);
	uint32_t pf, width, height;
	bool still;

	if (pb == NULL) {
		return;
	}
	pf = CVPixelBufferGetPixelFormatType(pb);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	if (width == 0 || height == 0 || (pf != PF_420F && pf != PF_420V && pf != PF_BGRA)) {
		if (out->delivered == 0 && out->said_shape == false) {
			out->said_shape = true;
			say("%s: %ux%u %c%c%c%c buffers are not for this ISP", out->name, width, height, pf >> 24, pf >> 16 & 255,
			    pf >> 8 & 255, pf & 255);
		}
		CVPixelBufferRelease(pb);
		return;
	}
	still = strcmp(out->name, "StillImage") == 0 && pf != PF_BGRA;
	/*
	 * The photograph is heavy (every pixel of the sensor, then spec L's noise reduction, local contrast
	 * and sharpening) and it used to be made here, on the thread that reads the frames: the preview stood
	 * still for it. It is copied out (the kernel's buffer is read into again at once) and made on the
	 * capture queue, this thread already reading the next frame. cam_still_async=0 makes it here again.
	 */
	if (still && s->still_async && still_capture(s, out, isp, f, raw, metadata, pb, pts, pf, width, height, st, lux, cct,
	    NULL, (uint8_t *)(void *)raw - f->header_bytes)) {
		return;
	}
	{
		static uint64_t lock_err;
		size_t stride = CVPixelBufferGetBytesPerRow(pb);
		size_t total_bytes = CVPixelBufferGetDataSize(pb);
		CVReturn locked = CVPixelBufferLockBaseAddress(pb, 0);
		bool ok_ptrs = locked == kCVReturnSuccess &&
		    (pf == PF_BGRA ? CVPixelBufferGetBaseAddress(pb) != NULL :
		     (CVPixelBufferGetBaseAddressOfPlane(pb, 0) != NULL && CVPixelBufferGetBaseAddressOfPlane(pb, 1) != NULL));

		if (!ok_ptrs) {
			if (locked == kCVReturnSuccess) {
				CVPixelBufferUnlockBaseAddress(pb, 0);
			}
			CVPixelBufferRelease(pb);
			if (lock_err++ % 300 == 0) {
				say("%s: %ux%u %c%c%c%c lock/base failed (%d)", out->name, width, height,
				    pf >> 24, pf >> 16 & 255, pf >> 8 & 255, pf & 255, (int)locked);
			}
			return;
		}
		crumb("deliver: rendering");
		{
			struct render_job job = { isp, f, raw, pb, pf, width, height, s->pieces, still, s->render_pool,
			    s->split_big, s->split_slow };
			uint64_t began = mach_absolute_time();
			bool unlock_render = s->pro_isp && !still;

			/* f38 pro_isp: do not hold s->lock across preview render so shutter tap is never blocked */
			if (unlock_render) pthread_mutex_unlock(&s->lock);
			dispatch_apply_f(job.pieces, s->render_queue != NULL ? s->render_queue :
			    dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &job, render_piece);
			if (unlock_render) pthread_mutex_lock(&s->lock);
			{
				static mach_timebase_info_data_t tb;
				double ms;

				if (tb.denom == 0) {
					mach_timebase_info(&tb);
				}
				ms = (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6;
				out->rendered++;
				if (job.still) {
					struct isp_still_timing timing;

					isp_take_still_timing(&timing);
					say("%s: %ux%u made of every pixel in %.0f ms (on %u thr: conv %.1f, NR %.1f, sharp %.1f, lcon %.1f, skin %.1f)",
					    out->name, width, height, ms, timing.threads, timing.conv_ms, timing.nr_ms,
					    timing.sharpen_ms, timing.lcon_ms, timing.skin_ms);
				} else if (out->rendered % 100 == 0) {
					say("%s: %ux%u made in %.1f ms (the %lluth picture)", out->name, width, height, ms,
					    (unsigned long long)out->rendered);
				}
			}
		}
		/* f42_02_preview_diag: log st.mean[1], exposure_lines, gain, y[0..3] on first 3 preview frames */
		if (!still && vayu_f42_cfg_get()->preview_diag && vayu_f42_preview_diag_should_log(out->rendered)) {
			unsigned y0 = 0, y1 = 0, y2 = 0, y3 = 0, yc = 0;
			if (pf == PF_BGRA) {
				const uint8_t *bp = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
				if (bp != NULL && width >= 4) {
					y0 = bp[0]; y1 = bp[1]; y2 = bp[2]; y3 = bp[3];
					yc = bp[(size_t)(height / 2) * stride + (size_t)(width / 2) * 4u + 1u];
				}
			} else {
				const uint8_t *yp = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
				size_t ystr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
				if (yp != NULL && width >= 4 && ystr >= width) {
					y0 = yp[0]; y1 = yp[1]; y2 = yp[2]; y3 = yp[3];
					yc = yp[(size_t)(height / 2) * ystr + (size_t)(width / 2)];
				}
			}
			say("vayu_cam_05x_f42: preview#%llu (%s s%u %ux%u->%ux%u): st.mean[1]=%.1f exposure_lines=%u gain=%u/%u y[0..3]=%u,%u,%u,%u center=%u",
			    (unsigned long long)out->rendered, out->name, f->sensor, f->width, f->height, width, height,
			    st != NULL ? st->mean[1] : -1.0, f->exposure_lines, f->gain, f->gain_unity, y0, y1, y2, y3, yc);
		}
		CVPixelBufferUnlockBaseAddress(pb, 0);

		/* Release s->lock across the graph callback to prevent deadlock if the graph queries properties. */
		void *handler = out->handler != NULL ? Block_copy(out->handler) : NULL;
		pthread_mutex_unlock(&s->lock);
		crumb("deliver: hand_over");
		hand_over(pb, metadata, pts, handler);
		crumb("deliver: returned");
		if (handler != NULL) {
			Block_release(handler);
		}
		pthread_mutex_lock(&s->lock);

		if (strcmp(out->name, "StillImage") != 0) {
			if (out->held[out->held_next] != NULL) {
				CVPixelBufferRelease(out->held[out->held_next]);
			}
			out->held[out->held_next] = pb;
			out->held_next = (out->held_next + 1) % HELD;
		} else {
			CVPixelBufferRelease(pb);
		}
		if (out->delivered++ == 0) {
			say("%s: the first picture given (%ux%u %c%c%c%c, stride %zu, bytes %zu, iosurf %s)",
			    out->name, width, height, pf >> 24, pf >> 16 & 255, pf >> 8 & 255, pf & 255,
			    stride, total_bytes, CVPixelBufferGetIOSurface(pb) != NULL ? "yes" : "no");
		}
	}
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct hakios_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

/*
 * The light's colour temperature: where the white balance is on the line of the tuning's reference
 * lights; without them, guessed from how much more the blue is raised than the red, by what is typical of a phone's sensor --
 * blue's gain over red's about 0.8 in daylight (6500 K), 1.3 under a fluorescent tube (4000 K), 2 under
 * a filament lamp (2850 K) -- between those on the logarithm of the ratio, and no further.
 */
static float
colour_temperature(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;     /* (by the tuning's reference lights) */
	}

	if (r <= ratio[0]) {
		return kelvin[0];
	}
	for (int i = 1; i < 3; i++) {
		if (r <= ratio[i]) {
			float t = logf(r / ratio[i - 1]) / logf(ratio[i] / ratio[i - 1]);

			return kelvin[i - 1] + t * (kelvin[i] - kelvin[i - 1]);
		}
	}
	return kelvin[2];
}

/*
 * Focus, where the camera has a lens motor (the frames' focus is a position, not HAKIOS_CAMERA_NO_FOCUS:
 * the wide camera's): by contrast, as there is nothing else to go by -- the sensor's phase-detection
 * pixels are not read. A search climbs from where the lens is: a step of AF_STEP one way, on that way
 * while the middle of the picture gets sharper, back the other way if the first step was not, until
 * two steps in a row are less sharp than the sharpest (or the travel, AF_NEAR to AF_FAR, ends); then
 * around the sharpest in steps of AF_FINE, and there it stays. Each place is measured two frames after
 * the lens was told to go there (it settles in less than one). The lens is only ever moved a step at a
 * time: thrown across its travel it knocked, audibly, against its stop at 0. In focus, it stays until
 * the middle has been a good deal less sharp or quite differently lit for a second, and then until
 * the picture has kept still for a third of one: no searching while the phone is being moved.
 * A focus asked for (a tap: AutoFocusNow, on the window AFWindowParams gave) sweeps instead: the
 * lens is walked to the nearer end of its travel, then measured towards the other in steps of
 * AF_STEP until it is past the sharpest (two steps in a row well under it), then around the sharpest
 * -- it finds what was tapped however far out of focus it was, where the climb gave up on the flat
 * of the curve.
 */
enum { AF_WATCH, AF_STEADY, AF_CLIMB, AF_SWEEP, AF_FINE_SEARCH, AF_SETTLE };
#define AF_NEAR         16              /* (off the stop at 0) */
#define AF_FAR          768             /* (its module file's actuator region goes to 700; near 1023 the PM8008i's LDO5 said over-current) */
#define AF_STEP         48
#define AF_FINE         12

struct af {
	int             state;
	uint32_t        at, target;     /* where the lens was told to go; where it is going a step at a time */
	unsigned        wait;           /* frames before the next measurement */
	int             way;            /* +1 nearer, -1 further */
	bool            turned;
	unsigned        worse;          /* steps in a row less sharp than the sharpest */
	uint32_t        start, best, fine_to;
	float           best_sharpness;
	float           sharpness, level;       /* in focus: the middle's, to watch */
	float           last_sharpness, last_level;
	unsigned        unlike, steady, steps;
	bool            now;            /* asked for: no waiting for the picture to keep still */
	bool            sweep;          /* ... and the whole travel measured */
	float           sum_sharpness, sum_level;
	unsigned        measured;
	uint32_t        step;           /* the step of the travel: AF_STEP, or AF_FINE in a recording (vayu_cam_rec_af=1) */
	bool            patient;        /* a movie is being written: a longer look at the scene before a search */
	unsigned        hold;           /* frames a photograph waits for the lens to settle after af_snap() */
	unsigned        verify;         /* shutter nudge: watch scene tighter for a few frames */
	float           fine_val[12];   /* fine search samples for parabolic peak interpolation */
	uint32_t        fine_pos[12];
	unsigned        fine_n;
};

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS };
	uint32_t step = af->step != 0 ? af->step : AF_STEP;

	af->target = target < AF_NEAR ? AF_NEAR : target > AF_FAR ? AF_FAR : target;
	c.a = af->at < af->target ? (af->target - af->at > step ? af->at + step : af->target) :
	    (af->at - af->target > step ? af->at - step : af->target);
	af->at = c.a;
	/*
	 * The lens settles in a few milliseconds; what is spoilt is the frame being exposed while it moved
	 * (written at a frame's end, the next one's exposure has begun): one frame let go by before a
	 * measurement, none on the way.
	 */
	af->wait = af->at == af->target ? 1 : 0;
	af->steps++;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	(void)write(device, &c, sizeof(c));
}

static void
af_snap(int device, struct af *af, uint32_t target)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS };

	af->at = af->target = target < AF_NEAR ? AF_NEAR : target > AF_FAR ? AF_FAR : target;
	c.a = af->at;
	af->wait = 2;
	(void)write(device, &c, sizeof(c));
}

static uint32_t
af_peak_at(const struct af *af)
{
	unsigned i = 0;
	float a, b, c, den, d;
	int at, lo, hi;

	if (af->fine_n == 0) {
		return af->at;
	}
	for (unsigned k = 1; k < af->fine_n; k++) {
		if (af->fine_val[k] > af->fine_val[i]) {
			i = k;
		}
	}
	if (i == 0 || i + 1 >= af->fine_n) {
		return af->fine_pos[i];
	}
	a = af->fine_val[i - 1];
	b = af->fine_val[i];
	c = af->fine_val[i + 1];
	den = a - 2 * b + c;
	if (!(den < 0)) {
		return af->fine_pos[i];
	}
	d = 0.5f * (a - c) / den;
	d = d > 0.5f ? 0.5f : d < -0.5f ? -0.5f : d;
	at = (int)af->fine_pos[i] + (int)(d * AF_FINE + (d >= 0 ? 0.5f : -0.5f));
	lo = (int)af->fine_pos[i] - AF_FINE;
	hi = (int)af->fine_pos[i] + AF_FINE;
	lo = lo < AF_NEAR ? AF_NEAR : lo;
	hi = hi > AF_FAR ? AF_FAR : hi;
	return (uint32_t)(at < lo ? lo : at > hi ? hi : at);
}

static void
af_frame(int device, struct af *af, const struct hakios_camera_frame *f, const uint8_t *raw, const float window[4], bool locked)
{
	float level, sharpness;
	float like = af->verify > 0 ? 0.8f : 0.6f;
	unsigned needed = f->gain >= 16 * f->gain_unity ? 2 : 1;      /* (in the dark, two frames to a measurement) */
	uint32_t step = af->step != 0 ? af->step : AF_STEP;

	if (af->verify > 0) {
		af->verify--;
	}
	if (af->hold > 0) {
		af->hold--;
	}

	if (f->focus == HAKIOS_CAMERA_NO_FOCUS) {
		return;
	}
	if (af->at == 0 && af->target == 0) {
		af->at = af->target = f->focus;         /* (where the kernel put it) */
	}
	if (af->wait > 0) {
		af->wait--;
		return;
	}
	if (af->at != af->target) {
		af_go(device, af, af->target);          /* (the next step of a longer way) */
		return;
	}
	sharpness = isp_sharpness(f, raw, window[0], window[1], window[2], window[3], &level);
	af->sum_sharpness += sharpness;
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	sharpness = af->sum_sharpness / af->measured;
	level = af->sum_level / af->measured;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	switch (af->state) {
	case AF_WATCH:
		if (locked || (af->sharpness > 0 && sharpness > af->sharpness * like && level > af->level * 0.7f &&
		    level < af->level * 1.4f)) {
			af->unlike = 0;
			return;
		}
		/* (a movie's scene is watched longer: a search in it moves the lens, and the movie shows it) */
		if (af->sharpness > 0 && ++af->unlike < (af->patient ? 45u : 30u)) {
			return;
		}
		af->state = AF_STEADY;
		af->steady = 0;
		af->last_sharpness = sharpness;
		af->last_level = level;
		return;
	case AF_STEADY:
		if (fabsf(sharpness - af->last_sharpness) < 0.15f * af->last_sharpness && fabsf(level - af->last_level) < 0.1f * af->last_level) {
			af->steady++;
		} else {
			af->steady = 0;
		}
		af->last_sharpness = sharpness;
		af->last_level = level;
		if (af->steady < (af->patient ? 18u : 10u) && !af->now) {
			return;
		}
		af->now = false;
		if (af->sweep) {
			af->sweep = false;
			af->state = AF_SWEEP;
			af->best_sharpness = -1;
			af->worse = 0;
			af->steps = 0;
			af->way = af->at - AF_NEAR < AF_FAR - af->at ? 1 : -1;
			af_go(device, af, af->way > 0 ? AF_NEAR : AF_FAR);     /* (walked there a step at a time) */
			return;
		}
		af->state = AF_CLIMB;
		af->best = af->start = af->at;
		af->best_sharpness = sharpness;
		af->way = af->at + step > AF_FAR ? -1 : 1;
		af->turned = false;
		af->worse = 0;
		af->steps = 0;
		af_go(device, af, (uint32_t)((int)af->at + af->way * (int)step));
		return;
	case AF_CLIMB: {
		int next = (int)af->at + af->way * (int)step;
		bool end = next < AF_NEAR || next > AF_FAR;

		if (sharpness > af->best_sharpness * 1.02f) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else {
			af->worse++;
		}
		if (af->worse < 2 && !end) {
			af_go(device, af, (uint32_t)next);
			return;
		}
		next = (int)af->best - af->way * (int)step;
		if (!af->turned && af->best == af->start && next >= AF_NEAR && next <= AF_FAR) {
			/* not sharper that way at all: the other way, from where it started */
			af->turned = true;
			af->way = -af->way;
			af->worse = 0;
			af_go(device, af, (uint32_t)next);
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + step > AF_FAR ? AF_FAR : af->best + step;
		af->fine_n = 0;
		af_go(device, af, af->best > step + AF_NEAR ? af->best - step : AF_NEAR);
		return;
	}
	case AF_SWEEP:
		say("focus: sweep: %u %.4f", af->at, sharpness);
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else if (sharpness < af->best_sharpness * 0.85f) {
			af->worse++;
		}
		if (af->worse < 2 && (int)af->at + af->way * (int)step >= AF_NEAR && (int)af->at + af->way * (int)step <= AF_FAR) {
			af_go(device, af, (uint32_t)((int)af->at + af->way * (int)step));
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + step > AF_FAR ? AF_FAR : af->best + step;
		af->fine_n = 0;
		af_go(device, af, af->best > step + AF_NEAR ? af->best - step : AF_NEAR);
		return;
	case AF_FINE_SEARCH:
		if (af->fine_n < sizeof(af->fine_val) / sizeof(af->fine_val[0])) {
			af->fine_pos[af->fine_n] = af->at;
			af->fine_val[af->fine_n] = sharpness;
			af->fine_n++;
		}
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
		}
		if (af->at + AF_FINE <= af->fine_to) {
			af_go(device, af, af->at + AF_FINE);
			return;
		}
		af->state = AF_SETTLE;
		af->best = af_peak_at(af);
		af_go(device, af, af->best);
		return;
	case AF_SETTLE:
		af->state = AF_WATCH;
		af->sharpness = sharpness;
		af->level = level;
		af->unlike = 0;
		say("focus: the lens at %u after %u moves (sharpness %.3f)", af->at, af->steps, sharpness);
		return;
	}
}

/* a boot-argument's number (cam_nr=..., cam_sharp=...), or what it was without it */
static float
boot_number(const char *arguments, const char *name, float fallback)
{
	const char *at = strstr(arguments, name);
	char *end;
	float v;

	if (at == NULL) {
		return fallback;
	}
	v = strtof(at + strlen(name), &end);
	return end == at + strlen(name) ? fallback : v;
}

/* ---- the stills mode's handshake: its constants, the ask, and whether the photograph can be given ------ */

#define CAM_ASK_EVERY_MS        3000    /* (a mismatch this long after the ask is a stall, not a slow bring-up: ask again) */
#define CAM_STILL_GRACE_MS      500     /* (a usual-mode frame this long after the stills ask: the kernel has no such mode) */

enum { FRAME_MODE_NONE = -1, FRAME_MODE_USUAL = 0, FRAME_MODE_STILLS = 1 };

/*
 * The fast paths' boot arguments: cam_preview_half=0 (the preview's full-resolution debayer, the way it
 * was), cam_neon=0 (the scalar inner loops), cam_still_async=0 (the photograph on the frame's thread, as
 * it was), cam_pieces=N (8). All of them on but the last's default, which is the 8 pieces this made
 * pictures in before. The stills handshake's: cam_still_mode=0 (photographs from the preview's frames, the
 * way they were before the kernel had a stills mode), cam_still_settle=N (2 stills-mode frames dropped
 * before the photograph), cam_still_preview=1 (the preview served from the stills mode's frames too).
 * And the pictures': the stills' look, which is vayu's (cam_tone=0 turns it off, and cam_nr=, cam_sharp=,
 * cam_lcon=, cam_vib= change its fields), and the two pipelines that are off unless their own argument is
 * given: cam_beauty=1 (the skin-aware white balance, the exposure that settles, the skin smoothing, the
 * halo-free sharpening, the colour denoise; camera_isp.c's isp_set_beauty()) and cam_hdr=1 (a photograph
 * made of cam_hdr_frames=3 frames of the stills mode, merged; isp_set_hdr()).
 * The movie's: vayu_cam_rec_fix=1 (the frames' times rebuilt on the sensor's period, for a movie that
 * keeps time with its sound), vayu_cam_rec_af=1 (the lens's fine steps and patience in a recording),
 * vayu_cam_torch_sync=1 (the movie's light, held through the kernel's HAKIOS_TORCH_SYNC). All of them
 * 0 by default: without them the frames' times are the kernel's stamps, the search is the one it was,
 * and TorchLevel goes to the flashlight's node as it did.
 */
static void
load_fast(struct isp *isp, struct stream *s)
{
	static int said;
	char arguments[4096] = "";
	size_t size = sizeof(arguments) - 1;
	struct isp_fast fast = { true, true };
	struct isp_look vayu_look;
	struct isp_hdr hdr;
	int pieces = 8, async = 1, settle = 2, stills = 1, still_preview = 0, frames = 3;
	int rec_fix = 0, rec_af = 0, torch_sync = 0, still_wait = 350, render_pool = 0, still_in_movie = 0;
	int fast_still = 0, still_keep = 0, split_big = 5, split_slow = 3;
	int still_long = 0, still_lines = 7581, ae_mode = 0, hdr_bracket = 0, hdr_ms = 400, still_af = 0;
	int still_max_ms = 33, still_af_ms = 1200;
	int style = 0, style_given = 0, style_lut = 0, cam_f15v = 0;
	float style_strength = 1.0f;
	float ae_gain_pref = 4.0f;
	bool vayu = false, tone = false, beauty = false, hdr_on = false, look_arg = false;
	bool g_mhc = false, g_knee = false, g_sb = false, g_cnr = false, g_warm = false;

	memset(&vayu_look, 0, sizeof(vayu_look));
	memset(&hdr, 0, sizeof(hdr));
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		vayu = strstr(arguments, "vayu_camera=") != NULL;
		fast.preview_half = boot_number(arguments, "cam_preview_half=", 1) != 0;
		fast.neon = boot_number(arguments, "cam_neon=", 1) != 0;
		async = boot_number(arguments, "cam_still_async=", 1) != 0;
		pieces = (int)boot_number(arguments, "cam_pieces=", 8);
		int cam_f15_val = (int)boot_number(arguments, "vayu_cam_f15=", 0);
		int cam_f15 = cam_f15_val != 0;
		cam_f15v = cam_f15_val >= 2;
		stills = boot_number(arguments, "cam_still_mode=", 1) != 0;
		settle = (int)boot_number(arguments, "cam_still_settle=", cam_f15 ? 3 : 2);
		still_wait = (int)boot_number(arguments, "cam_still_wait_ms=", 350);
		still_preview = boot_number(arguments, "cam_still_preview=", cam_f15) != 0;
		{
			int b = (int)boot_number(arguments, "cam_beauty=", cam_f15v ? 2 : 0);
			beauty = b == 1 || (b == 2 && s->camera != NULL && s->camera->sensor == 2);
		}
		/*
		 * cam_style=0 (default: no style, the pictures as they were), 1..9 for the nine photographic
		 * styles of camera_style.h; cam_style_strength= (1: the preset's own), cam_style_lut=1 (the cube
		 * instead of the tables: the same look, four times the cost, for the tests and the GPU's use).
		 */
		style = (int)boot_number(arguments, "cam_style=", cam_f15v ? 1 : 0);
		style_given = style > 0;
		style_strength = boot_number(arguments, "cam_style_strength=", 1.0f);
		style_lut = boot_number(arguments, "cam_style_lut=", 0) != 0;
		hdr_on = boot_number(arguments, "cam_hdr=", 0) != 0;
		frames = (int)boot_number(arguments, "cam_hdr_frames=", 3);
		rec_fix = boot_number(arguments, "vayu_cam_rec_fix=", cam_f15v) != 0;
		rec_af = boot_number(arguments, "vayu_cam_rec_af=", 0) != 0;
		torch_sync = boot_number(arguments, "vayu_cam_torch_sync=", 0) != 0;
		still_in_movie = boot_number(arguments, "vayu_cam_still_in_movie=", cam_f15v) != 0;
		render_pool = boot_number(arguments, "cam_render_pool=", cam_f15) != 0;
		fast_still = boot_number(arguments, "cam_fast_still=", cam_f15v) != 0;
		still_keep = boot_number(arguments, "cam_still_keep=", cam_f15v) != 0;
		split_big = (int)boot_number(arguments, "cam_split_big=", cam_f15v ? 17 : 5);
		split_slow = (int)boot_number(arguments, "cam_split_slow=", 3);
		still_long = boot_number(arguments, "cam_still_long=", cam_f15) != 0;
		still_lines = (int)boot_number(arguments, "cam_still_lines=", 7581);
		ae_mode = boot_number(arguments, "cam_ae_mode=", cam_f15) != 0;
		ae_gain_pref = boot_number(arguments, "cam_ae_gain_pref=", 4.0f);
		hdr_bracket = boot_number(arguments, "cam_hdr_bracket=", 0) != 0;
		hdr_ms = (int)boot_number(arguments, "cam_hdr_ms=", 400);
		still_af = boot_number(arguments, "cam_still_af=", cam_f15 ? 1 : 0) != 0;
		still_max_ms = (int)boot_number(arguments, "cam_still_max_ms=", 33);
		still_af_ms = (int)boot_number(arguments, "cam_still_af_ms=", 1500);
		int gcam = boot_number(arguments, "cam_gcam=", cam_f15) != 0;
		g_mhc = boot_number(arguments, "cam_mhc=", gcam) != 0;
		g_knee = boot_number(arguments, "cam_knee=", gcam) != 0;
		g_sb = boot_number(arguments, "cam_signed_black=", gcam) != 0;
		g_cnr = boot_number(arguments, "cam_cnr=", gcam) != 0;
		g_warm = boot_number(arguments, "cam_warm_awb=", gcam) != 0;
	}
	pieces = pieces < 1 ? 1 : pieces > 32 ? 32 : pieces;
	settle = settle < 0 ? 0 : settle > 10 ? 10 : settle;
	still_wait = still_wait < 0 ? 0 : still_wait > 2000 ? 2000 : still_wait;
	frames = frames < 2 ? 2 : frames > ISP_HDR_FRAMES ? ISP_HDR_FRAMES : frames;
	fast.still_fixed = fast_still != 0;
	isp_set_fast(isp, &fast);
	s->pieces = (uint32_t)pieces;
	s->render_pool = render_pool != 0;
	s->still_fast = fast_still != 0;
	s->still_no_copy = fast_still != 0;
	s->still_keep = still_keep != 0;
	s->still_took_buffer = false;
	s->split_big = (uint32_t)(split_big < 1 ? 1 : split_big > 64 ? 64 : split_big);
	s->split_slow = (uint32_t)(split_slow < 1 ? 1 : split_slow > 64 ? 64 : split_slow);
	if (s->render_pool || fast_still != 0) {
		/*
		 * A queue of the stream's own rather than the global one: the pieces of a photograph are eight
		 * long blocks, and on the global queue they are made to share the process's pool with the
		 * preview's and the encoder's -- dispatch_apply() on it hands out as many at once as the process
		 * already has threads, not as many as the processor has cores. The interactive class when the
		 * photographs are the fast set: they are what a shutter waits for, and the preview's own blocks
		 * are at that class too (deliver(), USER_INTERACTIVE), so a photograph is not the picture that
		 * waits for the preview.
		 */
		if (s->render_queue == NULL) {
			s->render_queue = dispatch_queue_create("hakios-camera-render",
			    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT,
			    fast_still != 0 ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_USER_INITIATED, 0));
		}
	}
	s->still_async = async != 0 && s->still_queue != NULL;
	colour_attachments = boot_number(arguments, "cam_color_att=", 1) != 0;
	s->still_ok = stills != 0;
	s->still_settle = (uint32_t)settle;
	s->still_wait_ms = (uint32_t)still_wait;
	s->stills_asked_at = 0;
	s->still_preview = still_preview != 0;
	s->beauty = beauty;
	s->hdr = hdr_on;
	s->hdr_frames = (uint32_t)frames;
	s->hdr_ms = (uint32_t)(hdr_ms > 100 ? hdr_ms : 400);
	s->still_long = still_long != 0;
	s->still_lines = (uint32_t)(still_lines > 500 ? still_lines : 7581);
	s->ae_mode = ae_mode != 0;
	s->ae_gain_pref = ae_gain_pref > 1.0f ? ae_gain_pref : 4.0f;
	s->hdr_bracket = hdr_bracket != 0;
	s->still_af = still_af != 0;
	s->gcam_mhc = g_mhc; s->gcam_knee = g_knee; s->gcam_signed_black = g_sb; s->gcam_cnr = g_cnr; s->gcam_warm_awb = g_warm;
	s->frame_mode = FRAME_MODE_NONE;
	s->mode_asked = FRAME_MODE_NONE;
	tone = vayu && strstr(arguments, "cam_tone=0") == NULL;
	look_arg = strstr(arguments, "cam_nr=") != NULL || strstr(arguments, "cam_sharp=") != NULL ||
	    strstr(arguments, "cam_lcon=") != NULL || strstr(arguments, "cam_vib=") != NULL;
	if (tone || look_arg) {
		vayu_look.nr = boot_number(arguments, "cam_nr=", 1);
		vayu_look.sharpen = boot_number(arguments, "cam_sharp=", 1);
		vayu_look.lcon = boot_number(arguments, "cam_lcon=", beauty ? 0.22f : 0.15f);
		vayu_look.vibrance = boot_number(arguments, "cam_vib=", beauty ? 0.30f : 0.25f);
		vayu_look.rolloff = 1.0f;
		vayu_look.preview_sharp = boot_number(arguments, "cam_sharp_preview=",
		    vayu_look.sharpen > 0 ? (beauty ? 0.5f : 0.45f) : 0);
		if (tone) {
			isp_set_tone(isp, beauty ? 0.35f : 0.3f, beauty ? 1.10f : 1.15f);
		} else {
			isp_set_tone(isp, 0, 1);
		}
		isp_set_look(isp, &vayu_look);
	}
	isp_set_beauty(isp, beauty);
	isp_set_gcam(isp, g_mhc, g_knee, g_sb, g_cnr, g_warm);
	if (style_given) {
		isp_set_style(isp, style - 1, style_strength, style_lut != 0);
	}
	/*
	 * (f15u: the GCam/iPhone stages of bsd/dev/camera_isp_gcam.c, each behind its own argument and all of
	 * them off without it -- cam_raw=1 the RAW domain's hot pixels and Gr/Gb, cam_merge=1 the burst,
	 * cam_mhc_still=1 the stills' 5x5 demosaic, cam_lsc_iso=1 the corners and the matrix at high gain,
	 * cam_nr_fast=1 the banded NEON luma NR in place of the look's, cam_style=N a style.)
	 */
	isp_gcam_style_boot(isp, arguments);
	isp->raw_knobs.hot = (boot_number(arguments, "cam_raw=", cam_f15v) != 0) ? 1.0f : 0;
	isp->raw_knobs.dead = isp->raw_knobs.hot;
	isp->raw_knobs.grgb = isp->raw_knobs.hot > 0 ? 1.0f : 0;
	isp->raw_knobs.sigma = 3.0f;
	isp->merge.frames = 0;          /* f15y: cam_merge=1 raises to 3 below */
	isp->merge.ghost = 0.125f;
	isp->merge.align = true;
	isp->mhc_still = boot_number(arguments, "cam_mhc_still=", cam_f15v) != 0;
	isp->lsc_iso = boot_number(arguments, "cam_lsc_iso=", cam_f15v) != 0;
	if (boot_number(arguments, "cam_nr_fast=", cam_f15v) != 0) {
		isp->nr_fast = true;
		/* (the banded pass does the noise reduction and the sharpening both, on the finished picture) */
		isp->look.nr = 0;
		isp->look.sharpen = 0;
	}
	isp->ae_mode = s->ae_mode;
	isp->ae_gain_pref = s->ae_gain_pref;
	hdr.tone = 0.8f;
	hdr.shadows = 0.35f;
	hdr.highlights = 0.7f;
	isp_set_hdr(isp, hdr_on ? &hdr : NULL);
	s->rec_fix = rec_fix != 0;
	s->rec_have = false;
	s->rec_said = false;
	s->recording = false;
	s->rec_af = rec_af != 0;
	s->torch_sync = torch_sync != 0;
	s->still_in_movie = still_in_movie != 0;
	s->iris_movie = iris_capable;
	s->merge = boot_number(arguments, "cam_merge=", 0) != 0;
	if (s->merge) {
		int mf = (int)boot_number(arguments, "cam_merge_frames=", 3);
		isp->merge.frames = (uint32_t)(mf < 2 ? 2 : mf > ISP_HDR_FRAMES ? ISP_HDR_FRAMES : mf);
		if (s->hdr_frames < isp->merge.frames) s->hdr_frames = isp->merge.frames;
		s->hdr_ms = 250;
	}
	/* f21: fast still no-copy is only safe for single-frame stills (not multi-frame merge/HDR) */
	if (s->merge || s->hdr) {
		s->still_no_copy = false;
	}
	if (boot_number(arguments, "vayu_cam_look=", 0) != 0) {
		isp_set_natural_look(isp, true);
		say("vayu_cam_look=1: natural iPhone/GCam look active (contrast=0.24 sat=1.09 vib=0.15 rolloff=0.85 nr_fast=%d)",
		    isp->nr_fast ? 1 : 0);
	}
	{
		struct cam_f38_cfg f38;
		uint32_t sid = s->camera != NULL ? s->camera->sensor : 1u;
		cam_f38_boot_parse(arguments, &f38);
		isp_f38_boot(isp, arguments, sid);
		s->pro_isp = f38.pro_isp;
		s->iris_fix = f38.iris_fix;
		memset(&s->iris_pts, 0, sizeof(s->iris_pts));
		if (f38.pro_isp) {
			isp->nr_fast = true;
			isp->look.nr = 0;
			isp->look.sharpen = 0;
			if (isp->look.lcon <= 0) isp->look.lcon = 0.12f;
			if (isp->look.vibrance <= 0) isp->look.vibrance = 0.16f;
			if (isp->look.rolloff <= 0) isp->look.rolloff = 0.90f;
			if (still_af_ms > 400) still_af_ms = 400;
			/* Single-frame daylight fast path can safely use zero-copy buffer handoff even with cam_merge=1 */
			if (s->still_fast && !s->hdr) s->still_no_copy = true;
			if (s->render_queue == NULL) {
				s->render_queue = dispatch_queue_create("hakios-camera-render",
				    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT,
				    QOS_CLASS_USER_INTERACTIVE, 0));
			}
		}
		if (f38.iris_fix && s->iris_movie) {
			/* Keep sensor streaming continuously in stills/preview mode to avoid Live Photo PTS gaps */
			s->still_preview = true;
			s->still_keep = true;
		}
		if (f38.pro_isp || f38.antiband_hz != 0 || f38.scurve || f38.iris_fix) {
			say("f38 ISP/LivePhoto: pro_isp=%d antiband=%dHz scurve=%d iris_fix=%d (sensor %u)",
			    f38.pro_isp ? 1 : 0, f38.antiband_hz, f38.scurve ? 1 : 0, f38.iris_fix ? 1 : 0, sid);
		}
	}
	s->still_max_ms = (uint32_t)(still_max_ms > 0 ? (still_max_ms > 100 ? 100 : still_max_ms) : 0);
	s->still_af_ms = (uint32_t)(still_af_ms > 0 ? (still_af_ms > 3000 ? 3000 : still_af_ms) : 0);
	s->torch_refreshed = 0;
	{ /* f43_01_load_fast_flash */
		struct vayu_cam_f43_cfg f43c;
		vayu_cam_f43_cfg_parse(arguments, &f43c);
		s->cam_flash = f43c.cam_flash;
		s->cam_flash_settle = vayu_f47_05_cam_flash_settle_enabled(arguments); /* F47_05_I16_NFCD_CAM */
	}
	if (!said) {
		said = 1;
		say("the fast paths: the preview at half resolution (%s), the NEON loops (%s), %d pieces, the photograph on %s",
		    fast.preview_half ? "on" : "off", fast.neon ? "on" : "off", pieces,
		    s->still_async ? "the capture queue" : "the frame's thread (cam_still_async=0)");
		say("the stills mode: %s, %u frame(s) dropped before the photograph, the preview from the stills frames: %s",
		    stills ? "asked for on every photograph" : "off (cam_still_mode=0)", s->still_settle,
		    s->still_preview ? "yes (cam_still_preview=1)" : "no");
		if (tone) {
			say("vayu's look: tone contrast %.2f, saturation %.2f, noise reduction %.2f (cam_nr=), sharpening %.2f "
			    "(cam_sharp=), local contrast %.2f (cam_lcon=), vibrance %.2f (cam_vib=), highlight roll-off %.2f, "
			    "preview sharpening %.2f (cam_tone=0 for none)", beauty ? 0.35f : 0.3f, beauty ? 1.10f : 1.15f,
			    vayu_look.nr, vayu_look.sharpen, vayu_look.lcon, vayu_look.vibrance, vayu_look.rolloff,
			    vayu_look.preview_sharp);
		}
		if (fast_still || still_keep) {
			say("the photograph's fast set: %s (cam_fast_still=1: the 16.16 rescale, the render queue of its own, "
			    "no copy of the frame, the rows split %u:%u between the fast cores and the slow ones), the stills "
			    "mode kept: %s (cam_still_keep=1)",
			    fast_still ? "on" : "off", s->split_big, s->split_slow, still_keep ? "yes" : "no");
		}
		say("the beauty pipeline: %s (cam_beauty=1), the photographs' HDR: %s (cam_hdr=1, %u frames of the stills mode)",
		    beauty ? "on" : "off", hdr_on ? "on" : "off", (unsigned)frames);
		say("the movie: the times %s, the focus %s, the light %s", s->rec_fix ?
		    "rebuilt on the sensor's period, from the frame's start (vayu_cam_rec_fix=1)" :
		    "as the kernel stamps them, at the end of the frame's readout (vayu_cam_rec_fix=0)",
		    s->rec_af ? "in fine steps, found once as the recording begins (vayu_cam_rec_af=1)" :
		    "as it was (vayu_cam_rec_af=0)", s->torch_sync ?
		    "held through the flashlight's HAKIOS_TORCH_SYNC, off when the frames stop (vayu_cam_torch_sync=1)" :
		    "TorchLevel alone, as it was (vayu_cam_torch_sync=0)");
		if (s->still_in_movie) {
			say("the photograph of a movie: the stills mode is taken while the frames go on "
			    "(vayu_cam_still_in_movie=1): the movie has the gap of the sensor's two sessions");
		}
	}
}

/* the sensor's colour tuning, when the image has one (fw/camera-<sensor>.isp, tools/camtuning.py) */
static void
load_tuning(struct isp *isp, uint32_t sensor)
{
	static int vayu = -1;
	const char *const *names;
	char path[96];

	if (vayu < 0) {
		char arguments[4096] = "";
		size_t size = sizeof(arguments) - 1;

		/* vayu (boot-arg vayu_camera=...): sensor 1 the IMX582, 2 the S5K3T2 (camera work); the others not known */
		vayu = sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "vayu_camera=") != NULL;
	}
	names = vayu ? vayu_sensor_names : hakios_sensor_names;
	sensor_names = names;
	if (sensor >= 4 || names[sensor] == NULL) {
		say("no tuning file known for sensor %u", sensor);
		return;
	}
	snprintf(path, sizeof(path), "/redwood/fw/camera-%s.isp", names[sensor]);
	if (isp_load_tuning(isp, path)) {
		say("the %s's colour tuning from %s: %u colour matrices' lights, %u lens shadings'", names[sensor], path,
		    isp->tuning->ccm.lights, isp->tuning->lsc.lights);
	} else {
		say("no colour tuning for the %s (%s): %s", names[sensor], path,
		    isp->pro_isp ? "using f38 sensor-calibrated CCM" : "no colour matrix, no lens shading");
		if (isp->pro_isp) {
			float sc[9];
			isp->pro_sensor = sensor;
			cam_pro_ccm_for_sensor(sensor, 5000.0f, 1.0f, sc);
			isp_set_ccm(isp, sc);
		} else {
			isp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
		}
		isp->lsc.on = false;
	}
}

/* ---- the stills mode's handshake: the ask, and whether the photograph can be given at all ---------- */

static uint64_t
now_ms(void)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return mach_absolute_time() * tb.numer / tb.denom / 1000000;
}

/*
 * The kernel's switch to this stream's camera and its mode (0 usual, 1 full stills); false if it
 * did not take it. With cam_sync_switch=1 it is the node's ioctl (HAKIOS_CAMERA_SWITCH), which
 * comes back once the new session's frames are there -- the next read is that camera's header, and
 * the loop below does not have to notice the old camera's frames first. Without that argument, and
 * on a kernel whose node has no ioctl (ENOTTY, the base's node), it is the SENSOR write, which only
 * asks: the session ends, the next one comes up in the mode asked for.
 */
static bool
camera_ask_mode_sensor(int device, uint32_t sensor, int mode)
{
	/* f42_02_ask_sensor: allow explicit physical rear sensor (1=IMX582, 3=OV8856) */
	struct hakios_camera_command c = {
		.command = HAKIOS_CAMERA_SENSOR,
		.a = sensor,
		.b = mode == FRAME_MODE_STILLS ? 1u : 0u,
	};
	static int sync_switch = -1;    /* cam_sync_switch=1: the ioctl; -1: not looked at yet */
	struct hakios_camera_switch sw = { 0 };

	if (sync_switch < 0) {
		sync_switch = boot_arg("cam_sync_switch=1") ? 1 : 0;
	}
	if (sync_switch > 0) {
		int error;

		sw.sensor = c.a;
		sw.mode = c.b;
		sw.frames = 1;
		if (ioctl(device, HAKIOS_CAMERA_SWITCH, &sw) == 0) {
			say("camera %u mode %u: the switch took %u ms, its frames are there", sw.sensor, sw.mode,
			    sw.waited_ms);
			return true;
		}
		error = errno;
		if (error != ENOTTY) {
			/*
			 * The node has the switch and refused it (EINVAL: no such mode in the image's table;
			 * EIO: the bring-up failed) or it did not come up in the kernel's bound. Asking again
			 * through the write would only restart a session that has just failed, so the answer
			 * -- and its errno, which the caller reads -- stands.
			 */
			say("camera %u mode %u: the switch did not take it (%s)", c.a, c.b, strerror(error));
			errno = error;
			return false;
		}
		sync_switch = 0;
		say("the camera's node has no synchronous switch (ENOTTY): the SENSOR write asks instead");
	}
	return write(device, &c, sizeof(c)) == (ssize_t)sizeof(c);
}

static bool
camera_ask_mode(int device, const struct stream *s, int mode)
{
	return camera_ask_mode_sensor(device, s->camera->sensor, mode);
}

/* f42_02_lens_ipc_poll: mtime-cached read of /private/var/tmp/vayu_cam_05x_lens */
static bool
vayu_f42_poll_lens_ipc(uint32_t *sensor_out, float *zoom_out)
{
	static time_t last_mtime = 0;
	static off_t last_size = -1;
	static bool have = false;
	static uint32_t cached_sensor = VAYU_F42_SENSOR_IMX582;
	static float cached_zoom = 1.0f;
	struct stat st;
	if (stat(VAYU_F42_LENS_IPC_PATH, &st) != 0) {
		return false;
	}
	if (!have || st.st_mtime != last_mtime || st.st_size != last_size) {
		char buf[64];
		int fd = open(VAYU_F42_LENS_IPC_PATH, O_RDONLY);
		if (fd >= 0) {
			ssize_t nr = read(fd, buf, sizeof(buf) - 1u);
			close(fd);
			if (nr > 0) {
				buf[nr] = '\0';
				if (vayu_f42_lens_ipc_parse(buf, &cached_sensor, &cached_zoom)) {
					have = true;
					last_mtime = st.st_mtime;
					last_size = st.st_size;
				}
			}
		}
	}
	if (!have) return false;
	if (sensor_out) *sensor_out = cached_sensor;
	if (zoom_out) *zoom_out = cached_zoom;
	return true;
}

/* ---- cam_hdr=1: the photograph's frames, collected from the stills mode's ------------------------------ */

#define CAM_HDR_MS      400             /* (one bracket's frames are this much of the stills mode at the most) */

struct hdr_pending {
	struct isp_hdr_stack *stack;
	uint64_t        pts;            /* the reference frame's time, as the frames' thread gave it */
	uint64_t        began;          /* ms, the bracket's first frame */
};

/*
 * The photograph is given from the frames collected: the reference one rendered through the stills' look
 * with the others merged into it (isp_hdr_stack_align() works out their shifts, their light and the tone
 * curve first). A bracket that ends up one frame -- the others were another mode's -- is the photograph
 * of that frame, exactly as it was without cam_hdr=1.
 */
static void
hdr_finish(struct stream *s, struct output *out, struct isp *isp, CFDictionaryRef metadata, struct hdr_pending *h,
    const struct isp_stats *st, float lux, float cct)
{
	struct isp_hdr_stack *stack = h->stack;
	const struct isp_hdr_frame *ref;
	struct isp_stats measured;
	CVPixelBufferRef pb;
	uint64_t pts = h->pts;
	uint32_t pf, width, height, count;

	h->stack = NULL;
	h->pts = 0;
	h->began = 0;
	if (stack == NULL) {
		return;
	}
	count = stack->n;
	if (count == 0) {
		isp_hdr_stack_free(stack);
		s->stills_wanted--;
		say("the photograph was not given: its bracket was empty");
		return;
	}
	if (count > 1 && !s->merge) {
		isp_hdr_stack_align(isp, stack);
		/* (the levels of the frame the picture is held at, for the Exif: not the last one's) */
		isp_measure(isp, &stack->frame[stack->ref].f, stack->frame[stack->ref].raw, &measured);
		st = &measured;
		for (uint32_t i = 0; i < count; i++) {
			say("the bracket's frame %u: %d,%d pixels of shift, its light %.3f of the reference's", i,
			    stack->frame[i].dx, stack->frame[i].dy, (double)stack->frame[i].scale);
		}
		say("the bracket's %u frames, the reference the %uth of them: its white at %.0f codes above black", count,
		    stack->ref + 1, (double)stack->white);
	} else {
		stack->ref = 0;
		stack->frame[0].scale = 1;
		/* (one frame: its own levels, not the one that did not fit) */
		isp_measure(isp, &stack->frame[0].f, stack->frame[0].raw, &measured);
		st = &measured;
	}
	ref = &stack->frame[stack->ref];
	pb = output_buffer(out);
	if (pb == NULL) {
		isp_hdr_stack_free(stack);
		s->stills_wanted--;
		say("the photograph's bracket of %u frame(s) was not given: the graph's pool had no buffer", count);
		return;
	}
	pf = CVPixelBufferGetPixelFormatType(pb);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	if (width == 0 || height == 0 || (pf != PF_420F && pf != PF_420V && pf != PF_BGRA)) {
		isp_hdr_stack_free(stack);
		CVPixelBufferRelease(pb);
		s->stills_wanted--;
		say("the photograph's bracket of %u frame(s) was not given: %ux%u %c%c%c%c is not for this ISP", count,
		    width, height, pf >> 24, pf >> 16 & 255, pf >> 8 & 255, pf & 255);
		return;
	}
	if (!still_capture(s, out, isp, &ref->f, ref->raw, metadata, pb, pts, pf, width, height, st, lux, cct,
	    count > 1 ? stack : NULL, NULL)) {
		/*
		 * No memory for the copy: the reference frame on this thread, the way deliver() falls back.
		 * (The buffer never reached the job, so it goes back to the graph's pool here.)
		 */
		CVPixelBufferRelease(pb);
		deliver(s, out, isp, &ref->f, ref->raw, metadata, pts, st, lux, cct);
		isp_hdr_stack_free(stack);
		s->stills_wanted--;
		say("the photograph is given (%llu so far, one frame of its %u: no room for the copy)",
		    (unsigned long long)++s->stills_given, count);
		return;
	}
	if (count == 1) {
		isp_hdr_stack_free(stack);      /* (the frame was copied: the stack is not the job's) */
	}
	s->stills_wanted--;
	say("the photograph is given (%llu so far, %ux%u of %u frame(s) of the stills mode)",
	    (unsigned long long)++s->stills_given, width, height, count);
}

/*
 * A stills-mode frame of the photograph's bracket (cam_hdr=1): the first makes the stack, and the frame
 * that fills it -- cam_hdr_frames of them, or CAM_HDR_MS in -- gives the photograph. A frame that is not
 * the first one's sensor, mode or size (the kernel's session changed under it) is the bracket's end.
 */
static void
hdr_add(struct stream *s, struct output *out, struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata, uint64_t pts, struct hdr_pending *h, const struct isp_stats *st, float lux, float cct)
{
	uint64_t now = now_ms();
	bool failed;

	if (h->stack == NULL) {
		if ((h->stack = isp_hdr_stack_new()) == NULL) {
			deliver(s, out, isp, f, raw, metadata, pts, st, lux, cct);
			s->stills_wanted--;
			say("the photograph is given (%llu so far, the one frame: no room for a bracket)",
			    (unsigned long long)++s->stills_given);
			return;
		}
		h->pts = pts;
		h->began = now;
	}
	failed = !isp_hdr_stack_add(h->stack, f, raw);
	if (h->stack->n == 0) {
		/* (no room for even one frame: the photograph is this frame, as it was before cam_hdr=1) */
		isp_hdr_stack_free(h->stack);
		h->stack = NULL;
		h->pts = 0;
		h->began = 0;
		deliver(s, out, isp, f, raw, metadata, pts, st, lux, cct);
		s->stills_wanted--;
		say("the photograph is given (%llu so far, the one frame: no room for a bracket)",
		    (unsigned long long)++s->stills_given);
		return;
	}
	if (failed || h->stack->n >= s->hdr_frames || now - h->began >= s->hdr_ms) {
		hdr_finish(s, out, isp, metadata, h, st, lux, cct);
	}
}

/*
 * Whether this frame is a photograph's to take: the graph has asked for one (StillImageCaptureNow) and
 * its StillImage output can take it (the delivery loop's own test: a handler, a configuration, and
 * enabled). Without that, the stills mode would be entered for a photograph nobody can be given.
 */
static bool
photograph_wanted(struct stream *s)
{
	struct output *out = &s->out[OUTPUTS - 1];      /* ("StillImage", as in output_names) */
	bool wanted;

	pthread_mutex_lock(&s->lock);
	/*
	 * And not while a movie is being written, unless vayu_cam_still_in_movie=1 says otherwise: the
	 * stills mode is another session of the kernel's camera, so the photograph ends the session the
	 * movie's frames are coming from, and the movie has a gap while that session comes back up. A Live
	 * Photo is exactly that case -- its still is taken in the middle of its own movie -- and
	 * frame_time() already lays the frames after such a gap on the sensor's own grid by whole periods,
	 * so the gap is a few dropped frames and not a broken timeline. With the argument off (the
	 * default) the ask is kept and answered after the recording, as it was.
	 */
	wanted = s->stills_wanted != 0 && out->handler != NULL && out->config != NULL && out->enabled &&
	    (!s->recording || s->still_in_movie);
	pthread_mutex_unlock(&s->lock);
	return wanted;
}

static void *
worker(void *context)
{
	CMBaseObjectRef o = context;
	struct stream *s = stream_of(o);
	struct hakios_camera_frame head;
	struct isp isp;
	struct isp_stats st;
	uint8_t *buffer = NULL;
	size_t bytes = 0;
	bool took_buffer = false;     /* the last buffer went to a photograph: a new one of the same size, no header read */
	uint32_t tuned_for = ~0u, tuned_mode = ~0u;
	bool isp_seeded = false;        /* the ISP has seen a frame: the first one is not a mode change */
	float lux = -1, cct = -1;
	struct af af = { 0 };
	struct hdr_pending bracket = { NULL, 0 };       /* cam_hdr=1: the photograph's frames, being collected */
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), failures = 0;

	pthread_setname_np("hakios-camera");
	if (device < 0) {
		say("no %s (%s): no frames", HAKIOS_CAMERA_DEVICE, strerror(errno));
		return NULL;
	}
	isp_init(&isp);
	load_fast(&isp, s);
	if (cam_fast_open_enabled()) {
		int init_want = (s->still_keep && s->still_ok && s->still_preview) ? FRAME_MODE_STILLS : FRAME_MODE_USUAL;
		bool asked = camera_ask_mode(device, s, init_want);
		if (!asked && init_want == FRAME_MODE_STILLS && errno == EINVAL) {
			s->still_ok = false;
			init_want = FRAME_MODE_USUAL;
			asked = camera_ask_mode(device, s, init_want);
		}
		if (asked) {
			s->mode_asked = init_want;
			s->asked_at = now_ms();
			say("vayu_cam_fast_open=1: pre-selected sensor %u mode %d before first read",
			    s->camera->sensor, init_want);
		}
	}
	uint32_t active_sensor = s->camera->sensor; /* f42_02_worker_sensor */
	float active_ipc_zoom = 0.0f;
	while (s->running && failures < 5) {
		if (s->camera->sensor == VAYU_F42_SENSOR_IMX582 && !vayu_dualwide_session &&
		    vayu_f42_cfg_get()->zoom_ctrl_hook) {
			uint32_t isens = VAYU_F42_SENSOR_IMX582, wsens = active_sensor;
			float izoom = 1.0f, wzoom = s->zoom;
			bool iv = vayu_f42_poll_lens_ipc(&isens, &izoom);
			vayu_f42_resolve_worker_sensor(s->camera->sensor, vayu_dualwide_session,
			    iv, isens, izoom, s->zoom, &wsens, &wzoom);
			if (iv) active_ipc_zoom = wzoom;
			if (wsens != active_sensor) {
				say("vayu_cam_05x_f42: in-stream rear sensor switch %u -> %u (zoom %.2f)",
				    active_sensor, wsens, (double)wzoom);
				active_sensor = wsens;
				free(buffer);
				buffer = NULL;
				s->frame_mode = FRAME_MODE_NONE;
				s->mode_asked = FRAME_MODE_NONE;
			}
		} else {
			active_sensor = s->camera->sensor;
			active_ipc_zoom = 0.0f;
		}
		ssize_t n;
		uint64_t now = now_ms();
		/*
		 * The mode this loop needs: the stills one while a photograph is waiting and the kernel has
		 * it, the usual one otherwise (see the top comment). The graph's asks are under its lock.
		 */
		int want = s->still_ok && photograph_wanted(s) ? FRAME_MODE_STILLS : FRAME_MODE_USUAL;

		/*
		 * cam_still_keep=1: once in the stills mode, stay in it while the preview is served from those
		 * frames too. The kernel's session is what a photograph used to cost -- the sensor down, the
		 * vendor's init block again (281 writes), the mode block (66), the sensor up -- and the
		 * S5K3T2's res1 runs at the rate the preview needs in any case. A kernel that refuses the mode
		 * has already cleared still_ok: the loop then asks for the usual one, as before.
		 */
		if (s->still_keep && s->still_ok && s->still_preview) {
			/* f41_02_uw_bin0 + f42_02_bin0_active: keep OV8856 in 60fps bin0 (1632x1224) for preview */
			if (!vayu_f41_prefer_uw_bin0(active_sensor, photograph_wanted(s), vayu_f41_cfg_get()->uw_preview_bin0)) {
				want = FRAME_MODE_STILLS;
			}
		}
		if (buffer != NULL && want != s->frame_mode) {
			/*
			 * The mode changed under the buffer: drop it, so that the next read is a header and the
			 * loop learns the new frame's size (the kernel ends its session on the SENSOR command and
			 * brings the sensor up in the mode asked for; a full frame read into the old buffer would
			 * be the wrong size).
			 */
			free(buffer);
			buffer = NULL;
		}
		if (buffer == NULL && took_buffer && bytes != 0) {
			/*
			 * cam_fast_still=1: the last frame's buffer is the photograph's. Another of the same size:
			 * the mode has not changed (the loop would have freed it above), so the header's size is
			 * what the last one said and reading a header only would lose a frame for nothing.
			 */
			took_buffer = false;
			buffer = malloc(bytes);
			if (buffer != NULL) {
				continue;
			}
		}
		if (buffer == NULL) {
			n = read(device, &head, sizeof(head));
			if (n != (ssize_t)sizeof(head)) {
				if (n < 0 && errno == EIO && want == FRAME_MODE_STILLS) {
					/*
					 * The stills session failed (its bring-up, or a frame timeout): not the node's
					 * fault. The preview goes on in the usual mode, and the photograph is made from
					 * its frame as it was before the stills mode existed.
					 */
					say("the stills session failed (EIO): the photographs come from the preview's frames");
					s->still_ok = false;
					s->still_since = 0;
					continue;
				}
				failures += n < 0 && errno == EAGAIN ? 0 : 1;
				if (n < 0 && errno == EIO) {
					say("the kernel's camera has had a fault: no frames");
					break;
				}
				continue;
			}
			now = now_ms();         /* (the read may have waited for the kernel's session) */
			if (head.sensor != active_sensor || head.mode != (uint32_t)want) { /* f42_02_head_sensor */
				/*
				 * Another camera's frames, or the other mode's (the kernel gives one at a time): the
				 * frames stop while its session goes down and comes up again in the one asked for.
				 * One ask is enough (it restarts the session); a repeat is only a safety net.
				 */
				if (s->still_since == 0 && want == FRAME_MODE_STILLS) {
					s->still_since = now;
				}
				/*
				 * One ask is enough: it ends the kernel's session and the next one comes up in the
				 * mode asked for. A repeat is only for a stall (a mismatch this long after an ask
				 * the kernel took is not a bring-up any more), never for a slow bring-up.
				 */
				if (s->mode_asked != want || now - s->asked_at >= CAM_ASK_EVERY_MS) {
					s->mode_asked = want;
					s->asked_at = now;
					if (!camera_ask_mode_sensor(device, active_sensor, want)) { /* f42_02_ask_active */
						failures++;
						s->mode_asked = FRAME_MODE_NONE;        /* (ask again at the next header) */
						if (want == FRAME_MODE_STILLS && errno == EINVAL) {
							s->still_ok = false;
							s->still_since = 0;
							say("the kernel does not take the stills mode (SENSOR b = 1): "
							    "the photographs come from the preview's frames");
						}
					} else {
						say("the kernel's frames are camera %u mode %u: to camera %u mode %d (%s)", head.sensor,
						    head.mode, active_sensor, want,
						    want == FRAME_MODE_STILLS ? "the full stills mode" : "the usual mode");
					}
				}
				/*
				 * A kernel without the stills mode takes the command and stays where it was (it
				 * ignores b). A usual-mode frame of this camera this long after the ask says so:
				 * the photographs come from the preview's frames, as they did before.
				 */
				if (want == FRAME_MODE_STILLS && s->still_since != 0 &&
				    now - s->still_since >= CAM_STILL_GRACE_MS &&
				    head.sensor == s->camera->sensor && head.mode == FRAME_MODE_USUAL) {
					s->still_ok = false;
					s->still_since = 0;
					say("the kernel stayed in the usual mode %u ms after the stills ask: "
					    "the photographs come from the preview's frames", (unsigned)CAM_STILL_GRACE_MS);
				}
				continue;
			}
			s->frame_mode = (int)head.mode;
			s->mode_frames = 0;
			s->still_since = 0;
			/*
			 * The kernel's own image orientation (vayu_cam_front_fix=1 with vayu_cam_front_orient= or
			 * =3, in the sensor): reserved[0] is SMIA's 0x0101 as the kernel wrote it, and 3 is the half
			 * turn this file makes in the ISP otherwise. 0 -- every run without those boot-args -- keeps
			 * the half turn exactly as it was.
			 */
			if ((head.reserved[0] & 3) == 3 && !s->sensor_turns) {
				s->sensor_turns = true;
				say("camera %u turns its picture in the sensor (0x0101 = %u): no half turn here",
				    head.sensor, head.reserved[0]);
			} else if ((head.reserved[0] & 3) != 3 && s->sensor_turns) {
				s->sensor_turns = false;
				say("camera %u's frames come unturned from the sensor: the half turn is here again",
				    head.sensor);
			}
			bytes = sizeof(head) + (size_t)head.stride * head.height;
			buffer = malloc(bytes);
			say("frames of %ux%u from the kernel (%s mode, the %s)", head.width, head.height,
			    head.mode == FRAME_MODE_STILLS ? "the full stills" : "the usual", s->camera->name);
			continue;
		}
		n = read(device, buffer, bytes);
		if (n != (ssize_t)bytes) {
			if (n < 0 && errno == EIO) {
				if (want == FRAME_MODE_STILLS) {
					say("the stills session failed (EIO): the photographs come from the preview's frames");
					s->still_ok = false;
					s->still_since = 0;
					free(buffer);
					buffer = NULL;
					continue;
				}
				say("the kernel's camera has had a fault: no more frames");
				break;
			}
			failures += n < 0 && errno == EAGAIN ? 0 : 1;
			continue;
		}
		failures = 0;
		s->mode_frames++;

		const struct hakios_camera_frame *f = (const void *)buffer;
		const uint8_t *raw = buffer + f->header_bytes;
		struct hakios_camera_command c;
		bool stills_frame = f->mode == FRAME_MODE_STILLS;
		if (s->pro_isp && f->gain_unity > 0) {
			isp.pro_gain = (float)f->gain / (float)f->gain_unity;
			isp.pro_sensor = f->sensor;
		}
		isp_measure(&isp, f, raw, &st);
		s->last_green_mean = st.mean[1]; /* f43_01_worker_green_mean */
		bool settled = !stills_frame || s->mode_frames > s->still_settle ||
		    (s->pro_isp && s->mode_frames >= 1 && st.mean[1] >= 48.0 && st.mean[1] <= 460.0) ||
		    (s->still_long && s->mode_frames >= 2 &&
		     (!isp.asked || (f->exposure_lines == isp.asked_lines && f->gain == isp.asked_gain)));
		isp_awb(&isp, &st);
		isp.fixed_frame = stills_frame && !s->still_long;
		isp.ae_ceiling = (stills_frame && s->still_long) ? s->still_lines : 0;
		isp.still_max_ms = stills_frame ? s->still_max_ms : 0;
		if (f->sensor != tuned_for) {
			tuned_for = f->sensor;
			tuned_mode = ~0u;       /* (another sensor: the mode the last one was in means nothing here) */
			load_tuning(&isp, f->sensor);
		}
		if (f->mode != tuned_mode) {
			/*
			 * The frames come from another mode (or another sensor): its line time and frame length
			 * are not the ones AE's last request was made for, and the stills mode starts from the
			 * vendor block's exposure (a guess). isp_mode_changed() makes the next AE step from the
			 * measurement alone; isp.fixed_frame keeps it from asking for a longer frame than the
			 * mode has (the kernel never writes 0x0340 for the stills mode). The stream's very first
			 * frame is not a change: it gets the old damped steps (the first frames after stream-on
			 * are dark, and an undamped first step would overshoot).
			 */
			tuned_mode = f->mode;
			if (isp_seeded) {
				isp_mode_changed(&isp);
				say("the %s's frames in %s mode: line %u ns, frame %u lines, exposure %u lines (AE re-seeded)",
				    s->camera->name, stills_frame ? "the full stills" : "the usual", f->line_ns, f->frame_lines_min,
				    f->exposure_lines);
			}
			isp_seeded = true;
		}
		/*
		 * Slowly, a second or so: the colour temperature is guessed from the white balance, the tuning it
		 * picks changes what the white balance sees, and the colour matrix makes every swing of it plain.
		 */
		lux = lux < 0 ? lux_index(&isp, f) : lux * 0.9f + lux_index(&isp, f) * 0.1f;
		cct = cct < 0 ? colour_temperature(&isp) : cct * 0.97f + colour_temperature(&isp) * 0.03f;
		isp_tune(&isp, lux, cct);
		isp.zoom = (active_ipc_zoom >= 1.0f) ? active_ipc_zoom : s->zoom; /* f42_02_active_zoom */
		isp.turned = s->camera->turned && !s->sensor_turns;
		if (s->hdr && s->hdr_bracket && stills_frame && s->stills_wanted != 0) {
			if (!isp.bracket_on && !isp.asked) {
				isp.bracket_lines = isp.asked_lines ? isp.asked_lines : f->exposure_lines;
				isp.bracket_gain = isp.asked_gain ? isp.asked_gain : f->gain;
				isp.bracket_n = s->hdr_frames;
				isp.bracket_i = 0;
				isp.bracket_on = true;
			}
			if (isp_bracket_step(&isp, f, &c)) {
				(void)write(device, &c, sizeof(c));
			}
		} else if (isp_ae(&isp, f, &st, &c)) {
			(void)write(device, &c, sizeof(c));
		}
		if (s->af_now) {
			s->af_now = false;
			af.state = AF_STEADY;
			af.now = true;
			af.sweep = true;
		} else if (s->af_check) {
			s->af_check = false;
			/* f15y: do not restart a full AF climb on shutter press; tighten watch for 8 frames. */
			af.verify = 8;
		}
		if (s->still_af && s->stills_wanted != 0 && af.state != AF_WATCH && s->still_af_ms != 0 &&
		    now_ms() - s->stills_asked_at >= (uint64_t)s->still_af_ms) {
			af.state = AF_WATCH;
			af.unlike = 0;
			/* f41_02_af_hold: do not add 2 extra frames of AF hold after timeout */
			af.hold = vayu_f41_cfg_get()->still_route_fix ? 0 : 2;
			af_snap(device, &af, af.best_sharpness > 0 ? af.best : af.at);
		}
		/*
		 * The movie's focus (vayu_cam_rec_af=1): while its frames are taken the lens moves in the fine
		 * steps only and the search waits for a longer change of the scene (see the top comment).
		 */
		af.step = (s->rec_af && s->recording) ? AF_FINE : AF_STEP;
		af.patient = s->rec_af && s->recording;
		af_frame(device, &af, f, raw, s->af_window, s->af_locked);
		s->frames++;

		uint64_t pts = frame_time(s, f);        /* (the frame's presentation time: see frame_time()) */
		/*
		 * The movie's light (vayu_cam_torch_sync=1): its frames ask for the level again every
		 * TORCH_LEASE_MS, with their own time, so that the kernel holds the LEDs lit while they come and
		 * puts them out when they stop (movie_light(), and the kernel's own hold).
		 */
		if (s->torch_sync && s->recording && now_ms() - s->torch_refreshed >= TORCH_LEASE_MS) {
			s->torch_refreshed = now_ms();
			movie_light(s, pts);
		}
		CFDictionaryRef metadata = frame_metadata(&isp, f, &st, s->port, pts);

		/*
		 * Only once the graph has started the stream. Its PixelBufferHandler blocks hand the buffer
		 * to multiStreamCameraSourceNode_sendBufferToBufferServicingThread, which reaches into the
		 * source node's innards: called before the graph is started (or after it has been torn down)
		 * it walks a pointer that is not there yet and mediaserverd dies of SIGSEGV. The frames
		 * before that are read and thrown away, which is also what settles the exposure.
		 */
		if (metadata != NULL) {
			pthread_mutex_lock(&s->metadata_lock);
			if (s->metadata != NULL) {
				CFRelease(s->metadata);
			}
			s->metadata = CFRetain(metadata);
			pthread_mutex_unlock(&s->metadata_lock);
		}
		pthread_mutex_lock(&s->lock);
		for (int i = 0; s->graph_running && i < OUTPUTS; i++) {
			struct output *out = &s->out[i];

			/*
			 * The scalers' outputs are the moving picture and are given every frame. The still image
			 * output is the whole sensor (4032x3024) and is the photograph: a frame goes to it only
			 * when the graph has asked for one, which is not something to make thirty times a second.
			 */
			bool still = strcmp(out->name, "StillImage") == 0;

			if (out->handler == NULL || out->config == NULL || !(out->enabled || i == 0)) {
				continue;
			}
			/*
			 * The stills mode's frames are the photograph's: the preview stands still for the moment the
			 * sensor is in its full mode (a 12 Mpx picture for the preview costs more than the preview
			 * can pay; cam_still_preview=1 serves it too), and the first frames of the mode are dropped
			 * before the photograph (the vendor block's exposure is a guess that AE has just re-seeded).
			 */
			if (stills_frame && !still && !s->still_preview && !(s->recording || s->iris_movie)) {
				continue;
			}
			{ /* f41_02_still_deadline */
				bool f41_due = still && s->stills_wanted != 0 && vayu_f41_cfg_get()->still_route_fix &&
				    vayu_f41_still_deadline_exceeded(s->stills_asked_at, now_ms(), VAYU_F41_STILL_DEADLINE_MS);
				bool af_busy = s->pro_isp ? (af.state != AF_WATCH && af.state != AF_STEADY) : (af.state != AF_WATCH);
				bool af_wait = !f41_due && s->still_af && (af_busy || af.hold > 0);
				if (still && (s->stills_wanted == 0 || (!f41_due && ((stills_frame && !settled) || af_wait ||
				    (!stills_frame && s->still_ok && !s->recording && !s->iris_movie && s->still_wait_ms > 0 &&
				     now_ms() - s->stills_asked_at < (uint64_t)s->still_wait_ms))))) {
					continue;
				}
				if (still && !f41_due && s->stills_wanted != 0 && s->flash_active &&
				    vayu_f47_05_flash_settle_should_skip(s->cam_flash_settle, s->flash_active,
				    s->flash_armed_at, now_ms(), &s->flash_settle_frames)) { /* F47_05_I16_NFCD_CAM */
					continue;
				}
				/* f38 pro_isp: adaptive daylight fast-path skips slow 3-frame RAW merge when gain < 2.5x */
				if (still && !f41_due && (s->hdr || (s->merge && (!s->pro_isp || isp.pro_gain >= 2.5f))) && stills_frame) {
					hdr_add(s, out, &isp, f, raw, metadata, pts, &bracket, &st, lux, cct);
					continue;
				}
			}
			deliver(s, out, &isp, f, raw, metadata, pts, &st, lux, cct);
			if (still) {
				s->stills_wanted--;
				say("the photograph is given (%llu so far, %ux%u of the %s mode)", (unsigned long long)++s->stills_given,
				    f->width, f->height, stills_frame ? "full stills" : "usual");
			}
		}
		bool f43_flash_off_now = false; /* f43_01_worker_flash_off */
		if (s->flash_active && (s->stills_wanted == 0 ||
		    vayu_f43_flash_deadline_expired(s->flash_active, now_ms(), s->flash_off_at))) {
			s->flash_active = false;
			s->flash_off_at = 0;
			s->flash_armed_at = 0; /* F47_05_I16_NFCD_CAM */
			s->flash_settle_frames = 0u;
			f43_flash_off_now = true;
		}
		pthread_mutex_unlock(&s->lock);
		if (f43_flash_off_now) {
			(void)torch_flash_set(s, 0, 0);
			isp_mode_changed(&isp);
		}
		if (metadata != NULL) {
			CFRelease(metadata);
		}
		if (s->still_took_buffer) {
			s->still_took_buffer = false;
			buffer = NULL;          /* (the photograph has the block now: another one at the top of the loop) */
			took_buffer = true;
		}
		if (s->frames == 1 || s->frames % 300 == 0) {
			say("frame %llu: exposure %.1f ms, gain %.1fx, digital %.2fx, green %.0f above black; white balance R %.2f "
			    "B %.2f, lux index %.0f, about %.0f K", f->sequence, f->exposure_lines * (double)f->line_ns / 1e6,
			    (double)f->gain / f->gain_unity, isp.digital, st.mean[1], isp.wb[0], isp.wb[2], lux, cct);
		}
	}
	if (bracket.stack != NULL) {
		say("the photograph's bracket was %u frame(s) of its %u when the frames stopped: not given",
		    bracket.stack->n, s->hdr_frames);
		if (s->stills_wanted > 0) {
			s->stills_wanted--;
		}
		isp_hdr_stack_free(bracket.stack);
		bracket.stack = NULL;
	}
	if (s->flash_active) { /* f43_01_worker_exit_flash_off */
		(void)torch_flash_set(s, 0, 0);
		s->flash_active = false;
		s->flash_off_at = 0;
		s->flash_armed_at = 0; /* F47_05_I16_NFCD_CAM */
		s->flash_settle_frames = 0u;
	}
	free(buffer);
	close(device);
	say("the frames stopped (%llu)", s->frames);
	return NULL;
}

/*
 * Reading frames from the kernel and giving them to the graph are two things: the first begins when
 * the capture graph reserves the stream (`graph` false, from the device's RequestStreams: the sensor
 * takes a moment to settle and the exposure longer), the second only when the graph starts the
 * stream itself (`graph` true, the FigCaptureStream start method).
 */
static CMBaseObjectRef all_streams[CAMERA_MAX];  /* the device's: back, front, and the ultrawide when it is there */
static pthread_mutex_t switch_lock = PTHREAD_MUTEX_INITIALIZER;
static int vayu_desired_sensor = 1;             /* vayu_cam_05x=1: 1=IMX582 wide, 3=OV8856 ultrawide */
static bool vayu_dualwide_session = false;      /* true only when BOTH rear streams requested (DualWide) */
static OSStatus stream_stop_locked(CMBaseObjectRef o);

/* f40 N05 Bug 3 fix: rear_running tracked under switch_lock + stream_begin_locked() (no TOCTOU) */
static bool
vayu_rear_running_locked(void)
{
	for (int i = 0; i < CAMERA_MAX; i++) {
		if (all_streams[i] != NULL) {
			struct stream *st = stream_of(all_streams[i]);
			if ((st->camera->sensor == 1 || st->camera->sensor == 3) &&
			    (st->graph_running || st->running)) {
				return true;
			}
		}
	}
	return false;
}

static bool
vayu_rear_running(void)
{
	bool rr;
	pthread_mutex_lock(&switch_lock);
	rr = vayu_rear_running_locked();
	pthread_mutex_unlock(&switch_lock);
	return rr;
}

static CMBaseObjectRef
vayu_find_stream_locked(int sensor)
{
	for (int i = 0; i < CAMERA_MAX; i++) {
		if (all_streams[i] != NULL && stream_of(all_streams[i])->camera->sensor == (uint32_t)sensor) {
			return all_streams[i];
		}
	}
	return NULL;
}

/* f41_02_camdev_state */
static struct vayu_cam_05x_f41_cfg vayu_f41_cfg_cached;
static bool vayu_f41_cfg_inited;
static struct vayu_f41_dw_state vayu_f41_dw;
static bool vayu_f41_dw_inited;

/* f42_02_camdev_cfg */
static struct vayu_cam_05x_f42_cfg vayu_f42_cfg_cached;
static bool vayu_f42_cfg_inited;

static const struct vayu_cam_05x_f42_cfg *
vayu_f42_cfg_get(void)
{
	if (!vayu_f42_cfg_inited) {
		char ba[4096];
		size_t bsz = sizeof(ba) - 1;
		memset(ba, 0, sizeof(ba));
		if (sysctlbyname("kern.bootargs", ba, &bsz, NULL, 0) == 0) {
			vayu_cam_05x_f42_cfg_parse(ba, &vayu_f42_cfg_cached);
		}
		vayu_f42_cfg_inited = true;
	}
	return &vayu_f42_cfg_cached;
}

static const struct vayu_cam_05x_f41_cfg *
vayu_f41_cfg_get(void)
{
	if (!vayu_f41_cfg_inited) {
		char ba[4096];
		size_t bsz = sizeof(ba) - 1;
		memset(ba, 0, sizeof(ba));
		if (sysctlbyname("kern.bootargs", ba, &bsz, NULL, 0) == 0) {
			vayu_cam_05x_f41_cfg_parse(ba, &vayu_f41_cfg_cached);
		}
		vayu_f41_cfg_inited = true;
	}
	return &vayu_f41_cfg_cached;
}

static struct stream *
vayu_f41_route_still_stream(struct stream *s)
{
	struct stream *dst = s;
	if (s == NULL || !vayu_f41_cfg_get()->still_route_fix || !vayu_dualwide_session ||
	    (s->camera->sensor != 1 && s->camera->sensor != 3) || s->running) {
		return dst;
	}
	pthread_mutex_lock(&switch_lock);
	if (!vayu_f41_dw_inited) {
		vayu_f41_dw_init(&vayu_f41_dw, vayu_dualwide_session, vayu_desired_sensor);
		vayu_f41_dw_inited = true;
	}
	vayu_f41_dw.dualwide_session = vayu_dualwide_session;
	vayu_f41_dw.active_sensor = vayu_desired_sensor;
	{
		CMBaseObjectRef active_obj = vayu_find_stream_locked(vayu_desired_sensor);
		bool act_run = active_obj != NULL && stream_of(active_obj)->running;
		int routed = vayu_f41_dw_route_still_capture(&vayu_f41_dw, (int)s->camera->sensor,
		    s->running, act_run);
		CMBaseObjectRef robj = vayu_find_stream_locked(routed);
		if (robj != NULL) {
			dst = stream_of(robj);
		}
	}
	pthread_mutex_unlock(&switch_lock);
	if (dst != s) {
		say("vayu_cam_05x_f41: routed StillImageCaptureNow from stopped sensor %u -> active sensor %u",
		    s->camera->sensor, dst->camera->sensor);
	}
	return dst;
}

static OSStatus
stream_begin_locked(CMBaseObjectRef o, bool graph)
{
	struct stream *s = stream_of(o);

	crumb("stream_begin");
	if (graph) {
		pthread_mutex_lock(&s->lock);
		s->graph_running = true;
		pthread_mutex_unlock(&s->lock);
		if (vayu_f41_cfg_get()->umbrella_f41) { /* f41_02_dw_graph_start */
			if (!vayu_f41_dw_inited) {
				vayu_f41_dw_init(&vayu_f41_dw, vayu_dualwide_session, vayu_desired_sensor);
				vayu_f41_dw_inited = true;
			}
			vayu_f41_dw.dualwide_session = vayu_dualwide_session;
			vayu_f41_dw_on_stream_start(&vayu_f41_dw, (int)s->camera->sensor);
		}
		say("stream: the graph starts the stream (format %d, sensor %u)", s->format_index, s->camera->sensor);
	}
	if (boot_arg("vayu_cam_05x=1") && (s->camera->sensor == 1 || s->camera->sensor == 3)) {
		if (!vayu_dualwide_session) {
			vayu_desired_sensor = (int)s->camera->sensor;
		} else if (s->camera->sensor != (uint32_t)vayu_desired_sensor) {
			say("vayu_cam_05x: DualWide skip inactive sensor %u (active %d, graph_running=%d)",
			    s->camera->sensor, vayu_desired_sensor, s->graph_running ? 1 : 0);
			return 0;
		}
	}
	if (s->running) {
		return 0;
	}
	for (int i = 0; i < CAMERA_MAX; i++) {
		if (all_streams[i] != NULL && all_streams[i] != o && stream_of(all_streams[i])->running) {
			say("stream: the %s's frames stop for the %s's", stream_of(all_streams[i])->camera->name, s->camera->name);
			(void)stream_stop_locked(all_streams[i]);
		}
	}
	s->running = true;
	s->worker_started = true;
	s->frames = 0;
	say("stream: frames begin (format %d)", s->format_index);
	if (pthread_create(&s->worker, NULL, worker, o) != 0) {
		s->running = false;
		s->worker_started = false;
		return ERR_UNSUPPORTED;
	}
	return 0;
}

static OSStatus
stream_begin(CMBaseObjectRef o, bool graph)
{
	OSStatus rc;
	pthread_mutex_lock(&switch_lock);
	rc = stream_begin_locked(o, graph);
	pthread_mutex_unlock(&switch_lock);
	return rc;
}

static void
vayu_select_sensor(int sensor, bool graph)
{
	CMBaseObjectRef target = NULL;
	bool any_graph = false, any_run = false;

	pthread_mutex_lock(&switch_lock);
	vayu_desired_sensor = sensor;
	for (int i = 0; i < CAMERA_MAX; i++) {
		if (all_streams[i] != NULL) {
			struct stream *st = stream_of(all_streams[i]);
			if (st->camera->sensor == 1 || st->camera->sensor == 3) {
				if (st->graph_running) any_graph = true;
				if (st->running) any_run = true;
			}
			if (st->camera->sensor == (uint32_t)sensor) {
				target = all_streams[i];
			}
		}
	}
	if (target == NULL) {
		pthread_mutex_unlock(&switch_lock);
		say("vayu_cam_05x: sensor %d has no stream", sensor);
		return;
	}
	/* f41_02_dw_zero_black: preserve dualwide_graph_active across 0.5x<->1x handoff */
	if (vayu_f41_cfg_get()->umbrella_f41 && vayu_f41_dw_inited && vayu_f41_dw_rear_should_run(&vayu_f41_dw)) {
		any_graph = true;
	}
	/* Do not start worker prematurely before stream_start / RequestStreams */
	if (!graph && !any_graph && !any_run) {
		pthread_mutex_unlock(&switch_lock);
		say("vayu_cam_05x: deferred select sensor %d (not running yet)", sensor);
		return;
	}
	/* f42_02_handler_guard: never hand off to a rear stream with NULL preview handler (prevents freeze) */
	if (vayu_f42_cfg_get()->zoom_ctrl_hook && stream_of(target)->out[0].handler == NULL) {
		pthread_mutex_unlock(&switch_lock);
		say("vayu_cam_05x_f42: skip stream handoff to sensor %d (no preview handler; in-stream fallback)", sensor);
		return;
	}
	say("vayu_cam_05x: select sensor %d (%s)", sensor, stream_of(target)->camera->name);
	(void)stream_begin_locked(target, graph || any_graph);
	pthread_mutex_unlock(&switch_lock);
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	return stream_begin(o, true);
}

static OSStatus
stream_stop_locked(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	crumb("stream_stop");
	say("stream: stop (%llu frames, %llu pictures given)", (unsigned long long)s->frames,
	    (unsigned long long)s->out[0].delivered);
	pthread_mutex_lock(&s->lock);
	s->graph_running = false;
	s->recording = false;
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	pthread_mutex_unlock(&s->lock);
	s->running = false;
	if (s->worker_started) {
		pthread_join(s->worker, NULL);
		s->worker_started = false;
	}
	if (s->still_queue != NULL) {
		dispatch_sync(s->still_queue, ^{
		});
	}
	if (vayu_f43_stream_stop_needs_torch_off(s->torch_level, s->flash_active)) { /* f43_01_stop_torch_off */
		s->recording = false;
		(void)torch_flash_set(s, 0, 0);
		s->torch_level = 0;
		s->flash_active = false;
		s->flash_off_at = 0;
	}
	pthread_mutex_lock(&vayu_f43_torch_io_lock);
	if (s->torch >= 0) {
		close(s->torch);
		s->torch = -1;
	}
	pthread_mutex_unlock(&vayu_f43_torch_io_lock);
	return 0;
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	OSStatus rc;

	pthread_mutex_lock(&switch_lock);
	if (vayu_f41_cfg_get()->umbrella_f41 && vayu_f41_dw_inited && o != NULL) { /* f41_02_dw_graph_stop */
		vayu_f41_dw_on_stream_stop(&vayu_f41_dw, (int)stream_of(o)->camera->sensor, false);
	}
	rc = stream_stop_locked(o);
	pthread_mutex_unlock(&switch_lock);
	return rc;
}

static void
add_absent(const void *key, const void *value, void *context)
{
	if (!CFDictionaryContainsKey(context, key)) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * The frame's metadata into the sample buffer the graph made of our pixel buffer: the pixel buffer's
 * own dictionary (deliver()), the same object, else the last frame's; whatever the graph has put in a
 * dictionary of the sample buffer's already stays as it is.
 */
static OSStatus
stream_add_attachments(CMBaseObjectRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);

	crumb("stream_add_attachments");
	static bool said;
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferGetAttachment(image, md_attachment, NULL) : NULL, theirs;
	CFMutableDictionaryRef m;

	if (!said) {
		said = true;
		say("stream: AddAttachmentsToSampleBuffer (options %s): the frames' metadata %s", options ? "given" : "none",
		    md_attachment != NULL ? "attached" : "NOT THERE");
	}
	if (md_attachment == NULL || sbuf == NULL) {
		return 0;
	}
	if (ours != NULL && CFGetTypeID(ours) == CFDictionaryGetTypeID()) {
		CFRetain(ours);
	} else {
		pthread_mutex_lock(&s->metadata_lock);
		ours = s->metadata != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, s->metadata) : NULL;
		pthread_mutex_unlock(&s->metadata_lock);
	}
	if (ours == NULL) {
		return 0;
	}
	theirs = CMGetAttachment(sbuf, md_attachment, NULL);
	if (theirs == ours) {
		CFRelease(ours);
		return 0;
	}
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		m = CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	CFRelease(m);
	CFRelease(ours);
	return 0;
}

static OSStatus
stream_invalidate(CMBaseObjectRef o)
{
	(void)stream_stop(o);
	return 0;
}

static void
stream_finalize(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	(void)stream_stop(o);
	for (int i = 0; i < OUTPUTS; i++) {
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			Block_release(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	if (s->metadata) {
		CFRelease(s->metadata);
	}
	if (s->af_params) {
		CFRelease(s->af_params);
	}
	if (s->torch >= 0) {
		close(s->torch);
	}
}

static CFStringRef
stream_description(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);
	if (s != NULL && s->camera != NULL && s->camera->sensor == 3)
		return CFRetain(CFSTR("<HakiosCaptureStream: Ultra Wide OV8856>"));
	if (s != NULL && s->camera != NULL && s->camera->sensor == 2)
		return CFRetain(CFSTR("<HakiosCaptureStream: Front S5K3T2>"));
	return CFRetain(CFSTR("<HakiosCaptureStream: Back Wide IMX582>"));
}

static struct vayu_cam_05x_state vayu_05x_f39_state;
static bool vayu_05x_f39_inited;

static bool
vayu_05x_harden_on(void)
{
	return (boot_arg("vayu_f39=1") || boot_arg("vayu_cam_05x_harden=1")) && !boot_arg("vayu_cam_05x_harden=0");
}

static uint64_t
vayu_05x_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static struct vayu_05x_f40_ctrl vayu_05x_f40;
static bool vayu_05x_f40_inited;

static bool
vayu_05x_f40_harden_on(void)
{
	return boot_arg("vayu_cam_05x_harden=1") && !boot_arg("vayu_cam_05x_harden=0");
}

static uint64_t
vayu_05x_f40_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static OSStatus
vayu_apply_zoom_to_stream(CMBaseObjectRef target_obj, float z)
{
	CFNumberRef num;
	OSStatus rc;
	if (target_obj == NULL) return 0;
	num = CFNumberCreate(NULL, kCFNumberFloatType, &z);
	if (num == NULL) return 0;
	rc = stream_set_property(target_obj, CFSTR("ZoomFactor"), num);
	CFRelease(num);
	return rc;
}

/* f40 N05 Bug 2 fix: on 0.5x <-> 1x switch, reset old sensor zoom=1.0f & apply dig to NEW active stream */
static OSStatus
stream_set_property_05x(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);
	float z = 1.0f;
	OSStatus rc;

	if (boot_arg("vayu_cam_05x=1") && vayu_dualwide_session &&
	    (boot_arg("vayu_cam_05x_f46=1") || boot_arg("vayu_cam_05x_f42=1")) &&
	    !boot_arg("vayu_cam_05x_f46=0") &&
	    key_is(key, "ZoomFactor") && value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) { /* f46_09_zoom_switch_195 */
		CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &z);
		struct vayu_f46_sensor_switch sw = vayu_f46_map_logical_zoom((double)z, VAYU_F46_MAX_ZOOM_PHOTO);
		bool rear_run = false;
		int prev_sensor;
		CMBaseObjectRef target_obj = NULL, old_obj = NULL;
		pthread_mutex_lock(&switch_lock);
		rear_run = vayu_rear_running_locked();
		prev_sensor = vayu_desired_sensor;
		vayu_desired_sensor = (int)sw.hw_sensor_id;
		vayu_05x_f40.dualwide_session = vayu_dualwide_session;
		vayu_05x_f40.desired_sensor = (int)sw.hw_sensor_id;
		vayu_f41_dw.dualwide_session = vayu_dualwide_session;
		vayu_f41_dw.active_sensor = (int)sw.hw_sensor_id;
		target_obj = vayu_find_stream_locked((int)sw.hw_sensor_id);
		old_obj = vayu_find_stream_locked(sw.hw_sensor_id == VAYU_F46_HW_IMX582 ? (int)VAYU_F46_HW_OV8856 : (int)VAYU_F46_HW_IMX582);
		pthread_mutex_unlock(&switch_lock);
		if (prev_sensor != (int)sw.hw_sensor_id) {
			say("vayu_cam_05x_f46: DualWide ZoomFactor %.3f (disp %.2fx) -> sensor %u (role=%u dig=%.2fx rear=%d)",
			    z, sw.display_zoom, sw.hw_sensor_id, sw.role_index, (double)sw.digital_zoom, rear_run ? 1 : 0);
			vayu_select_sensor((int)sw.hw_sensor_id, rear_run);
			if (old_obj != NULL && old_obj != target_obj) {
				(void)vayu_apply_zoom_to_stream(old_obj, 1.0f);
			}
		}
		return vayu_apply_zoom_to_stream(target_obj != NULL ? target_obj : o, sw.digital_zoom);
	}
	if (boot_arg("vayu_cam_05x=1") && vayu_dualwide_session && vayu_05x_f40_harden_on() &&
	    key_is(key, "ZoomFactor") && value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		float dig = 1.0f;
		bool rear_run = false;
		int switched, active_sensor;
		CMBaseObjectRef target_obj = NULL, old_obj = NULL;

		CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &z);
		pthread_mutex_lock(&switch_lock);
		rear_run = vayu_rear_running_locked();
		if (!vayu_05x_f40_inited) {
			vayu_05x_f40_init(&vayu_05x_f40, true, vayu_desired_sensor);
			vayu_05x_f40_inited = true;
		}
		vayu_05x_f40.dualwide_session = vayu_dualwide_session;
		vayu_05x_f40.rear_running = rear_run;
		switched = vayu_05x_f40_on_zoom(&vayu_05x_f40, (int)s->camera->sensor, z,
		    vayu_05x_f40_now_ms(), &dig);
		active_sensor = vayu_05x_f40.desired_sensor;
		target_obj = vayu_find_stream_locked(active_sensor);
		old_obj = vayu_find_stream_locked(active_sensor == 1 ? 3 : 1);
		pthread_mutex_unlock(&switch_lock);
		if (switched != 0) {
			say("vayu_cam_05x: f40 ZoomFactor %.3f -> sensor %d (digital %.2fx, rear_running=%d)",
			    z, active_sensor, dig, rear_run ? 1 : 0);
			vayu_select_sensor(active_sensor, rear_run);
			if (old_obj != NULL && old_obj != target_obj) {
				(void)vayu_apply_zoom_to_stream(old_obj, 1.0f);
			}
		}
		rc = vayu_apply_zoom_to_stream(target_obj != NULL ? target_obj : o, dig);
		return rc;
	}
	rc = stream_set_property(o, key, value);
	if (boot_arg("vayu_cam_05x=1") && vayu_dualwide_session && key_is(key, "ZoomFactor") && value != NULL &&
	    CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &z);
		if (s->camera->sensor == 1 || s->camera->sensor == 3) {
			int target = (int)vayu_f46_map_logical_zoom((double)z, VAYU_F46_MAX_ZOOM_PHOTO).hw_sensor_id; /* f46_09_legacy_thresh */
			if (target != vayu_desired_sensor) {
				say("vayu_cam_05x: DualWide ZoomFactor %.3f -> sensor %d", z, target);
				vayu_select_sensor(target, vayu_rear_running());
			}
		}
	}
	return rc;
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property_05x,
	NULL, NULL, NULL
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments };
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };

static CMBaseObjectRef
stream_create(CFAllocatorRef allocator, const struct camera *camera, CFStringRef port)
{
	CMBaseObjectRef o = NULL;
	struct stream *s;

	iris_boot();
	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		say("the stream cannot be made");
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->metadata_lock, NULL);
	/* (the photographs' queue: one at a time, in the order they were asked for) */
	{
		char ba[4096] = "";
		size_t bsz = sizeof(ba) - 1;
		struct cam_f38_cfg f38;
		memset(&f38, 0, sizeof(f38));
		if (sysctlbyname("kern.bootargs", ba, &bsz, NULL, 0) == 0) {
			cam_f38_boot_parse(ba, &f38);
		}
		s->still_queue = dispatch_queue_create("hakios-camera-still", f38.pro_isp ?
		    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0) :
		    DISPATCH_QUEUE_SERIAL);
	}
	s->pieces = 8;
	s->torch = -1;
	s->last_green_mean = 100.0; /* f43_01_stream_create_flash */
	{
		char f43_ba[4096] = "";
		size_t f43_sz = sizeof(f43_ba) - 1;
		struct vayu_cam_f43_cfg f43c;
		memset(&f43c, 0, sizeof(f43c));
		if (sysctlbyname("kern.bootargs", f43_ba, &f43_sz, NULL, 0) == 0) {
			vayu_cam_f43_cfg_parse(f43_ba, &f43c);
		}
		s->cam_flash = f43c.cam_flash;
		s->cam_flash_settle = vayu_f47_05_cam_flash_settle_enabled(f43_ba); /* F47_05_I16_NFCD_CAM */
	}
	s->min_fps = 2;
	s->zoom = 1;
	s->af_window[0] = s->af_window[1] = 0.3f;
	s->af_window[2] = s->af_window[3] = 0.7f;
	s->max_fps = 30;
	if (camera == &cameras[2] && boot_arg("vayu_cam_05x=1")) {
		cameras[2].unique_id = "com.apple.avfoundation.avcapturedevice.built-in_video:5";
		say("vayu_cam_05x: ultrawide uniqueID %s", cameras[2].unique_id);
	}
	s->camera = camera;
	s->port = port;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}

	CFDictionaryRef f[2] = { format(camera->formats[0][0], camera->formats[0][1], camera->formats[0][2], false, camera->fov),
		format(camera->formats[1][0], camera->formats[1][1], camera->formats[1][2], false, camera->fov) };

	s->formats = CFArrayCreate(NULL, (const void **)f, 2, &kCFTypeArrayCallBacks);
	s->supported = supported(stream_props, sizeof(stream_props) / sizeof(stream_props[0]));
	iris_add_supported((CFMutableDictionaryRef)s->supported);
	CFRelease(f[0]);
	CFRelease(f[1]);
	return o;
}

/* ---- the device ------------------------------------------------------------------------------------- */

struct device {
	CFArrayRef      streams;
	CFDictionaryRef supported;
	CFArrayRef      sync_groups;
};


/* ---- Native FigCaptureSynchronizedStreamsGroup (CMBaseObject) for vayu_cam_05x=1 ---- */

struct sync_group {
	CFArrayRef      streams;
	CMBaseObjectRef master_stream;
	CFArrayRef      active_streams;
	CFDictionaryRef master_cfg;
	CFDictionaryRef zoom_by_port;
	CFDictionaryRef supported;
};

static const struct prop sg_props[] = {
	{ "SupportedPropertiesDictionary", "Dictionary", "ReadOnly" },
	{ "SupportedStreams", "Collection", "ReadOnly" },
	{ "SynchronizationMaster", "Object", "ReadOnly" },
	{ "ActiveStreams", "Collection", "ReadWrite" },
	{ "BaseZoomFactors", "Collection", "ReadOnly" },
	{ "BaseZoomFactorsByPortType", "Dictionary", "ReadOnly" },
	{ "MasterConfiguration", "Dictionary", "ReadWrite" },
	{ "MasterConfigurationSupportedKeys", "Collection", "ReadOnly" },
	{ "MaximumNumberOfSlaveStreamsWithFrameProcessingEnabled", "Number", "ReadOnly" },
	{ "MaximumNumberOfSlaveStreamsWithoutFrameSkipping", "Number", "ReadOnly" },
	{ "MinimumMasterToSlaveFrameRateRatio", "Number", "ReadOnly" },
	{ "MidFrameSynchronizationEnabled", "Boolean", "ReadOnly" },
	{ "ZoomFactorByPortTypeAndOutput", "Dictionary", "ReadWrite" },
	/* f42_02_sg_bravo_props */
	{ "BravoSwitchOverVideoZoomFactors", "Collection", "ReadOnly" },
	{ "SupportedConstituentDeviceTypes", "Collection", "ReadOnly" },
	{ "ConstituentDeviceTypes", "Collection", "ReadOnly" },
	{ "DeviceType", "Number", "ReadOnly" },
};

static OSStatus
sg_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct sync_group *sg = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key == NULL || out == NULL) {
		return ERR_PARAM;
	}
	if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(sg->supported);
	} else if (key_is(key, "SupportedStreams")) {
		value = CFRetain(sg->streams);
	} else if (key_is(key, "SynchronizationMaster")) {
		value = CFRetain(sg->master_stream);
	} else if (key_is(key, "ActiveStreams")) {
		value = CFRetain(sg->active_streams != NULL ? sg->active_streams : sg->streams);
	} else if (key_is(key, "BaseZoomFactorsByPortType")) {
		CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		double z_uw = 1.0, z_wide = 2.0;
		CFNumberRef nuw = CFNumberCreate(NULL, kCFNumberDoubleType, &z_uw);
		CFNumberRef nwide = CFNumberCreate(NULL, kCFNumberDoubleType, &z_wide);
		if (port_uw != NULL) CFDictionarySetValue(d, port_uw, nuw);
		if (port_back != NULL) CFDictionarySetValue(d, port_back, nwide);
		CFRelease(nuw);
		CFRelease(nwide);
		value = d;
	} else if (key_is(key, "BaseZoomFactors")) {
		double z_wide = 2.0, z_uw = 1.0;
		CFNumberRef nwide = CFNumberCreate(NULL, kCFNumberDoubleType, &z_wide);
		CFNumberRef nuw = CFNumberCreate(NULL, kCFNumberDoubleType, &z_uw);
		const void *vals[2] = { nwide, nuw };
		value = CFArrayCreate(NULL, vals, 2, &kCFTypeArrayCallBacks);
		CFRelease(nwide);
		CFRelease(nuw);
	} else if (key_is(key, "MasterConfigurationSupportedKeys")) {
		const void *ks[4] = {
			CFSTR("Master"),
			CFSTR("AutoExposureControlMaster"),
			CFSTR("AutoFocusControlMaster"),
			CFSTR("AutoWhiteBalanceControlMaster"),
		};
		value = CFArrayCreate(NULL, ks, 4, &kCFTypeArrayCallBacks);
	} else if (key_is(key, "MasterConfiguration")) {
		if (sg->master_cfg != NULL) {
			value = CFRetain(sg->master_cfg);
		} else {
			CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			if (port_back != NULL) CFDictionarySetValue(d, CFSTR("Master"), port_back);
			value = d;
		}
	} else if (key_is(key, "MaximumNumberOfSlaveStreamsWithFrameProcessingEnabled") ||
	           key_is(key, "MaximumNumberOfSlaveStreamsWithoutFrameSkipping") ||
	           key_is(key, "MinimumMasterToSlaveFrameRateRatio")) {
		int one = 1;
		value = CFNumberCreate(NULL, kCFNumberIntType, &one);
	} else if (key_is(key, "MidFrameSynchronizationEnabled")) {
		value = CFRetain(kCFBooleanFalse);
	} else if (key_is(key, "ZoomFactorByPortTypeAndOutput")) {
		value = sg->zoom_by_port != NULL ? CFRetain(sg->zoom_by_port) :
		    CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	} else if (key_is(key, "BravoSwitchOverVideoZoomFactors")) { /* f42_02_sg_bravo_copy */
		int sw = VAYU_F42_SWITCHOVER_INT;
		CFNumberRef nsw = CFNumberCreate(NULL, kCFNumberIntType, &sw);
		const void *vals[1] = { nsw };
		value = CFArrayCreate(NULL, vals, 1, &kCFTypeArrayCallBacks);
		CFRelease(nsw);
	} else if (key_is(key, "SupportedConstituentDeviceTypes") || key_is(key, "ConstituentDeviceTypes")) {
		int dt_uw = VAYU_F42_FCS_DEV_TYPE_ULTRAWIDE, dt_w = VAYU_F42_FCS_DEV_TYPE_WIDE;
		CFNumberRef nuw = CFNumberCreate(NULL, kCFNumberIntType, &dt_uw);
		CFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &dt_w);
		const void *vals[2] = { nuw, nw };
		value = CFArrayCreate(NULL, vals, 2, &kCFTypeArrayCallBacks);
		CFRelease(nuw);
		CFRelease(nw);
	} else if (key_is(key, "DeviceType")) {
		int dt = VAYU_F42_FCS_DEV_TYPE_DUAL_WIDE;
		value = CFNumberCreate(NULL, kCFNumberIntType, &dt);
	} else {
		say_once("vayu_cam_05x: sg no answer", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	say_once("vayu_cam_05x: sg answered", key, value);
	*(CFTypeRef *)out = value;
	return 0;
}

static bool
sg_extract_port_zoom(CFTypeRef entry, float *zoom_out)
{
	if (entry == NULL || zoom_out == NULL) return false;
	if (CFGetTypeID(entry) == CFNumberGetTypeID()) {
		float v = 1.0f;
		CFNumberGetValue((CFNumberRef)entry, kCFNumberFloatType, &v);
		*zoom_out = v;
		return true;
	}
	if (CFGetTypeID(entry) == CFDictionaryGetTypeID()) {
		CFDictionaryRef d = (CFDictionaryRef)entry;
		CFIndex cnt = CFDictionaryGetCount(d);
		if (cnt <= 0 || cnt > 16) return false;
		const void *vals[16];
		CFDictionaryGetKeysAndValues(d, NULL, vals);
		for (CFIndex i = 0; i < cnt; i++) {
			if (vals[i] != NULL && CFGetTypeID(vals[i]) == CFNumberGetTypeID()) {
				float v = 1.0f;
				CFNumberGetValue((CFNumberRef)vals[i], kCFNumberFloatType, &v);
				*zoom_out = v;
				return true;
			}
		}
	}
	return false;
}

/* f40 N05 Bug 3 + Bug 4 fixes: rear_running-gated MasterConfiguration + ZoomFactorByPortTypeAndOutput */
static OSStatus
sg_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct sync_group *sg = derived_storage(o);

	if (key == NULL) {
		return ERR_PARAM;
	}
	say_once("vayu_cam_05x: sg set", key, value);
	if (key_is(key, "ActiveStreams") && value != NULL && CFGetTypeID(value) == CFArrayGetTypeID()) {
		bool has_wide = false, has_uw = false;
		if (sg->active_streams != NULL) CFRelease(sg->active_streams);
		sg->active_streams = (CFArrayRef)CFRetain(value);
		for (CFIndex i = 0; i < CFArrayGetCount(sg->active_streams); i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(sg->active_streams, i);
			struct stream *rs = st != NULL ? stream_of(st) : NULL;
			if (rs != NULL && rs->camera->sensor == 1) has_wide = true;
			if (rs != NULL && rs->camera->sensor == 3) has_uw = true;
		}
		if (vayu_05x_f40_harden_on()) {
			int target = 0;
			if (has_wide && !has_uw) target = 1;
			else if (has_uw && !has_wide) target = 3;
			else if (has_wide && has_uw && sg->master_cfg != NULL) {
				CFTypeRef mp = CFDictionaryGetValue(sg->master_cfg, CFSTR("Master"));
				if (mp != NULL && port_uw != NULL && CFEqual(mp, port_uw)) target = 3;
				else if (mp != NULL && port_back != NULL && CFEqual(mp, port_back)) target = 1;
			}
			if (target != 0) {
				bool rear_run = vayu_rear_running();
				vayu_select_sensor(target, rear_run);
			}
		} else if (CFArrayGetCount(sg->active_streams) == 1) {
			CMBaseObjectRef only = (CMBaseObjectRef)CFArrayGetValueAtIndex(sg->active_streams, 0);
			if (only != NULL) {
				struct stream *rs = stream_of(only);
				if (rs != NULL && (rs->camera->sensor == 1 || rs->camera->sensor == 3)) {
					vayu_select_sensor((int)rs->camera->sensor, false);
				}
			}
		}
	} else if (key_is(key, "MasterConfiguration") && value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
		if (sg->master_cfg != NULL) CFRelease(sg->master_cfg);
		sg->master_cfg = (CFDictionaryRef)CFRetain(value);
		CFTypeRef master = CFDictionaryGetValue(sg->master_cfg, CFSTR("Master"));
		int target = 0;
		if (master != NULL && port_uw != NULL && CFEqual(master, port_uw)) target = 3;
		else if (master != NULL && port_back != NULL && CFEqual(master, port_back)) target = 1;
		if (target != 0) {
			if (vayu_05x_f40_harden_on()) {
				bool rear_run;
				CMBaseObjectRef old_obj = NULL;
				pthread_mutex_lock(&switch_lock);
				rear_run = vayu_rear_running_locked();
				if (!vayu_05x_f40_inited) {
					vayu_05x_f40_init(&vayu_05x_f40, vayu_dualwide_session, vayu_desired_sensor);
					vayu_05x_f40_inited = true;
				}
				vayu_05x_f40.rear_running = rear_run;
				(void)vayu_05x_f40_on_master_cfg(&vayu_05x_f40, target, vayu_05x_f40_now_ms());
				old_obj = vayu_find_stream_locked(target == 1 ? 3 : 1);
				pthread_mutex_unlock(&switch_lock);
				vayu_select_sensor(target, rear_run);
				if (old_obj != NULL) {
					(void)vayu_apply_zoom_to_stream(old_obj, 1.0f);
				}
			} else {
				vayu_select_sensor(target, false);
			}
		}
	} else if (key_is(key, "ZoomFactorByPortTypeAndOutput") && value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
		CFDictionaryRef zd = (CFDictionaryRef)value;
		if (sg->zoom_by_port != NULL) CFRelease(sg->zoom_by_port);
		sg->zoom_by_port = (CFDictionaryRef)CFRetain(zd);
		if (vayu_05x_f40_harden_on()) {
			float z_wide = 1.0f, z_uw = 1.0f;
			bool has_wide = port_back != NULL && sg_extract_port_zoom(CFDictionaryGetValue(zd, port_back), &z_wide);
			bool has_uw = port_uw != NULL && sg_extract_port_zoom(CFDictionaryGetValue(zd, port_uw), &z_uw);
			if (has_wide || has_uw) {
				CMBaseObjectRef wide_obj = NULL, uw_obj = NULL;
				float norm_wide = 1.0f, norm_uw = 1.0f;
				pthread_mutex_lock(&switch_lock);
				if (!vayu_05x_f40_inited) {
					vayu_05x_f40_init(&vayu_05x_f40, vayu_dualwide_session, vayu_desired_sensor);
					vayu_05x_f40_inited = true;
				}
				vayu_05x_f40.dualwide_session = vayu_dualwide_session;
				(void)vayu_05x_f40_on_zoom_by_port(&vayu_05x_f40, has_wide, z_wide, has_uw, z_uw, vayu_05x_f40_now_ms());
				norm_wide = vayu_05x_f40.wide.zoom;
				norm_uw = vayu_05x_f40.uw.zoom;
				wide_obj = vayu_find_stream_locked(1);
				uw_obj = vayu_find_stream_locked(3);
				pthread_mutex_unlock(&switch_lock);
				if (has_wide && wide_obj != NULL) (void)vayu_apply_zoom_to_stream(wide_obj, norm_wide);
				if (has_uw && uw_obj != NULL) (void)vayu_apply_zoom_to_stream(uw_obj, norm_uw);
			}
		}
	}
	return 0;
}

static OSStatus sg_invalidate(CMBaseObjectRef o) { (void)o; return 0; }

static void
sg_finalize(CMBaseObjectRef o)
{
	struct sync_group *sg = derived_storage(o);
	if (sg->streams) CFRelease(sg->streams);
	if (sg->master_stream) CFRelease(sg->master_stream);
	if (sg->active_streams) CFRelease(sg->active_streams);
	if (sg->master_cfg) CFRelease(sg->master_cfg);
	if (sg->zoom_by_port) CFRelease(sg->zoom_by_port);
	if (sg->supported) CFRelease(sg->supported);
}

static CFStringRef
sg_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<HakiosSyncStreamsGroup: Wide + UltraWide>"));
}

static const struct base_class sg_base = {
	1, sizeof(struct sync_group), NULL, sg_invalidate, sg_finalize, sg_description, sg_copy_property, sg_set_property,
	NULL, NULL, NULL
};
static const struct { size_t version; void *r1, *r2, *r3; } sg_derived = { 1, NULL, NULL, NULL };
static const struct vtable sg_vtable = { NULL, &sg_base, &sg_derived };

static CMBaseObjectRef
sg_create(CFAllocatorRef allocator, CMBaseObjectRef wide_stream, CMBaseObjectRef uw_stream)
{
	CMBaseObjectRef obj = NULL;
	struct sync_group *sg;
	const void *pair[2];

	if (sync_group_class_id == NULL) {
		say("vayu_cam_05x: FigCaptureSynchronizedStreamsGroupGetClassID not found");
		return NULL;
	}
	if (derived_create(allocator, &sg_vtable, sync_group_class_id(), &obj) != 0 || obj == NULL) {
		say("vayu_cam_05x: CMDerivedObjectCreate for sync_group failed");
		return NULL;
	}
	sg = derived_storage(obj);
	memset(sg, 0, sizeof(*sg));
	pair[0] = wide_stream;
	pair[1] = uw_stream;
	sg->streams = CFArrayCreate(NULL, pair, 2, &kCFTypeArrayCallBacks);
	sg->master_stream = (CMBaseObjectRef)CFRetain(wide_stream);
	sg->active_streams = (CFArrayRef)CFRetain(sg->streams);
	sg->supported = supported(sg_props, sizeof(sg_props) / sizeof(sg_props[0]));
	say("vayu_cam_05x: created native FigCaptureSynchronizedStreamsGroup (Wide + UltraWide)");
	return obj;
}

static OSStatus
device_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct device *d = derived_storage(o);
	CFTypeRef value = NULL, extra;

	(void)allocator;
	if ((extra = iris_prop_value(key)) != NULL) {
		iris_key_note("device: answered", key, extra);
		*(CFTypeRef *)out = CFRetain(extra);
		return 0;
	}
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups")) {
		if (d->sync_groups != NULL) {
			value = CFRetain(d->sync_groups);
			say_once("vayu_cam_05x: SupportedSynchronizedStreamsGroups (native object)", key, value);
		} else {
			value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
		}
	} else {
		iris_key_note("device: no answer for", key, NULL);
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	iris_key_note("device: answered", key, value);
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (not used)", key, value);
	return 0;
}

static unsigned requests, relinquishes;

static OSStatus
device_request_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	if (requests++ < 3) {
		say("device: streams asked for (%ld)%s", streams ? (long)CFArrayGetCount(streams) : 0L, options ? ", with options" : "");
		if (options != NULL) {
			say_once("device: the request's options", CFSTR("RequestStreams"), options);
		}
	}
	/*
	 * Requesting a stream is this device's cue to begin producing: mediaserverd's capture graph
	 * configures the stream (it installs the PrimaryScaler PixelBufferHandler) and then reserves the
	 * streams through here, but it never calls the FigCaptureStream start method, so start the stream's
	 * frame worker from the reservation. stream_start is idempotent (it no-ops when already running),
	 * and relinquish does not stop the worker, so the reservation thrash does not tear it down.
	 */
	if (streams != NULL) {
		CFIndex n = CFArrayGetCount(streams);
		bool has_s1 = false, has_s3 = false;

		for (CFIndex i = 0; i < n; i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);
			if (st != NULL) {
				uint32_t sid = stream_of(st)->camera->sensor;
				if (sid == 1) has_s1 = true;
				if (sid == 3) has_s3 = true;
			}
		}
		if (boot_arg("vayu_cam_05x=1")) { /* f46_09_launch_1x */
			bool was_dw = vayu_dualwide_session;
			vayu_dualwide_session = (has_s1 && has_s3);
			if (vayu_dualwide_session) {
				if (!was_dw || (vayu_desired_sensor != (int)VAYU_F46_HW_IMX582 && vayu_desired_sensor != (int)VAYU_F46_HW_OV8856)) {
					vayu_desired_sensor = (int)vayu_f46_launch_default().hw_sensor_id;
				}
				say("vayu_cam_05x: RequestStreams DualWide session (active sensor %d)", vayu_desired_sensor);
			} else if (has_s3 && !has_s1) {
				vayu_desired_sensor = 3;
				say("vayu_cam_05x: RequestStreams single UltraWide (sensor 3)");
			} else if (has_s1 && !has_s3) {
				vayu_desired_sensor = 1;
				say("vayu_cam_05x: RequestStreams single Wide (sensor 1)");
			}
			if (vayu_f41_cfg_get()->umbrella_f41) { /* f41_02_reqstreams_sync */
				pthread_mutex_lock(&switch_lock);
				if (!vayu_f41_dw_inited) {
					vayu_f41_dw_init(&vayu_f41_dw, vayu_dualwide_session, vayu_desired_sensor);
					vayu_f41_dw_inited = true;
				}
				vayu_f41_dw_on_request_streams(&vayu_f41_dw, has_s1, has_s3);
				vayu_05x_f40.dualwide_session = vayu_dualwide_session;
				vayu_05x_f40.desired_sensor = vayu_desired_sensor;
				pthread_mutex_unlock(&switch_lock);
			}
		}
		for (CFIndex i = 0; i < n; i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);

			if (st != NULL) {
				struct stream *rs = stream_of(st);
				if (boot_arg("vayu_cam_05x=1") && vayu_dualwide_session &&
				    (rs->camera->sensor == 1 || rs->camera->sensor == 3) &&
				    rs->camera->sensor != (uint32_t)vayu_desired_sensor) {
					say("vayu_cam_05x: RequestStreams DualWide skip sensor %u (active %d)",
					    rs->camera->sensor, vayu_desired_sensor);
					continue;
				}
				(void)stream_begin(st, false);
			}
		}
	}
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	(void)options;
	if (relinquishes++ < 3) {
		say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	} else if (relinquishes % 1000 == 0) {
		say("device: streams given back %u times", relinquishes);
	}
	return 0;
}

static OSStatus
device_invalidate(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static void
device_finalize(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);

	pthread_mutex_lock(&switch_lock);
	for (CFIndex i = 0; d->streams != NULL && i < CFArrayGetCount(d->streams); i++) {
		CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(d->streams, i);

		for (int j = 0; j < CAMERA_MAX; j++) {
			if (all_streams[j] == st) {
				all_streams[j] = NULL;
			}
		}
	}
	pthread_mutex_unlock(&switch_lock);
	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->sync_groups) {
		CFRelease(d->sync_groups);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
}

static CFStringRef
device_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<HakiosCaptureDevice: the POCO X5 Pro's wide camera>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* The vendor's device create function (as H10ISPCaptureDeviceCreate is called). */
OSStatus hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	static bool found, usable;
	CMBaseObjectRef device = NULL, stream[CAMERA_MAX];
	CFIndex count;
	struct device *d;
	bool uw, uw_kernel = false, uw_dev = false;

	(void)options;
	if (!found) {
		found = true;
		usable = find_functions();
	}
	if (!usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[0] = stream_create(allocator, &cameras[0], port_back)) == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[1] = stream_create(allocator, &cameras[1], port_front)) == NULL) {
		CFRelease(stream[0]);
		return ERR_UNSUPPORTED;
	}
	count = 2;
	/*
	 * The ultrawide: only when the kernel carries sensor 3 (vayu_cam_uw=1) and this image knows the
	 * super-wide port type. Otherwise the device is exactly the two-camera one it was.
	 */
	uw = port_uw != NULL && uw_from_boot_args(&uw_kernel, &uw_dev);
	if (uw) {
		if ((stream[2] = stream_create(allocator, &cameras[2], port_uw)) != NULL) {
			count = 3;
		} else {
			uw = false;
			say("the ultrawide's stream cannot be made: the device stays two cameras");
		}
	} else {
		say("the ultrawide is not offered (kernel vayu_cam_uw=1: %s, cam_uw_dev=1: %s, the port type: %s)",
		    uw_kernel ? "yes" : "no", uw_dev ? "yes" : "no", port_uw != NULL ? "yes" : "no");
	}
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		for (CFIndex i = 0; i < count; i++) {
			CFRelease(stream[i]);
		}
		say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)stream, count, &kCFTypeArrayCallBacks);
	pthread_mutex_lock(&switch_lock);
	memset(all_streams, 0, sizeof(all_streams));
	for (CFIndex i = 0; i < count; i++) {
		all_streams[i] = stream[i];     /* (kept by the device's array) */
	}
	pthread_mutex_unlock(&switch_lock);
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	iris_add_supported((CFMutableDictionaryRef)d->supported);
	if (count == 3 && boot_arg("vayu_cam_05x=1")) {
		CMBaseObjectRef sg = sg_create(allocator, stream[0], stream[2]);
		if (sg != NULL) {
			const void *arr[1] = { sg };
			d->sync_groups = CFArrayCreate(NULL, arr, 1, &kCFTypeArrayCallBacks);
			CFRelease(sg);
		}
	}
	for (CFIndex i = 0; i < count; i++) {
		CFRelease(stream[i]);
	}
	*out = device;
	if (count == 3) {
		say("the device made: 3 streams, the back camera, the front one and the ultrawide");
	} else {
		say("the device made: two streams, the back camera and the front one");
	}
	return 0;
}
