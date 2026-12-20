/*
 * /dev/hakios-camera: the phone's wide camera for iOS (boot-arg cam=5; the kernel's bsd/dev/hakios.camera.c,
 * whose bsd/sys/hakios.camera.h this is a copy of).
 *
 *   open()   the first one powers the sensor up and starts its frames (the sensor's mode: boot-arg
 *            cam_mode, else the module file's 4000x3000 one); the last close puts everything down
 *            again, and so does a second without a read.
 *   read()   waits (at most a second) for the newest frame not read yet: a struct
 *            hakios_camera_frame, then as many of the frame's bytes as the buffer has room for.
 *            A buffer of the header's size learns the frame's size and nothing else is copied.
 *            EIO when the camera has had a fault: it stays off for the rest of the run.
 *   write()  commands: a struct hakios_camera_command, then what it says follows.
 *   ioctl()  one command, waited for: the vayu kernel's step 6 has the switch (HAKIOS_CAMERA_SWITCH
 *            below), which comes back once the camera asked for has its frames.
 */
#ifndef _SYS_HAKIOS_CAMERA_H_
#define _SYS_HAKIOS_CAMERA_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define HAKIOS_CAMERA_DEVICE           "/dev/hakios-camera"
#define HAKIOS_CAMERA_MAGIC            "RWFRAME1"

struct hakios_camera_frame {
	char            magic[8];       /* HAKIOS_CAMERA_MAGIC */
	uint32_t        header_bytes;   /* this structure's size: the frame's bytes follow */
	uint32_t        width, height;  /* pixels */
	uint32_t        stride;         /* bytes from one line to the next */
	uint32_t        format;         /* 1: MIPI RAW10, four pixels in five bytes */
	uint32_t        bayer;          /* the order of a 2x2 cell: 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t        black;          /* the black level, in 10-bit steps */
	uint64_t        sequence;       /* the frame's number since the sensor started, from 1 */
	uint64_t        time;           /* when the frame was done, in mach_absolute_time()'s units */
	uint32_t        exposure_lines; /* the exposure it was taken with, in lines ... */
	uint32_t        line_ns;        /* ... of this many nanoseconds */
	uint32_t        gain;           /* the sensor's analog gain register ... */
	uint32_t        gain_unity;     /* ... which is this for 1x */
	uint32_t        gain_max;       /* the most it may be given */
	uint32_t        frame_lines;    /* the frame's length in lines (frames a second: 1e9 / (frame_lines * line_ns)) */
	uint32_t        frame_lines_min; /* the mode's own length: the shortest frame */
	uint32_t        frame_lines_max; /* the longest frame it may be given */
	uint32_t        margin;         /* exposure_lines is at most frame_lines - margin */
	uint32_t        sensor;         /* which: 0 the macro, 1 the wide, 2 the front, 3 the ultra-wide camera */
	uint32_t        mode;           /* which of the sensor's modes these frames are (0 the usual one, 1 the full stills one;
	                                 * the vayu kernel's step 6: 0 res3/res2 1920x1080 / 1280x720, 1 res1 4000x3000 /
	                                 * 2592x1940). It takes the place of the old reserved[0]: the layout is unchanged. */
	uint32_t        focus;          /* the lens's position as last set, 0 (the furthest) to 1023: HAKIOS_CAMERA_NO_FOCUS where it
	                                 * has no motor (or it does not answer) */
	uint32_t        reserved[4];    /* [0] the sensor's own image orientation the frames were taken with (SMIA-CCS 0x0101:
	                                 * 0 nothing, 1 mirrored, 2 flipped, 3 both), for the picture that needs no half turn of its
	                                 * own; [1..3] zero */
};

#define HAKIOS_CAMERA_NO_FOCUS 0xffffffffu

/*
 * ioctl(): the switch that the SENSOR write only asks for, made and waited for -- the running
 * session ends, the camera and mode named here come up, and the call comes back once that
 * session's frames are there. Step 6 has it (a kernel without it answers ENOTTY, which is what the
 * userland's fallback to the write sees); a mode whose block is not in the image's vendor table,
 * or a bring-up that fails, is EINVAL and EIO. `frames' 0 is "the first frame".
 */
#define HAKIOS_CAMERA_SWITCH           _IOWR('h', 1, struct hakios_camera_switch)

struct hakios_camera_switch {
	uint32_t        sensor;         /* in: which, as in the frames' header (1 rear, 2 front, 3 ultrawide) */
	uint32_t        mode;           /* in: 0 the usual mode, 1 the full stills one */
	uint32_t        frames;         /* in: frames of the new session to wait for (0: the first one) */
	uint32_t        waited_ms;      /* out: how long the switch took, the old session's teardown included */
	uint32_t        started;        /* out: 1 the new session is up */
	uint32_t        reserved[3];
};

enum {
	HAKIOS_CAMERA_EXPOSURE = 1,    /* a: lines, b: gain, c: frame lines (0: the shortest that holds the exposure) */
	HAKIOS_CAMERA_KEEP = 2,        /* a picture for the host: a width, b height, c stride, d format (1 the frame's RAW10, 2 NV12,
	                                 * 3 BGRA); bytes follow */
	HAKIOS_CAMERA_SENSOR = 3,      /* another sensor: a which (as in the frames' header), b its mode (~0 or 0: the usual one,
	                                 * 1: the full stills one; anything else is EINVAL); the frames stop, everything goes down,
	                                 * and the next read starts the other one (one log line per switch) */
	HAKIOS_CAMERA_FOCUS = 4,       /* the lens to a: 0 (the furthest) to 1023, from the next frame or so */
};

struct hakios_camera_command {
	uint32_t        command;
	uint32_t        bytes;          /* of what follows this structure */
	uint32_t        a, b, c, d;
};

#endif /* _SYS_HAKIOS_CAMERA_H_ */
