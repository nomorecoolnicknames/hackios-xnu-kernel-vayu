/*
 * test_n01_cam.c — Host C11 unit tests for HakiOS iOS 16.5 (vayu) f38 camera fixes (N01).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 test_n01_cam.c -o /tmp/test_n01_cam && /tmp/test_n01_cam
 *
 * Covers:
 *   1. Exact reproduction of the f37/screen-off P0 regression when vayu_cam_session_fix=0
 *      (src->start() > 1000 ms -> immediate "nobody reads", 0 frames made, ioctl ETIMEDOUT).
 *   2. Fix verification when vayu_cam_session_fix=1:
 *      - post-start() cam_fake_last_read refresh (slow bring-up 1500 ms & 2500 ms succeed);
 *      - ioctl() heartbeat keeping session alive during multi-frame switch (> idle_ms);
 *      - ioctl() early clean-exit detection (returns EIO immediately instead of 5-8 s ETIMEDOUT);
 *      - monotonic cam_touch_last_read_locked() & unsigned underflow guard;
 *      - boot-arg precedence (default=0, vayu_f38=1, explicit override =0, clamping).
 *   3. vayu_cpufreq_camera_hold() state machine:
 *      - default-off when vayu_cam_ddr_hold=0;
 *      - immediate DDR active_vote raise (4096 -> 16383) & thread-safe idempotent vote;
 *      - screen_hold suspended during camera hold while thermal.level=2 and sdp_hold stay enforced;
 *      - L3 hysteresis bypass + L3 top hold when thermal.level < 2;
 *      - nested refcount & safe clamp at 0 on unmatched release;
 *      - DDR returns to off_vote after hold release;
 *      - cam_session() always releases hold even on start() failure.
 *   4. inject_media.c /dev/hakios-mic lazy-open & stale-fd recovery state machine:
 *      - vayu_cam_mic_lazy=0 + audio_silence=0 aborts feed when /dev/hakios-mic is absent;
 *      - vayu_cam_mic_lazy=1 keeps feed alive on silence, opens /dev/hakios-mic once created,
 *        uses fast 24-buffer initial retry then 50-buffer cadence, and recovers from ENODEV/EIO.
 *   5. camera_device.c vayu_cam_fast_open=1 pre-selection:
 *      - avoids wasted old-sensor bring-up on switch (Wide -> UltraWide / Front);
 *      - falls back cleanly from stills mode (EINVAL) to usual mode.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAM_FAKE_IDLE_MS   1000u
#define CAM_SWITCH_MS      5000u

#define CHECK(cond)                                                                     \
	do {                                                                                \
		if (!(cond)) {                                                                  \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
			exit(1);                                                                    \
		}                                                                               \
	} while (0)

#ifndef ETIMEDOUT
#define ETIMEDOUT 110
#endif
#ifndef EIO
#define EIO 5
#endif
#ifndef EBADF
#define EBADF 9
#endif
#ifndef ENXIO
#define ENXIO 6
#endif
#ifndef ENODEV
#define ENODEV 19
#endif
#ifndef EINVAL
#define EINVAL 22
#endif

static int g_tests_run = 0;
static int g_tests_passed = 0;

#define RUN_TEST(fn)                                    \
	do {                                                \
		g_tests_run++;                                  \
		fn();                                           \
		g_tests_passed++;                               \
		printf("  [PASS] %s\n", #fn);                   \
	} while (0)

/* ============================================================================
 * Mock boot-arg parser matching XNU PE_parse_boot_argn semantics
 * ============================================================================ */

static const char *g_bootargs = "";

static bool
mock_parse_boot_argn(const char *name, uint32_t *out, size_t sz)
{
	size_t nlen = strlen(name);
	const char *p = g_bootargs;
	bool found = false;

	(void)sz;
	while ((p = strstr(p, name)) != NULL) {
		bool left_ok = (p == g_bootargs || p[-1] == ' ' || p[-1] == '\t');
		if (left_ok && p[nlen] == '=') {
			char *end = NULL;
			unsigned long v = strtoul(p + nlen + 1, &end, 0);
			if (end != p + nlen + 1) {
				*out = (uint32_t)v;
				found = true;
			}
		}
		p += nlen;
	}
	return found;
}

/* ============================================================================
 * Model 1: vayu_camera.c session + ioctl + boot-args
 * ============================================================================ */

struct cam_model {
	uint32_t g_cam_session_fix;
	uint32_t g_cam_ddr_hold;
	uint32_t g_cam_idle_ms;
	uint32_t g_cam_switch_ms;

	uint64_t now_ms;
	uint64_t last_read;
	uint32_t generation;
	uint32_t frames_done;
	uint32_t switch_to;
	bool open;
	bool streaming;
	bool wanted;
	bool failed;
	bool broken;
	uint32_t cur_sensor;
	uint32_t cur_mode;
	const char *stop_why;

	/* DDR hold observability */
	int ddr_hold_acquires;
	int ddr_hold_releases;
	int ddr_hold_balance;
};

static uint32_t
cam_effective_idle_ms(const struct cam_model *m)
{
	if (m->g_cam_idle_ms != 0) {
		return m->g_cam_idle_ms;
	}
	return m->g_cam_session_fix != 0 ? 3000u : CAM_FAKE_IDLE_MS;
}

static uint32_t
cam_effective_switch_ms(const struct cam_model *m)
{
	if (m->g_cam_switch_ms != 0) {
		return m->g_cam_switch_ms;
	}
	return m->g_cam_session_fix != 0 ? 8000u : CAM_SWITCH_MS;
}

static void
cam_parse_f38_args(struct cam_model *m)
{
	uint32_t f38 = 0;

	m->g_cam_session_fix = 0;
	m->g_cam_ddr_hold = 0;
	m->g_cam_idle_ms = 0;
	m->g_cam_switch_ms = 0;
	if (mock_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) {
		m->g_cam_session_fix = 1;
		m->g_cam_ddr_hold = 1;
	}
	mock_parse_boot_argn("vayu_cam_session_fix", &m->g_cam_session_fix, sizeof(m->g_cam_session_fix));
	mock_parse_boot_argn("vayu_cam_ddr_hold", &m->g_cam_ddr_hold, sizeof(m->g_cam_ddr_hold));
	mock_parse_boot_argn("vayu_cam_idle_ms", &m->g_cam_idle_ms, sizeof(m->g_cam_idle_ms));
	if (m->g_cam_idle_ms != 0u) {
		if (m->g_cam_idle_ms < 500u) m->g_cam_idle_ms = 500u;
		if (m->g_cam_idle_ms > 30000u) m->g_cam_idle_ms = 30000u;
	}
	mock_parse_boot_argn("vayu_cam_switch_ms", &m->g_cam_switch_ms, sizeof(m->g_cam_switch_ms));
	if (m->g_cam_switch_ms != 0u) {
		if (m->g_cam_switch_ms < 1000u) m->g_cam_switch_ms = 1000u;
		if (m->g_cam_switch_ms > 30000u) m->g_cam_switch_ms = 30000u;
	}
}

static void
cam_touch_last_read(struct cam_model *m)
{
	if (m->now_ms > m->last_read) {
		m->last_read = m->now_ms;
	}
}

/*
 * Simulate interleaved execution of cam_fake_dev_ioctl() and cam_session():
 * - start_ms: time spent inside src->start()
 * - start_ok: whether src->start() succeeds
 * - frame_ms: time to produce each frame
 * - wanted_frames: frames requested by HAKIOS_CAMERA_SWITCH
 * - close_after_start: simulate fd close right after start() (clean premature exit)
 */
static int
sim_ioctl_switch(struct cam_model *m, uint32_t sensor, uint32_t mode, uint32_t wanted_frames,
    uint32_t start_ms, bool start_ok, uint32_t frame_ms, bool close_after_start,
    uint32_t *out_waited_ms)
{
	uint64_t ioctl_start = m->now_ms;
	uint32_t switch_limit = cam_effective_switch_ms(m);
	uint32_t idle_limit = cam_effective_idle_ms(m);
	uint32_t orig_gen = m->generation;
	bool ddr_held = false;

	if (wanted_frames == 0) {
		wanted_frames = 1;
	}

	/* ioctl arms switch */
	m->switch_to = sensor | (mode << 8);
	m->wanted = true;
	if (m->g_cam_session_fix != 0) {
		cam_touch_last_read(m);
	}

	/* cam_fake_serve selects sensor and enters cam_session */
	m->cur_sensor = sensor;
	m->cur_mode = mode;
	m->switch_to = 0;
	m->wanted = false;
	m->generation++;
	m->frames_done = 0;
	m->streaming = true;
	m->failed = false;
	m->last_read = m->now_ms;

	if (m->g_cam_ddr_hold != 0) {
		m->ddr_hold_acquires++;
		m->ddr_hold_balance++;
		ddr_held = true;
	}

	/* Simulate src->start() taking start_ms in 10 ms slices while ioctl polls */
	for (uint32_t t = 0; t < start_ms; t += 10) {
		m->now_ms += 10;
		if (m->g_cam_session_fix != 0) {
			cam_touch_last_read(m);
		}
		if (m->now_ms - ioctl_start >= switch_limit) {
			/* ioctl timed out during bring-up; still ensure session cleans up hold */
			if (ddr_held) {
				m->ddr_hold_releases++;
				m->ddr_hold_balance--;
			}
			m->streaming = false;
			*out_waited_ms = (uint32_t)(m->now_ms - ioctl_start);
			return ETIMEDOUT;
		}
	}

	if (!start_ok) {
		m->failed = true;
		m->streaming = false;
		m->stop_why = "the bring-up failed";
		if (ddr_held) {
			m->ddr_hold_releases++;
			m->ddr_hold_balance--;
		}
		*out_waited_ms = (uint32_t)(m->now_ms - ioctl_start);
		return EIO;
	}

	if (m->g_cam_session_fix != 0) {
		cam_touch_last_read(m);
	}

	if (close_after_start) {
		m->open = false;
	}

	/* Session frame loop interleaved with ioctl polling */
	uint32_t frame_acc = 0;
	for (;;) {
		/* Session check at top of while loop */
		if (m->streaming) {
			bool idle_expired = false;
			if (m->g_cam_session_fix != 0) {
				idle_expired = (m->now_ms > m->last_read &&
				    m->now_ms - m->last_read > idle_limit);
			} else {
				idle_expired = (m->now_ms - m->last_read > CAM_FAKE_IDLE_MS);
			}
			if (!m->open || m->switch_to != 0 || m->broken || idle_expired) {
				m->streaming = false;
				m->stop_why = !m->open ? "closed" :
				    m->switch_to != 0 ? "another sensor asked for" :
				    m->broken ? "a fault" : "nobody reads";
				if (ddr_held) {
					m->ddr_hold_releases++;
					m->ddr_hold_balance--;
					ddr_held = false;
				}
			} else {
				frame_acc += 10;
				if (frame_acc >= frame_ms) {
					frame_acc -= frame_ms;
					m->frames_done++;
				}
			}
		}

		/* ioctl loop check */
		if (m->g_cam_session_fix != 0) {
			cam_touch_last_read(m);
		}
		bool up = (m->generation != orig_gen && m->cur_sensor == sensor &&
		    m->cur_mode == mode && m->switch_to == 0 && m->streaming &&
		    m->frames_done >= wanted_frames);
		bool failed = (m->generation != orig_gen && m->failed);
		bool ended = false;
		if (m->g_cam_session_fix != 0) {
			ended = (!up && !failed && m->generation != orig_gen &&
			    !m->streaming && !m->wanted && m->switch_to == 0);
		}

		uint32_t waited = (uint32_t)(m->now_ms - ioctl_start);
		*out_waited_ms = waited;
		if (up) {
			if (ddr_held) {
				/* simulate session end after caller reads */
				m->ddr_hold_releases++;
				m->ddr_hold_balance--;
			}
			return 0;
		}
		if (failed || ended) {
			if (ddr_held) {
				m->ddr_hold_releases++;
				m->ddr_hold_balance--;
			}
			return EIO;
		}
		if (waited >= switch_limit) {
			if (ddr_held) {
				m->ddr_hold_releases++;
				m->ddr_hold_balance--;
			}
			return ETIMEDOUT;
		}
		m->now_ms += 10;
	}
}

/* ============================================================================
 * Model 2: vayu_cpufreq.c DDR/L3/CPU camera hold
 * ============================================================================ */

struct cpufreq_model {
	int32_t g_cam_ddr_hold_opt;
	uint32_t g_cam_hold_refs;

	bool ddr_ready;
	uint32_t ddr_active_vote;
	uint32_t ddr_off_vote;
	uint32_t ddr_current_vote;
	int ddr_rpmh_writes;

	uint32_t thermal_level;
	bool sdp_hold;
	bool screen_hold;
	uint32_t gov_level[3];

	bool l3_hyst;
	uint32_t l3_top;
	uint32_t l3_rest;
	uint32_t l3_written;
	bool l3_pending_valid;
	uint64_t l3_pending_since_ms;
};

static bool
cpufreq_cam_hold_enabled(struct cpufreq_model *c)
{
	if (c->g_cam_ddr_hold_opt < 0) {
		uint32_t v = 0, f38 = 0;
		if (mock_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) {
			v = 1;
		}
		mock_parse_boot_argn("vayu_cam_ddr_hold", &v, sizeof(v));
		c->g_cam_ddr_hold_opt = v != 0 ? 1 : 0;
	}
	return c->g_cam_ddr_hold_opt != 0;
}

static bool
cpufreq_cam_hold_active(struct cpufreq_model *c)
{
	return c->g_cam_hold_refs != 0 && cpufreq_cam_hold_enabled(c);
}

static void
cpufreq_ddr_apply_vote(struct cpufreq_model *c, uint32_t target)
{
	if (!c->ddr_ready || target == c->ddr_current_vote || target == 0 || target > 0x3fff) {
		return;
	}
	c->ddr_current_vote = target;
	c->ddr_rpmh_writes++;
}

static void
cpufreq_camera_hold(struct cpufreq_model *c, bool active)
{
	if (!cpufreq_cam_hold_enabled(c)) {
		return;
	}
	if (active) {
		if (c->g_cam_hold_refs++ == 0 && c->ddr_ready) {
			cpufreq_ddr_apply_vote(c, c->ddr_active_vote);
		}
	} else if (c->g_cam_hold_refs > 0) {
		c->g_cam_hold_refs--;
	}
}

static uint32_t
cpufreq_effective_level(struct cpufreq_model *c, uint32_t domain)
{
	uint32_t level = c->thermal_level;
	if (c->sdp_hold || (c->screen_hold && !cpufreq_cam_hold_active(c))) {
		level = 2;
	}
	return c->gov_level[domain] > level ? c->gov_level[domain] : level;
}

static bool
cpufreq_l3_should_write(struct cpufreq_model *c, uint32_t row, uint64_t now_ms)
{
	if (row == c->l3_written) {
		c->l3_pending_valid = false;
		return false;
	}
	if (c->l3_hyst && row == c->l3_top && !cpufreq_cam_hold_active(c)) {
		if (!c->l3_pending_valid) {
			c->l3_pending_valid = true;
			c->l3_pending_since_ms = now_ms;
			return false;
		}
		if (now_ms - c->l3_pending_since_ms < 500) {
			return false;
		}
	}
	c->l3_written = row;
	c->l3_pending_valid = false;
	return true;
}

static void
cpufreq_thermal_tick(struct cpufreq_model *c, uint64_t now_ms, bool uptime_ge_90s)
{
	if (c->ddr_ready) {
		bool ddr_off = c->screen_hold && !cpufreq_cam_hold_active(c) && uptime_ge_90s;
		cpufreq_ddr_apply_vote(c, ddr_off ? c->ddr_off_vote : c->ddr_active_vote);
	}
	uint32_t row;
	if (cpufreq_cam_hold_active(c) && c->thermal_level < 2) {
		row = c->l3_top;
	} else {
		uint32_t min_lvl = 2;
		for (uint32_t d = 0; d < 3; d++) {
			uint32_t u = cpufreq_effective_level(c, d);
			if (u < min_lvl) min_lvl = u;
		}
		row = min_lvl == 2 ? c->l3_rest : c->l3_top;
	}
	(void)cpufreq_l3_should_write(c, row, now_ms);
}

/* ============================================================================
 * Model 3: inject_media.c /dev/hakios-mic lazy-open & stale-fd recovery
 * ============================================================================ */

struct mic_model {
	bool audio_capture;
	bool audio_silence;
	bool audio_mic_lazy;
	int fd;
	bool dev_exists;
	int next_read_err;
	int mic_retry;
	int mic_lazy_tries;
	int open_calls;
	int close_calls;
};

static bool
mic_feed_begin(struct mic_model *mm)
{
	mm->open_calls++;
	mm->fd = mm->dev_exists ? 42 : -1;
	if (mm->fd < 0) {
		if (!mm->audio_silence && !(mm->audio_capture && mm->audio_mic_lazy)) {
			return false;
		}
	}
	mm->mic_retry = 0;
	mm->mic_lazy_tries = 0;
	return true;
}

static bool
mic_feed_step(struct mic_model *mm)
{
	if (mm->fd < 0 && mm->audio_capture) {
		if (mm->mic_retry <= 0) {
			mm->open_calls++;
			if (mm->dev_exists) {
				mm->fd = 42 + mm->open_calls;
			}
			if (mm->mic_lazy_tries < 100) mm->mic_lazy_tries++;
			mm->mic_retry = (mm->audio_mic_lazy && mm->mic_lazy_tries < 20) ? 24 : 50;
		} else {
			mm->mic_retry--;
		}
	}
	if (mm->fd >= 0) {
		if (mm->next_read_err != 0) {
			int err = mm->next_read_err;
			mm->next_read_err = 0;
			if (mm->audio_mic_lazy &&
			    (err == EBADF || err == ENODEV || err == ENXIO || err == EIO)) {
				mm->close_calls++;
				mm->fd = -1;
			}
			return false;
		}
		return true;
	}
	return false;
}

/* ============================================================================
 * Model 4: camera_device.c vayu_cam_fast_open=1 pre-selection
 * ============================================================================ */

struct fast_open_model {
	bool fast_open;
	bool still_keep;
	bool still_ok;
	bool still_preview;
	bool kernel_supports_stills;
	uint32_t kernel_current_sensor;
	uint32_t kernel_current_mode;
	int sensor_bringups;
	uint32_t first_booted_sensor;
	uint32_t first_booted_mode;
};

static void
sim_worker_open_and_read(struct fast_open_model *fo, uint32_t target_sensor)
{
	uint32_t want_mode = (fo->still_keep && fo->still_ok && fo->still_preview) ? 1u : 0u;

	if (fo->fast_open) {
		if (want_mode == 1u && !fo->kernel_supports_stills) {
			fo->still_ok = false;
			want_mode = 0u;
		}
		/* Pre-select writes HAKIOS_CAMERA_SENSOR before first read(): kernel updates without booting old sensor */
		fo->kernel_current_sensor = target_sensor;
		fo->kernel_current_mode = want_mode;
	}

	/* First read() triggers bring-up of whatever sensor kernel currently has selected */
	fo->sensor_bringups++;
	fo->first_booted_sensor = fo->kernel_current_sensor;
	fo->first_booted_mode = fo->kernel_current_mode;

	/* If mismatch, worker asks to switch -> second bring-up! */
	if (fo->kernel_current_sensor != target_sensor || fo->kernel_current_mode != want_mode) {
		if (want_mode == 1u && !fo->kernel_supports_stills) {
			fo->still_ok = false;
			want_mode = 0u;
		}
		fo->kernel_current_sensor = target_sensor;
		fo->kernel_current_mode = want_mode;
		fo->sensor_bringups++;
	}
}

/* ============================================================================
 * Unit Tests
 * ============================================================================ */

static void
test_repro_pre_f38_regression(void)
{
	struct cam_model m = { .open = true, .now_ms = 10000 };
	uint32_t waited = 0;

	g_bootargs = "vayu_camera=6 vayu_f37=1 cpu_suspend=2";
	cam_parse_f38_args(&m);
	CHECK(m.g_cam_session_fix == 0u);
	CHECK(m.g_cam_ddr_hold == 0u);
	CHECK(cam_effective_idle_ms(&m) == 1000u);
	CHECK(cam_effective_switch_ms(&m) == 5000u);

	/* Screen-off slow bring-up (1200 ms > CAM_FAKE_IDLE_MS 1000 ms) reproduces exact live failure */
	int rc = sim_ioctl_switch(&m, 2, 0, 1, 1200, true, 33, false, &waited);
	CHECK(rc == ETIMEDOUT);
	CHECK(m.frames_done == 0u);
	CHECK(strcmp(m.stop_why, "nobody reads") == 0);
	CHECK(waited >= 5000u);
}

static void
test_f38_post_start_idle_reset_fixes_all_4_phases(void)
{
	struct cam_model m = { .open = true, .now_ms = 10000 };
	uint32_t waited = 0;

	g_bootargs = "vayu_camera=6 vayu_f37=1 vayu_f38=1";
	cam_parse_f38_args(&m);
	CHECK(m.g_cam_session_fix == 1u);
	CHECK(m.g_cam_ddr_hold == 1u);
	CHECK(cam_effective_idle_ms(&m) == 3000u);
	CHECK(cam_effective_switch_ms(&m) == 8000u);

	/* Phase 1: wide0 (IMX582 mode 0), 1400 ms bring-up */
	CHECK(sim_ioctl_switch(&m, 1, 0, 1, 1400, true, 33, false, &waited) == 0);
	CHECK(m.frames_done >= 1u && waited < 1500u);
	/* Phase 2: wide1 (IMX582 mode 1), 2200 ms bring-up */
	CHECK(sim_ioctl_switch(&m, 1, 1, 1, 2200, true, 40, false, &waited) == 0);
	CHECK(m.frames_done >= 1u && waited < 2300u);
	/* Phase 3: front (S5K3T2 mode 0), 1500 ms bring-up */
	CHECK(sim_ioctl_switch(&m, 2, 0, 1, 1500, true, 33, false, &waited) == 0);
	CHECK(m.frames_done >= 1u && waited < 1600u);
	/* Phase 4: uw (OV8856 mode 0), 1300 ms bring-up */
	CHECK(sim_ioctl_switch(&m, 3, 0, 1, 1300, true, 20, false, &waited) == 0);
	CHECK(m.frames_done >= 1u && waited < 1400u);

	/* Every acquire matched by release */
	CHECK(m.ddr_hold_acquires == 4);
	CHECK(m.ddr_hold_releases == 4);
	CHECK(m.ddr_hold_balance == 0);
}

static void
test_f38_ioctl_heartbeat_multi_frame_and_early_exit(void)
{
	struct cam_model m = { .open = true, .now_ms = 50000 };
	uint32_t waited = 0;

	/* Explicit tight idle_ms=600, multi-frame switch taking 5 * 200 ms = 1000 ms (> idle_ms!) */
	g_bootargs = "vayu_cam_session_fix=1 vayu_cam_idle_ms=600";
	cam_parse_f38_args(&m);
	CHECK(m.g_cam_session_fix == 1u);
	CHECK(m.g_cam_ddr_hold == 0u);
	CHECK(cam_effective_idle_ms(&m) == 600u);

	/* ioctl heartbeat keeps last_read fresh every 10 ms -> succeeds without "nobody reads" */
	int rc = sim_ioctl_switch(&m, 1, 1, 5, 800, true, 200, false, &waited);
	CHECK(rc == 0);
	CHECK(m.frames_done >= 5u);

	/* Premature clean close after start(): ioctl returns EIO immediately, NOT 8000 ms ETIMEDOUT */
	rc = sim_ioctl_switch(&m, 2, 0, 1, 400, true, 33, true, &waited);
	CHECK(rc == EIO);
	CHECK(waited < 500u);
	CHECK(strcmp(m.stop_why, "closed") == 0);

	/* Start failure with ddr_hold=1 still releases hold cleanly */
	m.open = true;
	g_bootargs = "vayu_f38=1";
	cam_parse_f38_args(&m);
	rc = sim_ioctl_switch(&m, 1, 0, 1, 300, false, 33, false, &waited);
	CHECK(rc == EIO);
	CHECK(m.ddr_hold_balance == 0);
}

static void
test_bootarg_precedence_and_clamping(void)
{
	struct cam_model m = { 0 };

	/* Default: everything off */
	g_bootargs = "vayu_camera=6";
	cam_parse_f38_args(&m);
	CHECK(m.g_cam_session_fix == 0u && m.g_cam_ddr_hold == 0u);
	CHECK(cam_effective_idle_ms(&m) == 1000u && cam_effective_switch_ms(&m) == 5000u);

	/* Umbrella vayu_f38=1 with individual override vayu_cam_ddr_hold=0 */
	g_bootargs = "vayu_f38=1 vayu_cam_ddr_hold=0 vayu_cam_idle_ms=100 vayu_cam_switch_ms=99999";
	cam_parse_f38_args(&m);
	CHECK(m.g_cam_session_fix == 1u);
	CHECK(m.g_cam_ddr_hold == 0u);
	CHECK(cam_effective_idle_ms(&m) == 500u);     /* clamped low */
	CHECK(cam_effective_switch_ms(&m) == 30000u); /* clamped high */

	/* Monotonic cam_touch_last_read never goes backwards */
	m.last_read = 2000u;
	m.now_ms = 1995u;
	cam_touch_last_read(&m);
	CHECK(m.last_read == 2000u);
	m.now_ms = 2050u;
	cam_touch_last_read(&m);
	CHECK(m.last_read == 2050u);
}

static void
test_cpufreq_camera_hold_ddr_l3_thermal(void)
{
	struct cpufreq_model c = {
		.g_cam_ddr_hold_opt = -1,
		.ddr_ready = true,
		.ddr_active_vote = 16383u,
		.ddr_off_vote = 4096u,
		.ddr_current_vote = 4096u,
		.thermal_level = 0u,
		.sdp_hold = false,
		.screen_hold = true,
		.gov_level = { 0u, 0u, 0u },
		.l3_hyst = true,
		.l3_top = 14u,
		.l3_rest = 0u,
		.l3_written = 0u,
	};

	/* 1. Opt-in off: hold is a no-op */
	g_bootargs = "vayu_f37=1 vayu_ddr_off_vote=4096 vayu_l3_low=1";
	cpufreq_camera_hold(&c, true);
	CHECK(c.g_cam_hold_refs == 0u);
	CHECK(c.ddr_current_vote == 4096u);
	CHECK(cpufreq_effective_level(&c, 1) == 2u);

	/* 2. Enabled via vayu_f38=1: immediate DDR raise + screen_hold paused + L3 hyst bypassed */
	c.g_cam_ddr_hold_opt = -1;
	g_bootargs = "vayu_f37=1 vayu_f38=1";
	cpufreq_camera_hold(&c, true);
	CHECK(c.g_cam_hold_refs == 1u);
	CHECK(c.ddr_current_vote == 16383u);
	CHECK(c.ddr_rpmh_writes == 1);
	CHECK(cpufreq_effective_level(&c, 1) == 0u); /* screen_hold lifted */

	/* Nested acquire does NOT issue duplicate RPMh write */
	cpufreq_camera_hold(&c, true);
	CHECK(c.g_cam_hold_refs == 2u);
	CHECK(c.ddr_rpmh_writes == 1);

	/* Thermal tick: DDR stays 16383, L3 jumps immediately to top (14) bypassing 500 ms hyst */
	cpufreq_thermal_tick(&c, 100000u, true);
	CHECK(c.ddr_current_vote == 16383u);
	CHECK(c.l3_written == 14u);

	/* Thermal safety: hot junction (level 2) STILL throttles CPU and L3! */
	c.thermal_level = 2u;
	CHECK(cpufreq_effective_level(&c, 1) == 2u);
	cpufreq_thermal_tick(&c, 100100u, true);
	CHECK(c.l3_written == 0u);
	c.thermal_level = 0u;

	/* SDP hold is also preserved */
	c.sdp_hold = true;
	CHECK(cpufreq_effective_level(&c, 1) == 2u);
	c.sdp_hold = false;

	/* Release nested refs + unmatched extra release (must clamp at 0) */
	cpufreq_camera_hold(&c, false);
	CHECK(c.g_cam_hold_refs == 1u);
	cpufreq_camera_hold(&c, false);
	CHECK(c.g_cam_hold_refs == 0u);
	cpufreq_camera_hold(&c, false);
	CHECK(c.g_cam_hold_refs == 0u);

	/* Next tick after release: DDR drops back to off_vote=4096, screen_hold resumes */
	cpufreq_thermal_tick(&c, 100200u, true);
	CHECK(c.ddr_current_vote == 4096u);
	CHECK(c.l3_written == 0u);
	CHECK(cpufreq_effective_level(&c, 1) == 2u);
}

static void
test_mic_lazy_open_and_stale_recovery(void)
{
	/* Case A: vayu_cam_mic_lazy=0 & audio_silence=0 -> aborts when /dev/hakios-mic missing */
	struct mic_model mm = {
		.audio_capture = true,
		.audio_silence = false,
		.audio_mic_lazy = false,
		.fd = -1,
		.dev_exists = false,
	};
	CHECK(mic_feed_begin(&mm) == false);

	/* Case B: vayu_cam_mic_lazy=1 & audio_silence=0 -> stays alive, retries every 24 buffers, opens when ready */
	mm.audio_mic_lazy = true;
	mm.open_calls = 0;
	CHECK(mic_feed_begin(&mm) == true);
	CHECK(mm.fd < 0);

	/* First retry fires immediately (mic_retry==0), sets mic_retry=24 */
	CHECK(mic_feed_step(&mm) == false);
	CHECK(mm.mic_retry == 24);
	CHECK(mm.fd < 0);

	/* Device appears at buffer 10 -> opens on buffer 25 */
	for (int i = 0; i < 24; i++) {
		if (i == 10) mm.dev_exists = true;
		CHECK(mic_feed_step(&mm) == false);
	}
	CHECK(mic_feed_step(&mm) == true);
	CHECK(mm.fd >= 0);

	/* Stale fd error (ENODEV) closes fd and lazily reopens */
	mm.next_read_err = ENODEV;
	mm.mic_retry = 0;
	CHECK(mic_feed_step(&mm) == false);
	CHECK(mm.fd < 0);
	CHECK(mm.close_calls == 1);
	CHECK(mic_feed_step(&mm) == true);
	CHECK(mm.fd >= 0);
}

static void
test_camera_fast_open_avoids_double_bringup(void)
{
	/* Without vayu_cam_fast_open: switching from sensor 1 (Wide) to sensor 3 (UW) boots Wide FIRST! */
	struct fast_open_model old_way = {
		.fast_open = false,
		.still_keep = false,
		.still_ok = true,
		.still_preview = false,
		.kernel_supports_stills = true,
		.kernel_current_sensor = 1u,
		.kernel_current_mode = 0u,
	};
	sim_worker_open_and_read(&old_way, 3u);
	CHECK(old_way.sensor_bringups == 2);
	CHECK(old_way.first_booted_sensor == 1u);

	/* With vayu_cam_fast_open=1: pre-selects sensor 3 directly -> 1 bring-up only! */
	struct fast_open_model new_way = old_way;
	new_way.fast_open = true;
	new_way.kernel_current_sensor = 1u;
	new_way.sensor_bringups = 0;
	sim_worker_open_and_read(&new_way, 3u);
	CHECK(new_way.sensor_bringups == 1);
	CHECK(new_way.first_booted_sensor == 3u);
	CHECK(new_way.first_booted_mode == 0u);

	/* Stills fallback when kernel returns EINVAL on mode 1 */
	struct fast_open_model fb = {
		.fast_open = true,
		.still_keep = true,
		.still_ok = true,
		.still_preview = true,
		.kernel_supports_stills = false,
		.kernel_current_sensor = 1u,
		.kernel_current_mode = 0u,
	};
	sim_worker_open_and_read(&fb, 2u);
	CHECK(fb.sensor_bringups == 1);
	CHECK(fb.first_booted_sensor == 2u);
	CHECK(fb.first_booted_mode == 0u);
	CHECK(fb.still_ok == false);
}

int
main(void)
{
	printf("=== test_n01_cam (HakiOS iOS 16.5 f38 camera unit tests) ===\n");
	RUN_TEST(test_repro_pre_f38_regression);
	RUN_TEST(test_f38_post_start_idle_reset_fixes_all_4_phases);
	RUN_TEST(test_f38_ioctl_heartbeat_multi_frame_and_early_exit);
	RUN_TEST(test_bootarg_precedence_and_clamping);
	RUN_TEST(test_cpufreq_camera_hold_ddr_l3_thermal);
	RUN_TEST(test_mic_lazy_open_and_stale_recovery);
	RUN_TEST(test_camera_fast_open_avoids_double_bringup);
	printf("=== RESULT: %d/%d PASSED ===\n", g_tests_passed, g_tests_run);
	return g_tests_passed == g_tests_run ? 0 : 1;
}
