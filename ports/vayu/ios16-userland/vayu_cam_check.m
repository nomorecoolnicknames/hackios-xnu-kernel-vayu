/*
 * vayu_cam_check: the phone's cameras through the whole userland stack, one phase at a time, each frame
 * printed as it comes, so that a run on the phone says at once whether the frames are real pictures.
 *
 * usage: vayu_cam_check [FRAMES] [PHASES]
 *   FRAMES: frames per phase, default 12 (or the boot argument vayu_cam_check_frames=N).
 *   PHASES: which one, of wide0 (sensor 1, mode 0, its 1920x1080 res3), wide1 (sensor 1, mode 1, its
 *           res1 4000x3000), front (sensor 2, its usual 1280x720), uw (sensor 3, the ultrawide OV8856,
 *           which needs the kernel's vayu_cam_uw=1) or all (the default: the first three, and the
 *           ultrawide when the kernel was booted with vayu_cam_uw=1).
 *
 * Every frame goes through src/camera_isp.c's pipeline -- isp_measure() for its levels, isp_awb() for
 * the white balance, isp_tune() for the colour matrix and the lens shading of the sensor's own tuning
 * (fw/camera-<sensor>.isp), isp_ae() for the next exposure, and a picture, at half the frame's size:
 * isp_render_nv12_half() for a preview phase and isp_render_still_nv12() for a stills one, the latter
 * through cam_hdr=1's stack when the kernel was booted with it. What a phase prints, once a frame:
 *
 *   levels     R, G and B above black, the black level, the level 1 % of the cells are above, and the
 *              histogram's 16 bins of green -- a dark frame is a wall of cells in the first bin
 *   sharpness  isp_sharpness() of the middle third: the same scene has the same value at any exposure,
 *              a defocused lens a smaller one (that is what the focus phase's sweep shows)
 *   picture    the rendered NV12's mean and its brightest code, and how many of its frames came out
 *              black (a pipeline that did not run leaves a black picture, whatever the frame was)
 *   frames     the sequence numbers the kernel gives (a gap is a frame the driver dropped), the reads'
 *              errors with their errno, and how long the phase took
 *
 * The focus phase (the rear camera, stills mode) is a boot argument of its own, vayu_cam_check_focus=1
 * (default 0: the lens is not moved at all): 9 positions of the DW9800 from 0 to 1023, and the
 * sharpness at each, so that a run shows on the phone that the motor changes the picture. With the
 * kernel's own sweep on (vayu_cam_af2=1) the tool does not move the lens: the kernel's "af2: sample"
 * lines are the curve, and the lens is left to it.
 *
 * CSI PHY errors are not a userland counter: the kernel counts them in its own session (bsd/dev/
 * vayu_camera.c's timeout and fault lines in the loader's log, and read()'s EIO once the camera has
 * faulted), so what a phase can say about them here is its reads' failures and its sequence gaps.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <unistd.h>
#include "camera_isp.h"
#include "hakios.torch.h" /* f43_01_cam_check_hdr */
#include "cam_flash_f43_logic.h"

static volatile sig_atomic_t vayu_f43_torch_fd = -1;

static void
vayu_f43_torch_off_raw(void)
{
	int fd = (int)vayu_f43_torch_fd;
	if (fd >= 0) {
		vayu_f43_torch_fd = -1;
		struct hakios_torch_sync off = { .level = 0u, .hold_ms = 0u, .stamp = 0ULL };
		uint32_t zero = 0u;
		if (ioctl(fd, HAKIOS_TORCH_SYNC, &off) != 0) {
			(void)write(fd, &zero, sizeof(zero));
		}
		close(fd);
	}
}

static void
vayu_f43_torch_atexit(void)
{
	vayu_f43_torch_off_raw();
}

static void
vayu_f43_torch_sig_handler(int sig)
{
	vayu_f43_torch_off_raw();
	signal(sig, SIG_DFL);
	raise(sig);
}

static bool
vayu_f43_torch_open_guarded(void)
{
	static bool handlers_installed;
	if (!handlers_installed) {
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = vayu_f43_torch_sig_handler;
		sigemptyset(&sa.sa_mask);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGTERM, &sa, NULL);
		atexit(vayu_f43_torch_atexit);
		handlers_installed = true;
	}
	if (vayu_f43_torch_fd < 0) {
		int fd = open(HAKIOS_TORCH_DEVICE, O_RDWR);
		if (fd < 0) {
			printf("vayu_cam_check: cannot open %s: %s\n", HAKIOS_TORCH_DEVICE, strerror(errno));
			return false;
		}
		vayu_f43_torch_fd = fd;
	}
	return true;
}

static bool
vayu_f43_torch_pulse(uint32_t permille, uint32_t hold_ms)
{
	int fd = (int)vayu_f43_torch_fd;
	uint32_t lvl = vayu_f43_clamp_flash_permille(permille);
	struct hakios_torch_sync sync = {
		.level = lvl,
		.hold_ms = lvl != 0u ? hold_ms : 0u,
		.stamp = 0ULL,
	};
	if (fd < 0) {
		return false;
	}
	if (ioctl(fd, HAKIOS_TORCH_SYNC, &sync) == 0) {
		printf("vayu_cam_check: torch HAKIOS_TORCH_SYNC level=%u hold_ms=%u OK\n", lvl, sync.hold_ms);
		return true;
	}
	if (errno == ENOTTY) {
		if (write(fd, &lvl, sizeof(lvl)) == (ssize_t)sizeof(lvl)) {
			printf("vayu_cam_check: torch write(%u) fallback OK (ENOTTY)\n", lvl);
			return true;
		}
	}
	printf("vayu_cam_check: torch level=%u FAILED (%s)\n", lvl, strerror(errno));
	return false;
}

static const char *const sensor_names[4] = { "macro", "wide", "front", "ultra-wide" };

static double
ms_since(uint64_t then)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)(mach_absolute_time() - then) * tb.numer / tb.denom / 1e6;
}

static uint32_t
boot_arg_num(const char *arguments, const char *name, uint32_t fallback)
{
	const char *at = strstr(arguments, name);

	if (at == NULL) {
		return fallback;
	}
	at += strlen(name);
	return *at >= '0' && *at <= '9' ? (uint32_t)strtoul(at, NULL, 10) : fallback;
}

/* what the kernel's boot arguments say about the cameras (the sysctl camera_device.c reads too) */
static void
read_boot_args(char *arguments, size_t bytes)
{
	size_t size = bytes - 1;

	memset(arguments, 0, bytes);
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		arguments[0] = '\0';
	}
}

/* HAKIOS_CAMERA_SWITCH (the kernel's step 6): the session ends and the camera and mode asked for come up */
static bool
switch_camera(int device, unsigned sensor, unsigned mode)
{
	struct hakios_camera_switch sw = { .sensor = sensor, .mode = mode, .frames = 1 };

	if (ioctl(device, HAKIOS_CAMERA_SWITCH, &sw) == 0 && sw.started) {
		return true;
	}
	if (errno == ENOTTY) {
		struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = sensor, .b = mode };

		/* (a kernel without the ioctl: the write only asks, and the next read says what came) */
		if (write(device, &c, sizeof(c)) == (ssize_t)sizeof(c)) {
			return true;
		}
	}
	printf("vayu_cam_check: the %s camera (mode %u) did not come up: %s\n", sensor_names[sensor & 3], mode,
	    strerror(errno));
	return false;
}

/* the scene's light and colour temperature as the tuning measures them (camera_device.c's formulas) */
static float
scene_lux_index(const struct isp *isp, const struct hakios_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

static float
scene_cct(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;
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

/* the sensor's tuning (fw/camera-<sensor>.isp, tools/camtuning.py) when the image carries one */
static void
load_tuning(struct isp *isp, unsigned sensor, bool vayu)
{
	static const char *const hakios_names[4] = { "ov02b10", "s5khm2sd", "ov16a1q", "s5k4h7" };
	static const char *const vayu_names[4] = { NULL, "imx582", "s5k3t2", NULL };
	const char *const *names = vayu ? vayu_names : hakios_names;
	char path[96];

	if (sensor >= 4 || names[sensor] == NULL) {
		printf("vayu_cam_check: no tuning file known for sensor %u: no colour matrix, no lens shading\n", sensor);
		return;
	}
	snprintf(path, sizeof(path), "/redwood/fw/camera-%s.isp", names[sensor]);
	if (isp_load_tuning(isp, path)) {
		printf("vayu_cam_check: the %s's tuning from %s: %u light(s) of colour matrices, %u of lens shadings\n",
		    names[sensor], path, isp->tuning->ccm.lights, isp->tuning->lsc.lights);
	} else {
		printf("vayu_cam_check: no %s: the picture has no colour matrix and no lens shading\n", path);
	}
}

/* a picture's own levels, from the bytes the render wrote: a black picture is a wall of zeros */
static void
picture_levels(const uint8_t *y, size_t stride, uint32_t width, uint32_t height, double *mean, uint32_t *brightest)
{
	uint64_t sum = 0;
	uint32_t max = 0;

	for (uint32_t row = 0; row < height; row++) {
		const uint8_t *line = y + (size_t)row * stride;

		for (uint32_t x = 0; x < width; x++) {
			sum += line[x];
			max = line[x] > max ? line[x] : max;
		}
	}
	*mean = height != 0 ? (double)sum / ((double)width * height) : 0;
	*brightest = max;
}

/* what one phase measured over its frames */
struct phase_stats {
	double          mean[3], bright;
	uint32_t        hist[64];
	uint64_t        cells;
	float           sharp_sum, sharp_min, sharp_max;
	double          pic_mean_sum, pic_bright_sum;
	uint32_t        pic_frames, pic_black;
	uint32_t        frames, dropped, read_errors, black_frames;
	uint64_t        last_seq;
	double          seconds;
};

static void
report_histogram(const struct phase_stats *st)
{
	uint64_t bins[16];

	for (int i = 0; i < 16; i++) {
		bins[i] = st->hist[i * 4] + st->hist[i * 4 + 1] + st->hist[i * 4 + 2] + st->hist[i * 4 + 3];
	}
	printf("vayu_cam_check:   the histogram of green (16 bins of 64 codes, %% of the cells):");
	for (int i = 0; i < 16; i++) {
		printf(" %llu", st->cells != 0 ? (unsigned long long)(bins[i] * 100 / st->cells) : 0);
	}
	printf("\n");
}

/*
 * One phase: frames frames of one camera and mode through the pipeline. stills: the picture is the
 * stills' render of the frame (isp_render_still_nv12()) and, with cam_hdr=1, of a bracket of frames
 * merged (isp_set_hdr(), the stack aligned once); otherwise it is the preview's fast path
 * (isp_render_nv12_half()). Both at half the frame's size: what is measured here is the pipeline, not
 * a file. False when the phase got no frame at all.
 */
static bool
run_phase(int device, unsigned sensor, unsigned mode, bool stills, uint32_t frames, bool hdr_on, bool beauty,
    bool vayu, const char *ppm_path, double *green_mean_out) /* f43_01_run_phase_ppm */
{
	struct hakios_camera_frame head, *f;
	struct isp isp;
	struct phase_stats st;
	uint8_t *buffer = NULL, *picture = NULL, *uv = NULL;
	size_t bytes = 0, pic_bytes = 0;
	uint32_t last_pic_w = 0, last_pic_h = 0;
	uint64_t started;
	bool ok = true;
	ssize_t r;

	if (!switch_camera(device, sensor, mode)) {
		return false;
	}
	for (int tries = 0; (r = read(device, &head, sizeof(head))) < 0 && errno == EAGAIN && tries < 3; tries++) {
	}
	if (r != (ssize_t)sizeof(head) || memcmp(head.magic, HAKIOS_CAMERA_MAGIC, 8) != 0) {
		printf("vayu_cam_check: the %s camera (mode %u): no frame (%s)\n", sensor_names[sensor & 3], mode,
		    r < 0 ? strerror(errno) : "short header");
		return false;
	}
	bytes = sizeof(head) + (size_t)head.stride * head.height;
	buffer = malloc(bytes);
	if (buffer == NULL) {
		printf("vayu_cam_check: no room for a %zu-byte frame\n", bytes);
		return false;
	}
	isp_init(&isp);
	load_tuning(&isp, sensor, vayu);
	isp_set_beauty(&isp, beauty);
	if (hdr_on && stills) {
		const struct isp_hdr hdr = { .on = true, .tone = 0.8f, .shadows = 0.35f, .highlights = 0.7f };

		isp_set_hdr(&isp, &hdr);
	}
	memset(&st, 0, sizeof(st));
	st.sharp_min = 1e30f;
	started = mach_absolute_time();
	printf("vayu_cam_check: the %s camera (sensor %u, mode %u): %ux%u, stride %u, Bayer %u, black %u, %.2f "
	    "frames/s at the shortest; exposure %.2f ms (%u lines), gain %.2fx; %u frame(s) through the %s "
	    "pipeline%s%s%s\n", sensor_names[sensor & 3], head.sensor, head.mode, head.width, head.height,
	    head.stride, head.bayer, head.black, 1e9 / ((double)head.frame_lines_min * head.line_ns),
	    head.exposure_lines * (double)head.line_ns / 1e6, head.exposure_lines,
	    (double)head.gain / head.gain_unity, frames, isp.fast.neon ? "NEON" : "scalar", beauty ? ", beauty" : "",
	    hdr_on && stills ? ", HDR" : "", stills ? " (the stills' render)" : "");

	for (uint32_t got = 0; got < frames; got++) {
		struct isp_hdr_stack *stack = NULL;
		struct isp_stats s;
		const uint8_t *raw;
		float sharp, level = 0;
		uint32_t wants = hdr_on && stills ? ISP_HDR_FRAMES : 1, nread = 0;

		if (wants > 1 && (stack = isp_hdr_stack_new()) == NULL) {
			printf("vayu_cam_check: no room for an HDR stack of %u frames\n", wants);
			ok = false;
			break;
		}
		for (; nread < wants; nread++) {
			if (read(device, buffer, bytes) != (ssize_t)bytes) {
				int error = errno;

				printf("vayu_cam_check: a read gave less than %zu bytes: %s\n", bytes, strerror(error));
				st.read_errors++;
				ok = false;
				isp_hdr_stack_free(stack);
				if (error == EIO) {
					printf("vayu_cam_check: the camera has faulted: it stays off for this run\n");
					goto done;
				}
				break;
			}
			f = (struct hakios_camera_frame *)buffer;
			st.frames++;
			if (st.last_seq != 0 && f->sequence > st.last_seq + 1) {
				st.dropped += (uint32_t)(f->sequence - st.last_seq - 1);
			}
			st.last_seq = f->sequence;
			if (stack != NULL && !isp_hdr_stack_add(stack, f, buffer + f->header_bytes)) {
				break;          /* (another mode's frame, or no room: the bracket is what it has) */
			}
		}
		if (nread == 0) { /* f43_01_nread_fix */
			isp_hdr_stack_free(stack);
			break;
		}
		f = (struct hakios_camera_frame *)buffer;
		raw = (const uint8_t *)buffer + f->header_bytes;
		isp_measure(&isp, f, raw, &s);
		isp_awb(&isp, &s);
		isp_tune(&isp, scene_lux_index(&isp, f), scene_cct(&isp));
		sharp = isp_sharpness(f, raw, 0.334f, 0.334f, 0.666f, 0.666f, &level);
		if (s.mean[1] <= (double)f->black + 1.0) {
			st.black_frames++;
		}
		st.sharp_sum += sharp;
		st.sharp_min = sharp < st.sharp_min ? sharp : st.sharp_min;
		st.sharp_max = sharp > st.sharp_max ? sharp : st.sharp_max;
		for (int i = 0; i < 3; i++) {
			st.mean[i] += s.mean[i];
		}
		st.bright += s.bright;
		st.cells += s.cells;
		for (int i = 0; i < 64; i++) {
			st.hist[i] += s.hist[i];
		}
		{
			uint32_t w = (f->width / 2) & ~1u, h = (f->height / 2) & ~1u;
			size_t need = (size_t)w * h * 3 / 2 + 64;

			if (need > pic_bytes) {
				free(picture);
				free(uv);
				picture = malloc(need);
				uv = malloc(need);
				pic_bytes = need;
			}
			if (picture != NULL && uv != NULL) {
				if (stack != NULL) {
					isp_hdr_stack_align(&isp, stack);
					isp.hdr_stack = stack;
				}
				if (stills) {
					isp_render_still_nv12(&isp, f, raw, picture, w, uv, w, w, h, 0, h, false);
				} else {
					isp_render_nv12_half(&isp, f, raw, picture, w, uv, w, w, h, 0, h, false);
				}
				if (stack != NULL) {
					isp.hdr_stack = NULL;
				}
				double picture_mean;
				uint32_t picture_bright;

				picture_levels(picture, w, w, h, &picture_mean, &picture_bright);
				st.pic_mean_sum += picture_mean;
				st.pic_bright_sum += picture_bright;
				st.pic_frames++;
				st.pic_black += picture_bright < 8 ? 1 : 0;
				last_pic_w = w; /* f43_01_save_last_dims */
				last_pic_h = h;
				printf("vayu_cam_check: frame %llu of %u: R %.1f G %.1f B %.1f above black %u, 1 %% above "
				    "%.0f; sharpness %.4f (green %.0f); the %ux%u picture: mean %.1f, brightest %u; "
				    "exposure %.2f ms, gain %.2fx%s\n", f->sequence, frames, s.mean[0], s.mean[1], s.mean[2],
				    f->black, s.bright, sharp, level, w, h, picture_mean, picture_bright,
				    f->exposure_lines * (double)f->line_ns / 1e6, (double)f->gain / f->gain_unity,
				    nread > 1 ? " (a bracket's reference)" : "");
			}
		}
		{
			struct hakios_camera_command c;

			if (isp_ae(&isp, f, &s, &c) && write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
				printf("vayu_cam_check: the exposure was not taken: %s\n", strerror(errno));
			}
		}
		isp_hdr_stack_free(stack);
	}
	st.seconds = ms_since(started) / 1000;

done:
	if (st.frames == 0) {
		ok = false;
	} else {
		printf("vayu_cam_check: the %s camera (sensor %u, mode %u): %u frame(s) of %llu in %.2f s, %u dropped by "
		    "the driver, %u read error(s), %u at the black level\n", sensor_names[sensor & 3], sensor, mode,
		    st.frames, st.last_seq, st.seconds, st.dropped, st.read_errors, st.black_frames);
		printf("vayu_cam_check:   levels: R %.1f G %.1f B %.1f above black, 1 %% above %.0f\n",
		    st.mean[0] / st.frames, st.mean[1] / st.frames, st.mean[2] / st.frames, st.bright / st.frames);
		report_histogram(&st);
		printf("vayu_cam_check:   the middle third's sharpness: mean %.4f, %.4f to %.4f over the frames\n",
		    st.sharp_sum / st.frames, st.sharp_min, st.sharp_max);
		if (st.pic_frames != 0) {
			printf("vayu_cam_check:   the picture: mean %.1f of 255, brightest %.0f, %u of %u frame(s) black\n",
			    st.pic_mean_sum / st.pic_frames, st.pic_bright_sum / st.pic_frames, st.pic_black, st.pic_frames);
			if (st.pic_black == st.pic_frames) {
				printf("vayu_cam_check:   every picture came out black: the render did not run\n");
				ok = false;
			}
		}
		if (st.black_frames == st.frames) {
			printf("vayu_cam_check:   every frame is at the black level: the sensor is not exposed (or the "
			    "lens is covered)\n");
			ok = false;
		}
	}
	if (green_mean_out != NULL) { /* f43_01_dump_ppm */
		*green_mean_out = st.frames != 0 ? (st.mean[1] / st.frames) : 0.0;
	}
	if (ppm_path != NULL && picture != NULL && uv != NULL && last_pic_w > 0u && last_pic_h > 0u) {
		size_t wrote = vayu_f43_write_nv12_ppm(ppm_path, picture, last_pic_w, uv, last_pic_w, last_pic_w, last_pic_h);
		if (wrote > 0u) {
			printf("vayu_cam_check: saved RGB PPM %s (%ux%u, %zu bytes)\n", ppm_path, last_pic_w, last_pic_h, wrote);
		} else {
			printf("vayu_cam_check: FAILED to save RGB PPM %s\n", ppm_path);
		}
	}
	free(buffer);
	free(picture);
	free(uv);
	return ok;
}

/*
 * The lens swept by hand (vayu_cam_check_focus=1, default 0: no move at all): the DW9800's 9 positions
 * from 0 to 1023 and the sharpness at each, so that a run shows on the phone that the motor changes the
 * picture. It is the same write the userland's own focus makes (camera_device.c's af_go()), nothing of
 * the motor's own registers is touched; the kernel's sweep (vayu_cam_af2=1) is the one that does.
 */
static bool
focus_sweep(int device, uint32_t frames)
{
	static const uint32_t positions[] = { 0, 128, 256, 384, 512, 640, 768, 896, 1023 };
	struct hakios_camera_frame head;
	uint8_t *buffer;
	size_t bytes;
	float sharpest = -1;
	uint32_t at = 0;
	ssize_t r;

	for (int tries = 0; (r = read(device, &head, sizeof(head))) < 0 && errno == EAGAIN && tries < 3; tries++) {
	}
	if (r != (ssize_t)sizeof(head) || memcmp(head.magic, HAKIOS_CAMERA_MAGIC, 8) != 0) {
		printf("vayu_cam_check: the focus sweep: no frame to measure (%s)\n", r < 0 ? strerror(errno) : "short");
		return false;
	}
	bytes = sizeof(head) + (size_t)head.stride * head.height;
	buffer = malloc(bytes);
	if (buffer == NULL) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(positions) / sizeof(positions[0]); i++) {
		struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS, .a = positions[i] };
		float sharp = 0, level = 0;
		uint32_t got = 0;

		if (write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
			printf("vayu_cam_check: the lens did not take %u: %s\n", positions[i], strerror(errno));
			free(buffer);
			return false;
		}
		for (uint32_t k = 0; k < frames + 4 && got < frames; k++) {
			struct hakios_camera_frame *f;

			if (read(device, buffer, bytes) != (ssize_t)bytes) {
				continue;
			}
			f = (struct hakios_camera_frame *)buffer;
			if (f->focus != positions[i]) {
				continue;       /* (the frame before the lens was there) */
			}
			sharp = isp_sharpness(f, buffer + f->header_bytes, 0.334f, 0.334f, 0.666f, 0.666f, &level);
			got++;
		}
		if (got == 0) {
			printf("vayu_cam_check: the lens at %u of 1023: no frame of it (the motor's answer: %u)\n",
			    positions[i], head.focus);
			continue;
		}
		printf("vayu_cam_check: the lens at %u of 1023: sharpness %.4f (green %.0f), %u frame(s)\n",
		    positions[i], sharp, level, got);
		if (sharp > sharpest) {
			sharpest = sharp;
			at = positions[i];
		}
	}
	printf("vayu_cam_check: the sweep's peak: sharpness %.4f at %u of 1023\n", sharpest, at);
	free(buffer);
	return sharpest > 0;
}

int
main(int argc, char **argv) /* f43_01_cam_check_flash_main */
{
	char arguments[4096];
	uint32_t frames;
	bool vayu_uw, af2, hdr_on, beauty, focus, vayu, wide0 = true, wide1 = true, front = true, uw = false;
	bool flash_mode = false, save_ppm = false;
	const char *phases = "all";
	int device, failures = 0;

	read_boot_args(arguments, sizeof(arguments));
	vayu = strstr(arguments, "vayu_camera=") != NULL;
	frames = boot_arg_num(arguments, "vayu_cam_check_frames=", 12);
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "flash") == 0) {
			flash_mode = true;
			save_ppm = true;
			phases = "flash";
		} else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "save") == 0) {
			save_ppm = true;
		} else if (argv[i][0] >= '0' && argv[i][0] <= '9') {
			frames = (uint32_t)strtoul(argv[i], NULL, 10);
		} else {
			phases = argv[i];
		}
	}
	if (frames == 0 || frames > 240) {
		printf("vayu_cam_check: %u frames is not 1..240\n", frames);
		return 2;
	}
	vayu_uw = boot_arg_num(arguments, "vayu_cam_uw=", 0) != 0 || boot_arg_num(arguments, "vayu_cam_05x=", 0) != 0;
	af2 = boot_arg_num(arguments, "vayu_cam_af2=", 0) != 0;
	hdr_on = boot_arg_num(arguments, "cam_hdr=", 0) != 0;
	beauty = boot_arg_num(arguments, "cam_beauty=", 0) != 0;
	focus = boot_arg_num(arguments, "vayu_cam_check_focus=", 0) != 0;
	if (strcmp(phases, "wide0") == 0) {
		wide1 = front = false;
	} else if (strcmp(phases, "wide1") == 0) {
		wide0 = front = false;
	} else if (strcmp(phases, "front") == 0) {
		wide0 = wide1 = false;
	} else if (strcmp(phases, "uw") == 0) {
		wide0 = wide1 = front = false;
		uw = vayu_uw;
	} else if (strcmp(phases, "flash") == 0) {
		flash_mode = true;
		save_ppm = true;
		uw = vayu_uw;
	} else if (strcmp(phases, "all") != 0) {
		printf("vayu_cam_check: %s is not wide0, wide1, front, uw, flash, save or all\n", phases);
		return 2;
	} else {
		uw = vayu_uw;
	}
	if (!uw && strcmp(phases, "uw") == 0) {
		printf("vayu_cam_check: the ultrawide camera is the kernel's vayu_cam_uw=1: no phase for it\n");
		return 2;
	}
	printf("vayu_cam_check: %u frame(s) a phase (flash=%u save_ppm=%u); the kernel's boot arguments: vayu_camera=%s, vayu_cam_uw=%u, "
	    "vayu_cam_af2=%u, cam_beauty=%u, cam_hdr=%u, vayu_cam_check_focus=%u\n", frames,
	    flash_mode ? 1u : 0u, save_ppm ? 1u : 0u, vayu ? "set" : "not set",
	    vayu_uw, af2, beauty, hdr_on, focus);
	device = open(HAKIOS_CAMERA_DEVICE, O_RDWR);
	if (device < 0) {
		perror("vayu_cam_check: " HAKIOS_CAMERA_DEVICE);
		return 1;
	}
	if (flash_mode) {
		double dark_g = 0.0, lit_wide0_g = 0.0, lit_wide1_g = 0.0, lit_uw_g = 0.0, front_g = 0.0;
		bool torch_ok = vayu_f43_torch_open_guarded();
		printf("vayu_cam_check: [flash] measuring dark baseline on wide0 (torch OFF)...\n");
		(void)run_phase(device, 1, 0, false, frames < 3u ? frames : 3u, false, beauty, vayu,
		    "/private/var/tmp/vayu_cam_dark_baseline.ppm", &dark_g);
		printf("vayu_cam_check: [flash] dark baseline G=%.1f\n", dark_g);
		if (torch_ok) {
			(void)vayu_f43_torch_pulse(VAYU_F43_CHECK_TORCH_PERMILLE, VAYU_F43_CHECK_TORCH_HOLD_MS);
			usleep(80000);
		}
		if (!run_phase(device, 1, 0, false, frames, false, beauty, vayu,
		    "/private/var/tmp/vayu_cam_wide0.ppm", &lit_wide0_g)) {
			failures++;
		}
		if (torch_ok) {
			(void)vayu_f43_torch_pulse(VAYU_F43_CHECK_TORCH_PERMILLE, VAYU_F43_CHECK_TORCH_HOLD_MS);
		}
		if (!run_phase(device, 1, 1, true, frames, hdr_on, beauty, vayu,
		    "/private/var/tmp/vayu_cam_wide1.ppm", &lit_wide1_g)) {
			failures++;
		}
		if (uw) {
			if (torch_ok) {
				(void)vayu_f43_torch_pulse(VAYU_F43_CHECK_TORCH_PERMILLE, VAYU_F43_CHECK_TORCH_HOLD_MS);
			}
			if (!run_phase(device, 3, 0, false, frames, false, beauty, vayu,
			    "/private/var/tmp/vayu_cam_uw.ppm", &lit_uw_g)) {
				failures++;
			}
		}
		/* Unconditionally turn torch OFF before front sensor capture */
		vayu_f43_torch_off_raw();
		printf("vayu_cam_check: [flash] torch OFF; optical G delta: dark=%.1f -> wide0=%.1f (dG=%+.1f) wide1=%.1f uw=%.1f\n",
		    dark_g, lit_wide0_g, lit_wide0_g - dark_g, lit_wide1_g, lit_uw_g);
		if (!run_phase(device, 2, 0, false, frames, false, beauty, vayu,
		    "/private/var/tmp/vayu_cam_front.ppm", &front_g)) {
			failures++;
		}
		printf("vayu_cam_check: [flash] front (torch OFF) G=%.1f\n", front_g);
	} else {
		if (wide0 && !run_phase(device, 1, 0, false, frames, false, beauty, vayu,
		    save_ppm ? "/private/var/tmp/vayu_cam_wide0.ppm" : NULL, NULL)) {
			failures++;
		}
		if (wide1 && !run_phase(device, 1, 1, true, frames, hdr_on, beauty, vayu,
		    save_ppm ? "/private/var/tmp/vayu_cam_wide1.ppm" : NULL, NULL)) {
			failures++;
		}
		if (wide1 && focus) {
			if (af2) {
				printf("vayu_cam_check: vayu_cam_af2=1: the kernel sweeps the lens itself; its \"af2: sample\" "
				    "lines are the curve, and the lens is left to it\n");
			} else if (!focus_sweep(device, frames)) {
				failures++;
			}
		}
		if (front && !run_phase(device, 2, 0, false, frames, false, beauty, vayu,
		    save_ppm ? "/private/var/tmp/vayu_cam_front.ppm" : NULL, NULL)) {
			failures++;
		}
		if (uw && !run_phase(device, 3, 0, false, frames, false, beauty, vayu,
		    save_ppm ? "/private/var/tmp/vayu_cam_uw.ppm" : NULL, NULL)) {
			failures++;
		}
	}
	close(device);
	printf("vayu_cam_check: %s (%d phase(s) failed)\n",
	    failures == 0 ? "every phase gave its frames" : "a phase did not give its frames", failures);
	return failures == 0 ? 0 : 1;
}
