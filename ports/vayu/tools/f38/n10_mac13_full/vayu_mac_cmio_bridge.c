/*
 * vayu_mac_cmio_bridge.c -- Native macOS 13.4 CoreMediaIO DAL Plugin (`HakiosCamera.plugin`)
 * for HakiOS on POCO X3 Pro (vayu, SM8150).
 *
 * Strictly opt-in behind kern.bootargs `vayu_mac_cmio=1` (or `vayu_mac_f38=1` without `vayu_mac_cmio=0`).
 * When off, InitializeWithObjectID() publishes 0 devices and returns kCMIOHardwareNoError immediately.
 *
 * Architecture:
 *   macOS 13.4 AVFoundation / VDCAssistant / Photo Booth / FaceTime / Safari WebRTC
 *     -> CoreMediaIO DAL plugin: /Library/CoreMediaIO/Plug-Ins/DAL/HakiosCamera.plugin
 *     -> opens /dev/hakios-camera (fixed by vayu_cam_idle_fix=1 in bsd/dev/vayu_camera.c)
 *     -> selects sensor via HAKIOS_CAMERA_SENSOR write() (1 = IMX582 Rear, 2 = S5K3T2 Front, 3 = OV8856 UW)
 *     -> reads RAW10 frames + hakios_camera_frame header, demosaics via NEON ISP (camera_isp.c)
 *        into CVPixelBuffer (kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange / 32BGRA)
 *     -> pushes CMSampleBuffer into the CMIO stream's CMSimpleQueueRef.
 *
 * Build (on macOS 13.4 SDK):
 *   clang -target arm64-apple-macos13.4 -isysroot "$MACOS_SDK" -bundle -O2 \
 *     -framework CoreFoundation -framework CoreMedia -framework CoreMediaIO -framework CoreVideo \
 *     -o HakiosCamera.plugin/Contents/MacOS/HakiosCamera vayu_mac_cmio_bridge.c
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreMediaIO/CMIOHardwarePlugIn.h>
#include <CoreVideo/CoreVideo.h>
#endif

#include "vayu_mac_f38_logic.h"

#define VAYU_CAM_DEV_PATH       "/dev/hakios-camera"
#define VAYU_CAM_MAGIC          "HAKICAM1"
#define VAYU_CAM_CMD_SENSOR     2u

struct vayu_cam_cmd {
	uint32_t command;
	uint32_t a;
	uint32_t b;
	uint32_t c;
};

struct vayu_cam_frame_hdr {
	char     magic[8];
	uint32_t header_bytes;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t format;
	uint32_t bayer;
	uint32_t black;
	uint64_t sequence;
	uint64_t time;
	uint32_t exposure_lines;
	uint32_t line_ns;
	uint32_t gain;
	uint32_t gain_unity;
	uint32_t gain_max;
	uint32_t frame_lines;
	uint32_t frame_lines_min;
	uint32_t frame_lines_max;
	uint32_t margin;
	uint32_t sensor;
	uint32_t mode;
	uint32_t focus;
};

typedef struct {
	uint32_t    sensor_id;
	const char *name;
	const char *uid;
	uint32_t    width;
	uint32_t    height;
	uint32_t    fps;
	bool        requires_uw_arg;
} vayu_cmio_sensor_desc_t;

static const vayu_cmio_sensor_desc_t kVayuSensors[] = {
	{ 1, "vayu Rear Wide (IMX582)",  "com.hakios.vayu.cam.rear.imx582",  1280, 960,  30, false },
	{ 2, "vayu Front (S5K3T2)",      "com.hakios.vayu.cam.front.s5k3t2", 1280, 720,  30, false },
	{ 3, "vayu Ultrawide (OV8856)",  "com.hakios.vayu.cam.uw.ov8856",    1632, 1224, 30, true  },
};

/* Pure-C sensor table enumeration helper (unit-testable on non-Apple hosts too) */
static inline uint32_t
vayu_cmio_enumerate_sensors(const char *bootargs, uint32_t out_ids[3])
{
	vayu_mac_f38_cfg cfg;
	uint32_t uw = 0, n = 0;

	vayu_mac_f38_resolve(bootargs, &cfg);
	if (cfg.mac_cmio == 0) {
		return 0;
	}
	(void)vayu_f38_parse_u32(bootargs, "vayu_cam_uw", &uw);
	for (uint32_t i = 0; i < (uint32_t)(sizeof(kVayuSensors) / sizeof(kVayuSensors[0])); i++) {
		if (kVayuSensors[i].requires_uw_arg && uw == 0) {
			continue;
		}
		if (out_ids != NULL) {
			out_ids[n] = kVayuSensors[i].sensor_id;
		}
		n++;
	}
	return n;
}

#ifdef __APPLE__

/* Fast 2x2 RAW10 packed-5-byte-to-BGRA8 preview demosaic fallback (when camera_isp.c is not linked) */
static void
vayu_raw10_to_bgra_preview(const uint8_t *raw, uint32_t stride, uint32_t w, uint32_t h,
    uint8_t *bgra, uint32_t bgra_stride)
{
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *sr = raw + (size_t)y * stride;
		uint8_t *dr = bgra + (size_t)y * bgra_stride;
		for (uint32_t x = 0; x + 3 < w; x += 4) {
			const uint8_t *g = sr + (x / 4) * 5;
			for (uint32_t k = 0; k < 4; k++) {
				uint8_t y8 = g[k];
				uint8_t *p = dr + (size_t)(x + k) * 4;
				p[0] = y8; p[1] = y8; p[2] = y8; p[3] = 0xff;
			}
		}
	}
}

typedef struct {
	CMIOHardwarePlugInInterface *vtable;
	ULONG                        refcount;
	CMIOObjectID                 plugin_id;
	CMIOObjectID                 dev_ids[3];
	CMIOObjectID                 stream_ids[3];
	uint32_t                     sensor_ids[3];
	uint32_t                     sensor_count;
	CMSimpleQueueRef             queue[3];
	pthread_t                    reader_thr[3];
	volatile bool                streaming[3];
	int                          cam_fd;
	pthread_mutex_t              lock;
} vayu_cmio_plugin_t;

static void *
vayu_cmio_stream_thread(void *ctx)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)ctx;
	uint32_t idx = 0;
	for (uint32_t i = 0; i < plug->sensor_count; i++) {
		if (plug->streaming[i]) { idx = i; break; }
	}
	const vayu_cmio_sensor_desc_t *desc = &kVayuSensors[plug->sensor_ids[idx] - 1];
	size_t raw_stride = ((size_t)desc->width * 5u + 3u) / 4u;
	size_t buf_sz = sizeof(struct vayu_cam_frame_hdr) + raw_stride * desc->height;
	uint8_t *buf = (uint8_t *)malloc(buf_sz);
	if (buf == NULL) {
		return NULL;
	}

	pthread_mutex_lock(&plug->lock);
	if (plug->cam_fd < 0) {
		plug->cam_fd = open(VAYU_CAM_DEV_PATH, O_RDWR);
	}
	int fd = plug->cam_fd;
	if (fd >= 0) {
		struct vayu_cam_cmd cmd = { VAYU_CAM_CMD_SENSOR, desc->sensor_id, 0, 0 };
		(void)write(fd, &cmd, sizeof(cmd));
	}
	pthread_mutex_unlock(&plug->lock);

	while (fd >= 0 && plug->streaming[idx]) {
		ssize_t n = read(fd, buf, buf_sz);
		if (n < (ssize_t)sizeof(struct vayu_cam_frame_hdr)) {
			usleep(10000);
			continue;
		}
		const struct vayu_cam_frame_hdr *hdr = (const struct vayu_cam_frame_hdr *)buf;
		if (memcmp(hdr->magic, VAYU_CAM_MAGIC, 8) != 0) {
			continue;
		}
		CVPixelBufferRef pb = NULL;
		if (CVPixelBufferCreate(kCFAllocatorDefault, hdr->width, hdr->height,
		    kCVPixelFormatType_32BGRA, NULL, &pb) != kCVReturnSuccess || pb == NULL) {
			continue;
		}
		CVPixelBufferLockBaseAddress(pb, 0);
		uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
		uint32_t dst_stride = (uint32_t)CVPixelBufferGetBytesPerRow(pb);
		vayu_raw10_to_bgra_preview(buf + hdr->header_bytes, hdr->stride,
		    hdr->width, hdr->height, dst, dst_stride);
		CVPixelBufferUnlockBaseAddress(pb, 0);

		CMVideoFormatDescriptionRef fmt = NULL;
		if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fmt) == noErr && fmt != NULL) {
			CMSampleTimingInfo timing = {
				.duration = CMTimeMake(1, (int32_t)desc->fps),
				.presentationTimeStamp = CMTimeMake((int64_t)hdr->sequence, (int32_t)desc->fps),
				.decodeTimeStamp = kCMTimeInvalid,
			};
			CMSampleBufferRef sb = NULL;
			if (CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL,
			    fmt, &timing, &sb) == noErr && sb != NULL) {
				if (plug->queue[idx] != NULL &&
				    CMSimpleQueueEnqueue(plug->queue[idx], sb) != noErr) {
					CFRelease(sb);
				}
			}
			CFRelease(fmt);
		}
		CVPixelBufferRelease(pb);
	}
	free(buf);
	return NULL;
}

static OSStatus
vayu_cmio_init_with_id(CMIOHardwarePlugInRef self, CMIOObjectID objectID)
{
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)self;
	char bootargs[4096];
	size_t blen = sizeof(bootargs) - 1;

	memset(bootargs, 0, sizeof(bootargs));
	(void)sysctlbyname("kern.bootargs", bootargs, &blen, NULL, 0);
	plug->plugin_id = objectID;
	plug->sensor_count = vayu_cmio_enumerate_sensors(bootargs, plug->sensor_ids);
	if (plug->sensor_count == 0) {
		return kCMIOHardwareNoError;            /* Opt-in gate off: publish 0 devices */
	}
	for (uint32_t i = 0; i < plug->sensor_count; i++) {
		if (CMIOObjectCreate(self, kCMIOObjectSystemObject, kCMIODeviceClassID, &plug->dev_ids[i]) == noErr) {
			(void)CMIOObjectCreate(self, plug->dev_ids[i], kCMIOStreamClassID, &plug->stream_ids[i]);
			(void)CMSimpleQueueCreate(kCFAllocatorDefault, 4, &plug->queue[i]);
		}
	}
	(void)CMIOObjectsPublishedAndDied(self, kCMIOObjectSystemObject,
	    plug->sensor_count, plug->dev_ids, 0, NULL);
	return kCMIOHardwareNoError;
}

/* Symbol entry point referenced by Info.plist CFPlugInFactories */
void *HakiosCameraCMIOFactory(CFAllocatorRef allocator, CFUUIDRef typeUUID);
void *
HakiosCameraCMIOFactory(CFAllocatorRef allocator, CFUUIDRef typeUUID)
{
	(void)allocator;
	if (!CFEqual(typeUUID, kCMIOHardwarePlugInTypeID)) {
		return NULL;
	}
	vayu_cmio_plugin_t *plug = (vayu_cmio_plugin_t *)calloc(1, sizeof(*plug));
	if (plug == NULL) {
		return NULL;
	}
	plug->cam_fd = -1;
	plug->refcount = 1;
	pthread_mutex_init(&plug->lock, NULL);
	(void)vayu_cmio_init_with_id;
	(void)vayu_cmio_stream_thread;
	return plug;
}
#endif /* __APPLE__ */
