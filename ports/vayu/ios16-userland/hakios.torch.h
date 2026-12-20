/*
 * /dev/hakios-torch: the phone's flash LED module for iOS, as the camera's side of it is written
 * (the kernel's bsd/sys/hakios.torch.h, of which this is a copy; bsd/dev/hakios.torch.c behind
 * it, boot-arg torch=3).
 *
 * iOS's flashlight comes to FigFlashlight in mediaserverd and sets the capture stream's
 * "TorchLevel"; the stream writes the level to the node (thousandths of Android's current, 0 off) and
 * a read gives what is lit now.
 *
 * The movie's light (boot-arg vayu_cam_torch_sync=1, default 0) is the ioctl below: a level, how long
 * it may stay at it, and the time of the frame it is for. The camera_device.c's stream asks for it
 * before the movie's first frame and asks again every few frames while the movie goes on, so the
 * light is up before the first frame is taken, its ramp is measured against the frames' own clock,
 * and it goes off by itself when the ask stops (the recording ended, or the camera is gone). Without
 * the boot-arg the kernel refuses the ioctl (ENOTTY) and the node is the level-only one it was.
 */
#ifndef _SYS_HAKIOS_TORCH_H_
#define _SYS_HAKIOS_TORCH_H_

#include <stdint.h>

#define HAKIOS_TORCH_DEVICE     "/dev/hakios-torch"

struct hakios_torch_sync {
	uint32_t        level;
	uint32_t        hold_ms;
	uint64_t        stamp;
};

#define HAKIOS_TORCH_HOLD_MOST_MS       2000
#define HAKIOS_TORCH_HOLD_LEASE_MS      1000

#include <sys/ioccom.h>

#define HAKIOS_TORCH_SYNC              _IOW('t', 1, struct hakios_torch_sync)

#endif /* _SYS_HAKIOS_TORCH_H_ */
