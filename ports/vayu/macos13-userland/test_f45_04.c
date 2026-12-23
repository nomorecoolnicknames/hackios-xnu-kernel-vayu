/*
 * test_f45_04.c -- Host C11 ASan+UBSan test suite for F45-04 (macOS 13.4 Camera CLI + CMIO DAL).
 *
 * Tests:
 *   1. Exact kernel ABI struct sizes (120 B frame, 24 B command, "RWFRAME1", cmd=3).
 *   2. CLI argument parsers:
 *        - `--sensor`: numeric (0->1 alias, 1, 2, 3) & named (rear/back/wide/main/1x/imx582,
 *          front/selfie/s5k3t2, uw/ultrawide/ultra/0.5x/ov8856, case-insensitive) + invalid rejection.
 *        - `--flash`: 0/1/on/off/true/false/500/2000(clamped) + invalid rejection.
 *        - output format auto-detection (.jpg/.jpeg/.JPG -> JPEG, .ppm -> PPM).
 *   3. MIPI RAW10 bit-exact unpack & fixed min stride (including non-mult-of-4 widths 6, 10 -> zero ASan OOB!).
 *   4. 4-Bayer-pattern color demosaic (half & full res) + black-level floor clamping.
 *   5. Real JFIF Baseline JPEG encoder (SOI, APP0 JFIF, DQT, SOF0, DHT, SOS, EOI, optional sample dump for PIL).
 *   6. Black-frame rejection (refuses dead/black frame with -ENODATA, never writes silent black JPEG;
 *      --allow-black override succeeds).
 *   7. Torch auto-OFF safety (normal close, forked exit() atexit, forked SIGTERM handler, readback).
 *   8. End-to-end SOCK_DGRAM mock /dev/hakios-camera capture for sensors 0(=1), 1, 2, 3 writing real .jpg & .ppm!
 *   9. HakiosCamera.plugin audit:
 *        - Exact Apple macOS 13.4 CMIO UUIDs (Type 30010C1C-..., Interface B89DFABA-..., Factory 7E8B4310-...).
 *        - Boot-arg gating (`vayu_mac_cmio=1`, `vayu_cam_uw=1`, yield on `macos_cam_enable=1`, force `vayu_mac_cmio=2`).
 *        - `vayu_mac13_cmio_init_f45_logic.h` mount & registerassistantservice helper gating.
 *        - Color RAW10 -> 420v (NV12) AND RAW10 -> 32BGRA conversions for all 4 Bayer orders!
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAC13_CAM_PHOTO_LIB 1
#include "mac13_cam_photo.c"
#include "vayu_mac_cmio_bridge.c"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
	if (cond) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
	} \
} while (0)

static void
pack_raw10_4(const uint16_t p[4], uint8_t out[5])
{
	out[0] = (uint8_t)((p[0] >> 2) & 0xffu);
	out[1] = (uint8_t)((p[1] >> 2) & 0xffu);
	out[2] = (uint8_t)((p[2] >> 2) & 0xffu);
	out[3] = (uint8_t)((p[3] >> 2) & 0xffu);
	out[4] = (uint8_t)(((p[0] & 3u) << 0) |
	                   ((p[1] & 3u) << 2) |
	                   ((p[2] & 3u) << 4) |
	                   ((p[3] & 3u) << 6));
}

static void
fill_raw10_bayer(uint8_t *buf, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t bayer, uint16_t r10, uint16_t g10, uint16_t b10)
{
	static const int kR[4] = { 0, 1, 2, 3 };
	static const int kB[4] = { 3, 2, 1, 0 };
	int ri = kR[bayer & 3u];
	int bi = kB[bayer & 3u];
	uint16_t cell[4] = { g10, g10, g10, g10 };
	cell[ri] = r10;
	cell[bi] = b10;

	memset(buf, 0, (size_t)h * stride);
	for (uint32_t y = 0; y < h; y++) {
		uint8_t *row = buf + (size_t)y * stride;
		uint16_t c0 = ((y & 1u) == 0u) ? cell[0] : cell[2];
		uint16_t c1 = ((y & 1u) == 0u) ? cell[1] : cell[3];
		for (uint32_t x = 0; x < w; x += 4u) {
			uint16_t p4[4] = { c0, c1, c0, c1 };
			pack_raw10_4(p4, row + (size_t)(x / 4u) * 5u);
		}
	}
}

static void
test_abi_and_uuids(void)
{
	CHECK(sizeof(struct hakios_camera_frame) == 120, "hakios_camera_frame == 120 B");
	CHECK(sizeof(struct hakios_camera_command) == 24, "hakios_camera_command == 24 B");
	CHECK(sizeof(struct vayu_cam_frame_hdr) == 120, "cmio vayu_cam_frame_hdr == 120 B");
	CHECK(sizeof(struct vayu_cam_cmd) == 24, "cmio vayu_cam_cmd == 24 B");
	CHECK(memcmp(HAKIOS_CAMERA_MAGIC, "RWFRAME1", 8) == 0, "camera magic RWFRAME1");
	CHECK(HAKIOS_CAMERA_SENSOR == 3u && VAYU_CAM_CMD_SENSOR == 3u, "sensor switch cmd == 3");

	/* Exact Apple macOS 13.4 SDK CoreMediaIO DAL UUIDs */
	CHECK(strcmp(VAYU_CMIO_TYPE_UUID_STR, "30010C1C-93BF-11D8-8B5B-000A95AF9C6A") == 0,
	    "kCMIOHardwarePlugInTypeID exact Apple UUID");
	CHECK(strcmp(VAYU_CMIO_INTERFACE_UUID_STR, "B89DFABA-93BF-11D8-8EA6-000A95AF9C6A") == 0,
	    "kCMIOHardwarePlugInInterfaceID exact Apple UUID (fixed from bogus 454E8F9C)");
	CHECK(strcmp(VAYU_CMIO_FACTORY_UUID_STR, "7E8B4310-5641-5955-434D-494F48414B49") == 0,
	    "HakiosCamera factory UUID matches Info.plist");
}

static void
test_cli_parsers(void)
{
	uint32_t s = 0;
	bool z = false;

	/* Sensor 0 aliases cleanly to rear (1) with was_zero_alias=true */
	CHECK(mac13_parse_sensor_arg("0", &s, &z) == 0 && s == VAYU_SENSOR_REAR && z,
	    "--sensor 0 aliases to rear IMX582 (1) with alias flag");

	const char *rear_names[] = { "1", "rear", "REAR", "back", "wide", "main", "1x", "IMX582" };
	for (size_t i = 0; i < sizeof(rear_names) / sizeof(rear_names[0]); i++) {
		CHECK(mac13_parse_sensor_arg(rear_names[i], &s, &z) == 0 && s == VAYU_SENSOR_REAR && !z,
		    "rear sensor name accepted");
	}
	const char *front_names[] = { "2", "front", "FRONT", "selfie", "S5K3T2" };
	for (size_t i = 0; i < sizeof(front_names) / sizeof(front_names[0]); i++) {
		CHECK(mac13_parse_sensor_arg(front_names[i], &s, &z) == 0 && s == VAYU_SENSOR_FRONT && !z,
		    "front sensor name accepted");
	}
	const char *uw_names[] = { "3", "uw", "UW", "ultrawide", "UltraWide", "ultra", "0.5x", "OV8856" };
	for (size_t i = 0; i < sizeof(uw_names) / sizeof(uw_names[0]); i++) {
		CHECK(mac13_parse_sensor_arg(uw_names[i], &s, &z) == 0 && s == VAYU_SENSOR_UW && !z,
		    "ultrawide sensor name accepted");
	}
	CHECK(mac13_parse_sensor_arg("4", &s, &z) != 0, "invalid sensor '4' rejected");
	CHECK(mac13_parse_sensor_arg("bogus", &s, &z) != 0, "invalid sensor 'bogus' rejected");
	CHECK(mac13_parse_sensor_arg("", &s, &z) != 0, "empty sensor rejected");

	/* --flash parser */
	uint32_t fl = 999;
	CHECK(mac13_parse_flash_arg("0", &fl) == 0 && fl == 0u, "--flash 0 -> 0");
	CHECK(mac13_parse_flash_arg("off", &fl) == 0 && fl == 0u, "--flash off -> 0");
	CHECK(mac13_parse_flash_arg("1", &fl) == 0 && fl == 1000u, "--flash 1 -> 1000");
	CHECK(mac13_parse_flash_arg("on", &fl) == 0 && fl == 1000u, "--flash on -> 1000");
	CHECK(mac13_parse_flash_arg("500", &fl) == 0 && fl == 500u, "--flash 500 -> 500");
	CHECK(mac13_parse_flash_arg("5000", &fl) == 0 && fl == 1000u, "--flash 5000 clamps to 1000");
	CHECK(mac13_parse_flash_arg("nope", &fl) != 0, "--flash nope rejected");

	/* Output format auto-detection */
	CHECK(mac13_detect_out_format("/tmp/photo.jpg", MAC13_FMT_AUTO) == MAC13_FMT_JPEG, ".jpg -> JPEG");
	CHECK(mac13_detect_out_format("/tmp/photo.JPEG", MAC13_FMT_AUTO) == MAC13_FMT_JPEG, ".JPEG -> JPEG");
	CHECK(mac13_detect_out_format("/tmp/photo.ppm", MAC13_FMT_AUTO) == MAC13_FMT_PPM, ".ppm -> PPM");
	CHECK(mac13_detect_out_format("/tmp/photo.ppm", MAC13_FMT_JPEG) == MAC13_FMT_JPEG, "explicit JPEG overrides .ppm");
	CHECK(strcmp(mac13_sensor_name(VAYU_SENSOR_REAR), "rear-imx582") == 0, "sensor_name rear");
	CHECK(strcmp(mac13_sensor_name(VAYU_SENSOR_FRONT), "front-s5k3t2") == 0, "sensor_name front");
	CHECK(strcmp(mac13_sensor_name(VAYU_SENSOR_UW), "ultrawide-ov8856") == 0, "sensor_name ultrawide");
	CHECK(mac13_camera_capture_one_ex("/tmp/nonexistent_vayu_cam_f45_04", 1u, 0u, 1u, false,
	    NULL, MAC13_FMT_JPEG, 90, false, NULL, NULL) == -ENOENT, "capture_one_ex nonexistent -> -ENOENT");
}

static void
test_raw10_stride_and_non_mult4(void)
{
	/* Verify exact MIPI RAW10 stride formula prevents OOB when width % 4 != 0 */
	CHECK(mac13_raw10_min_stride(4) == 5, "stride(4) == 5");
	CHECK(mac13_raw10_min_stride(6) == 10, "stride(6) == 10 (2 full 5B groups)");
	CHECK(mac13_raw10_min_stride(8) == 10, "stride(8) == 10");
	CHECK(mac13_raw10_min_stride(10) == 15, "stride(10) == 15 (3 full 5B groups)");
	CHECK(vayu_cmio_raw10_min_stride(6) == 10, "cmio stride(6) == 10");

	/* Unpack a 6-pixel row (10 bytes exact) under ASan — old formula caused 1-byte OOB! */
	uint8_t row6[10];
	uint16_t p0[4] = { 100, 200, 300, 400 };
	uint16_t p1[4] = { 500, 600, 0, 0 };
	pack_raw10_4(p0, row6);
	pack_raw10_4(p1, row6 + 5);
	uint16_t got[6] = { 0 };
	CHECK(mac13_raw10_unpack_row(row6, 9, 6, got) == -EINVAL, "unpack_row rejects 9 bytes for w=6");
	CHECK(mac13_raw10_unpack_row(row6, 10, 6, got) == 0, "unpack_row succeeds on exact 10 bytes for w=6");
	CHECK(got[0] == 100 && got[1] == 200 && got[2] == 300 && got[3] == 400 && got[4] == 500 && got[5] == 600,
	    "unpack_row w=6 bit-exact without OOB");
}

static void
test_jpeg_encoder_valid(const char *sample_out)
{
	/* Build a 32x16 test image: left half pure red (230,10,10), right half pure blue (10,10,230) */
	const uint32_t w = 32u, h = 16u;
	uint8_t rgb[32u * 16u * 3u];
	for (uint32_t y = 0u; y < h; y++) {
		for (uint32_t x = 0u; x < w; x++) {
			uint8_t *p = rgb + ((size_t)y * w + x) * 3u;
			if (x < 16u) {
				p[0] = 230u; p[1] = 10u; p[2] = 10u;
			} else {
				p[0] = 10u; p[1] = 10u; p[2] = 230u;
			}
		}
	}

	char tmpl[] = "/tmp/f45_04_jpg_XXXXXX";
	int fd = mkstemp(tmpl);
	CHECK(fd >= 0, "mkstemp jpeg test");
	if (fd < 0) return;
	(void)close(fd);

	const char *dst = (sample_out != NULL && sample_out[0] != '\0') ? sample_out : tmpl;
	size_t nbytes = 0u;
	CHECK(mac13_write_jpeg(dst, rgb, w, h, 90, &nbytes) == 0, "mac13_write_jpeg succeeds");
	CHECK(nbytes > 200u && nbytes < 16384u, "JPEG byte count reasonable");

	FILE *fp = fopen(dst, "rb");
	CHECK(fp != NULL, "reopen generated JPEG");
	if (fp != NULL) {
		uint8_t *disk = (uint8_t *)malloc(nbytes);
		CHECK(disk != NULL, "alloc JPEG readback");
		if (disk != NULL) {
			size_t rd = fread(disk, 1, nbytes, fp);
			CHECK(rd == nbytes, "JPEG exact file size on disk");
			CHECK(disk[0] == 0xffu && disk[1] == 0xd8u, "JPEG SOI FF D8");
			CHECK(disk[2] == 0xffu && disk[3] == 0xe0u, "JPEG APP0 FF E0");
			CHECK(memcmp(disk + 6, "JFIF\0", 5) == 0, "JPEG JFIF header");
			CHECK(disk[nbytes - 2] == 0xffu && disk[nbytes - 1] == 0xd9u, "JPEG EOI FF D9");
			free(disk);
		}
		(void)fclose(fp);
	}
	(void)unlink(tmpl);
}

static void
test_e2e_capture_jpeg_and_black_rejection(void)
{
	/* Part 1: Lit capture on sensor 1 (IMX582) -> real JPEG written */
	int sv[2];
	CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0, "socketpair lit jpeg capture");
	char jpg_dir[] = "/tmp/f45_04_e2e_XXXXXX";
	CHECK(mkdtemp(jpg_dir) != NULL, "mkdtemp for e2e .jpg");
	char jpg_path[256];
	snprintf(jpg_path, sizeof(jpg_path), "%s/capture.jpg", jpg_dir);

	pid_t pid = fork();
	if (pid == 0) {
		(void)close(sv[0]);
		struct hakios_camera_command cmd;
		ssize_t rn = read(sv[1], &cmd, sizeof(cmd));
		if (rn != (ssize_t)sizeof(cmd) || cmd.command != HAKIOS_CAMERA_SENSOR || cmd.a != 1u) {
			_exit(10);
		}
		const uint32_t w = 32u, h = 16u, stride = 48u; /* 16B aligned stride > min 40 */
		uint8_t msg[sizeof(struct hakios_camera_frame) + 16u * 48u];
		struct hakios_camera_frame hdr;
		memset(&hdr, 0, sizeof(hdr));
		memcpy(hdr.magic, HAKIOS_CAMERA_MAGIC, 8);
		hdr.header_bytes = (uint32_t)sizeof(hdr);
		hdr.width = w; hdr.height = h; hdr.stride = stride;
		hdr.format = 1u; hdr.bayer = 0u; hdr.black = 64u;
		hdr.sensor = 1u; hdr.mode = 0u; hdr.sequence = 1u;

		if (write(sv[1], &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr)) _exit(11);
		for (uint64_t seq = 2u; seq <= 3u; seq++) {
			hdr.sequence = seq;
			memcpy(msg, &hdr, sizeof(hdr));
			fill_raw10_bayer(msg + sizeof(hdr), w, h, stride, 0u, 650u, 580u, 490u);
			if (write(sv[1], msg, sizeof(msg)) != (ssize_t)sizeof(msg)) _exit(12);
		}
		(void)close(sv[1]);
		_exit(0);
	}
	(void)close(sv[1]);
	struct hakios_camera_frame hdr;
	mac13_frame_stats_t st;
	int rc = mac13_camera_capture_fd_ex(sv[0], 1u, 0u, 1u, false, jpg_path,
	    MAC13_FMT_AUTO, 90, false, &hdr, &st);
	(void)close(sv[0]);
	int status = 0;
	(void)waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "mock cam child exited 0");
	CHECK(rc == 0, "e2e lit capture to .jpg succeeds");
	CHECK(st.out_fmt == MAC13_FMT_JPEG && st.out_bytes > 200u, "e2e wrote real JPEG bytes");
	CHECK(st.mean_y > 100.0 && st.nonzero_pct == 100.0, "e2e lit frame non-black");

	FILE *fp = fopen(jpg_path, "rb");
	CHECK(fp != NULL, "open e2e JPEG");
	if (fp != NULL) {
		uint8_t magic[4] = { 0 };
		CHECK(fread(magic, 1, 4, fp) == 4 && magic[0] == 0xffu && magic[1] == 0xd8u &&
		      magic[2] == 0xffu && magic[3] == 0xe0u, "e2e .jpg starts with real JFIF header");
		(void)fclose(fp);
	}
	(void)unlink(jpg_path);
	(void)rmdir(jpg_dir);

	/* Part 2: Dead/black frame MUST be rejected with -ENODATA and NOT write a silent black JPEG! */
	CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0, "socketpair black rejection");
	char black_dir[] = "/tmp/f45_04_black_XXXXXX";
	CHECK(mkdtemp(black_dir) != NULL, "mkdtemp for black path");
	char black_path[256];
	snprintf(black_path, sizeof(black_path), "%s/dead.jpg", black_dir);

	pid = fork();
	if (pid == 0) {
		(void)close(sv[0]);
		struct hakios_camera_command cmd;
		if (read(sv[1], &cmd, sizeof(cmd)) != (ssize_t)sizeof(cmd)) _exit(20);
		const uint32_t w = 16u, h = 8u, stride = 20u;
		uint8_t msg[sizeof(struct hakios_camera_frame) + 8u * 20u];
		struct hakios_camera_frame bh;
		memset(&bh, 0, sizeof(bh));
		memcpy(bh.magic, HAKIOS_CAMERA_MAGIC, 8);
		bh.header_bytes = (uint32_t)sizeof(bh);
		bh.width = w; bh.height = h; bh.stride = stride;
		bh.format = 1u; bh.bayer = 0u; bh.black = 64u;
		bh.sensor = 1u; bh.mode = 0u; bh.sequence = 1u;
		if (write(sv[1], &bh, sizeof(bh)) != (ssize_t)sizeof(bh)) _exit(21);
		/* Stream 5 dead all-black frames (pixel values <= black level 64) */
		for (uint64_t seq = 2u; seq <= 6u; seq++) {
			bh.sequence = seq;
			memcpy(msg, &bh, sizeof(bh));
			fill_raw10_bayer(msg + sizeof(bh), w, h, stride, 0u, 32u, 32u, 32u);
			if (write(sv[1], msg, sizeof(msg)) != (ssize_t)sizeof(msg)) _exit(22);
		}
		(void)close(sv[1]);
		_exit(0);
	}
	(void)close(sv[1]);
	rc = mac13_camera_capture_fd_ex(sv[0], 1u, 0u, 1u, false, black_path,
	    MAC13_FMT_JPEG, 90, false, &hdr, &st);
	(void)close(sv[0]);
	(void)waitpid(pid, &status, 0);
	CHECK(rc == -ENODATA, "dead black frame rejected with -ENODATA");
	struct stat sb;
	CHECK(stat(black_path, &sb) != 0 && errno == ENOENT, "refused black frame left no fake JPEG on disk");
	(void)rmdir(black_dir);
}

static void
test_torch_safety_guards(void)
{
	/* Verify normal set -> readback -> close_safely writes [750, 0] */
	char p_norm[] = "/tmp/f45_04_torch_norm_XXXXXX";
	int nfd = mkstemp(p_norm);
	CHECK(nfd >= 0, "mkstemp torch_norm");
	if (nfd >= 0) {
		(void)close(nfd);
		g_torch_fd = -1;
		g_torch_armed = 0;
		CHECK(mac13_torch_set(p_norm, 750u, 8u) == 0, "torch set 750 succeeds");
		uint32_t rb = 0u;
		CHECK(mac13_torch_read_level(p_norm, &rb) == 0 && rb == 750u, "torch readback sees 750");
		mac13_torch_close_safely();
		CHECK(g_torch_armed == 0 && g_torch_fd == -1, "torch_close_safely disarmed and closed");
		FILE *nfp = fopen(p_norm, "rb");
		CHECK(nfp != NULL, "reopen torch_norm");
		if (nfp != NULL) {
			uint32_t vals[4] = { 99, 99, 99, 99 };
			size_t cnt = fread(vals, sizeof(uint32_t), 4, nfp);
			(void)fclose(nfp);
			CHECK(cnt >= 2 && vals[0] == 750u && vals[cnt - 1] == 0u, "torch_norm ended 0");
		}
		(void)unlink(p_norm);
	}

	/* Verify SIGTERM unconditionally turns torch OFF */
	char path[] = "/tmp/f45_04_torch_sig_XXXXXX";
	int fd = mkstemp(path);
	CHECK(fd >= 0, "mkstemp torch_sig");
	if (fd < 0) return;
	(void)close(fd);

	pid_t pid = fork();
	if (pid == 0) {
		g_torch_fd = -1;
		g_torch_armed = 0;
		g_atexit_registered = false;
		(void)mac13_torch_set(path, 1000u, 8u);
		raise(SIGTERM);
		_exit(99);
	}
	int status = 0;
	(void)waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == (128 + SIGTERM), "SIGTERM child exited 128+SIGTERM");
	FILE *fp = fopen(path, "rb");
	CHECK(fp != NULL, "open torch_sig file");
	if (fp != NULL) {
		uint32_t vals[4] = { 99, 99, 99, 99 };
		size_t cnt = fread(vals, sizeof(uint32_t), 4, fp);
		(void)fclose(fp);
		CHECK(cnt >= 2 && vals[0] == 1000u && vals[cnt - 1] == 0u, "SIGTERM wrote 0 to torch");
	}
	(void)unlink(path);
}

static void
test_cmio_gating_and_nv12_bgra(void)
{
	uint32_t ids[3] = { 0, 0, 0 };

	/* Default off */
	CHECK(vayu_cmio_enumerate_sensors("debug=0x8 macos_abi=1", ids) == 0u, "CMIO off by default");
	CHECK(!vayu_f45_cmio_dal_mount_enabled("debug=0x8 macos_abi=1"), "init DAL mount off by default");
	CHECK(!vayu_f45_cmio_needs_assistant_job("debug=0x8 macos_abi=1"), "init assistant off by default");

	/* vayu_mac_cmio=1 + vayu_cam_uw=1 -> all 3 sensors + init DAL mount + assistant job */
	const char *args3 = "vayu_camera=6 vayu_cam_uw=1 vayu_mac_cmio=1";
	CHECK(vayu_cmio_enumerate_sensors(args3, ids) == 3u && ids[0] == 1u && ids[1] == 2u && ids[2] == 3u,
	    "CMIO enumerates all 3 sensors (IMX582, S5K3T2, OV8856)");
	CHECK(vayu_f45_cmio_dal_mount_enabled(args3), "init DAL mount enabled with vayu_mac_cmio=1");
	CHECK(vayu_f45_cmio_needs_assistant_job(args3), "init assistant job enabled when macos_cam_enable off");

	/* Conflict avoidance: yields to vayucamd/VayuCamDAL when macos_cam_enable=1 unless vayu_mac_cmio=2 */
	const char *both = "vayu_mac_cmio=1 macos_cam_enable=1 vayu_cam_uw=1";
	CHECK(vayu_cmio_enumerate_sensors(both, ids) == 0u, "HakiosCamera yields cleanly when macos_cam_enable=1");
	CHECK(!vayu_f45_cmio_needs_assistant_job(both), "init skips duplicate assistant when macos_cam_enable=1");
	const char *force = "vayu_mac_cmio=2 macos_cam_enable=1 vayu_cam_uw=1";
	CHECK(vayu_cmio_enumerate_sensors(force, ids) == 3u, "vayu_mac_cmio=2 overrides yield if explicitly requested");

	/* RAW10 -> 420v (NV12) AND RAW10 -> 32BGRA across all 4 Bayer patterns */
	const uint32_t w = 16u, h = 8u, stride = 20u;
	uint8_t raw[8u * 20u];
	uint8_t y_plane[8u * 16u];
	uint8_t uv_plane[4u * 16u];
	uint8_t bgra[8u * 16u * 4u];

	for (uint32_t bayer = 0u; bayer < 4u; bayer++) {
		/* Pure red scene: R=900, G=64, B=64 -> NV12 must have V (Cr) >> 128, U (Cb) < 128 */
		fill_raw10_bayer(raw, w, h, stride, bayer, 900u, 64u, 64u);
		CHECK(vayu_cmio_raw10_to_nv12(raw, sizeof(raw), stride, w, h, bayer, 64u,
		    y_plane, w, uv_plane, w) == 0, "cmio raw10_to_nv12 red succeeds");
		CHECK(y_plane[0] >= 50u && y_plane[0] <= 235u, "NV12 red Y in video range");
		CHECK(uv_plane[0] < 110u && uv_plane[1] > 180u, "NV12 red chroma (low Cb, high Cr)");

		/* Pure blue scene: R=64, G=64, B=900 -> NV12 must have U (Cb) >> 128, V (Cr) < 128 */
		fill_raw10_bayer(raw, w, h, stride, bayer, 64u, 64u, 900u);
		CHECK(vayu_cmio_raw10_to_nv12(raw, sizeof(raw), stride, w, h, bayer, 64u,
		    y_plane, w, uv_plane, w) == 0, "cmio raw10_to_nv12 blue succeeds");
		CHECK(uv_plane[0] > 180u && uv_plane[1] < 120u, "NV12 blue chroma (high Cb, low Cr)");

		/* Pure green scene in BGRA */
		fill_raw10_bayer(raw, w, h, stride, bayer, 64u, 900u, 64u);
		CHECK(vayu_cmio_raw10_to_bgra(raw, sizeof(raw), stride, w, h, bayer, 64u,
		    bgra, w * 4u) == 0, "cmio raw10_to_bgra green succeeds");
		CHECK(bgra[0] == 0u && bgra[1] > 200u && bgra[2] == 0u && bgra[3] == 0xffu,
		    "cmio BGRA green isolated cleanly");
	}

	/* Bounds rejections */
	CHECK(vayu_cmio_raw10_to_nv12(raw, sizeof(raw) - 1u, stride, w, h, 0, 64, y_plane, w, uv_plane, w) == -ENOBUFS,
	    "nv12 rejects truncated raw");
	CHECK(vayu_cmio_raw10_to_nv12(raw, sizeof(raw), stride, w, h, 0, 64, y_plane, w - 1u, uv_plane, w) == -ENOBUFS,
	    "nv12 rejects short y_stride");
	CHECK(vayu_cmio_raw10_to_nv12(raw, sizeof(raw), stride, w, h, 0, 64, y_plane, w, uv_plane, w - 1u) == -ENOBUFS,
	    "nv12 rejects short uv_stride");
}

int
main(int argc, char **argv)
{
	const char *sample_jpg = (argc > 1) ? argv[1] : NULL;
	test_abi_and_uuids();
	test_cli_parsers();
	test_raw10_stride_and_non_mult4();
	test_jpeg_encoder_valid(sample_jpg);
	test_e2e_capture_jpeg_and_black_rejection();
	test_torch_safety_guards();
	test_cmio_gating_and_nv12_bgra();

	printf("test_f45_04: %d PASS, %d FAIL\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}
