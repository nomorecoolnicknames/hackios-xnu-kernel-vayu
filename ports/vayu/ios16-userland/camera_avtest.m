/*
 * camera_avtest: what cameras iOS lists for applications, as AVFoundation gives them: the video
 * devices, and every format of the default one (on this machine the device is libhakios.media.dylib's
 * in mediaserverd: camera_device.c, the kernel's /dev/hakios-camera, cam=5).
 *
 * usage: camera_avtest
 *
 * Frames are for applications in the foreground, as iOS has it: a program like this one is not
 * given any (its session is interrupted at once). Camera.app is the test for those (rc.jobs.camera).
 */
#import <AVFoundation/AVFoundation.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

int
main(void)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IOLBF, 0);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		NSArray *devices = [AVCaptureDevice devicesWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
		printf("camera_avtest: %lu video device(s)\n", (unsigned long)devices.count);
		for (AVCaptureDevice *d in devices) {
			printf("camera_avtest:   %s (%s), position %ld, %lu formats\n", d.localizedName.UTF8String, d.uniqueID.UTF8String,
			    (long)d.position, (unsigned long)d.formats.count);
		}
		{
			char args[4096] = "";
			size_t sz = sizeof(args) - 1;
			bool list_05x = sysctlbyname("kern.bootargs", args, &sz, NULL, 0) == 0 &&
			    (strstr(args, "vayu_cam_avtest_05x=1") != NULL ||
			     (strstr(args, "vayu_f38=1") != NULL && strstr(args, "vayu_cam_avtest_05x=0") == NULL));
			if (list_05x) {
				NSArray<AVCaptureDeviceType> *types = @[
					AVCaptureDeviceTypeBuiltInWideAngleCamera,
					AVCaptureDeviceTypeBuiltInUltraWideCamera,
					AVCaptureDeviceTypeBuiltInDualWideCamera,
				];
				AVCaptureDeviceDiscoverySession *ds = [AVCaptureDeviceDiscoverySession
				    discoverySessionWithDeviceTypes:types
				                          mediaType:AVMediaTypeVideo
				                           position:AVCaptureDevicePositionUnspecified];
				printf("camera_avtest: discovery session: %lu device(s)\n", (unsigned long)ds.devices.count);
				for (AVCaptureDevice *d in ds.devices) {
					printf("camera_avtest:   [%s] %s (%s), pos %ld, %lu formats\n",
					    d.deviceType.UTF8String, d.localizedName.UTF8String, d.uniqueID.UTF8String,
					    (long)d.position, (unsigned long)d.formats.count);
				}
			}
		}
		AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
		if (device == nil) {
			printf("camera_avtest: no default video device\n");
			if (geteuid() == 0) {
				printf("camera_avtest: hint: running as uid 0 in (system) domain; mediaserverd serves "
				    "com.apple.coremedia.capturesource in user/501 — retry via: "
				    "launchctl asuser 501 /redwood/bin/camera_avtest\n");
			}
			return 1;
		}
		for (AVCaptureDeviceFormat *f in device.formats) {
			printf("camera_avtest:   format %s\n", f.description.UTF8String);
		}
		printf("camera_avtest: the default device's active format: %s\n", device.activeFormat.description.UTF8String);
		return 0;
	}
}
