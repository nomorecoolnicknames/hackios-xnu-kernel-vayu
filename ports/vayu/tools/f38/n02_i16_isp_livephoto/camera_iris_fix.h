/*
 * camera_iris_fix.h: Pure-C Live Photo (Iris) state machine, PTS synchronization, and codec/format
 * policy for HakiOS iOS 16.5 (vayu / SM8150, round f38).
 *
 * Strictly opt-in behind vayu_cam_iris_fix=1 (default 0; enabled by umbrella vayu_f38=1 unless
 * overridden with vayu_cam_iris_fix=0). Zero Apple/iOS headers required so the host unit test
 * (test_n02_isp.c) verifies every transition exhaustively.
 *
 * Root causes addressed in mediaserverd (inject_media.c) and camera_device.c:
 *   1. BWIrisStagingNode enqueueIrisRequest: refuses requests with -16953 (!_valveOpen ||
 *      _valveDraining || _finishingAllEnqueuedRequests) or -16954 (settingsID < _valveOpenerSettingsID),
 *      causing the still photo to save WITHOUT its Live Photo .MOV clip.
 *   2. FigCaptureSourceVideoFormat advertised IrisVideoStabilizationSupported=true while VIS is
 *      forced off (videoStabilizationMethod=0), creating a VIS/non-VIS pipeline mismatch.
 *   3. BWAudioSourceNode swallows 'nope' and injects 48 kHz 16-bit mono PCM without making its
 *      BWNodeOutput liveFormat match, starving BWIrisStagingNode's audio staging queue (_emittedFirstAudio=0).
 *   4. frame_time() period-grid PTS can drift away from host time across AE long-exposure changes or
 *      mode switches, desynchronizing still/video/audio PTS windows in BWIrisStagingNode.
 *   5. vayu_cam_photo_jpeg=1 returns 0 (instead of 'jpeg' 0x6a706567) from outputFormat even when
 *      movieMode > 0, and BWQuickTimeMovieFileSinkNode requesting 'avc1' fails with -12908 because
 *      only VCPHEVC ('hvc1') is registered (and single-threaded unless com.apple.VideoProcessing
 *      sets threading=auto / max-threads=6).
 */
#ifndef CAMERA_IRIS_FIX_H
#define CAMERA_IRIS_FIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define IRIS_ERR_VALVE_CLOSED     (-16953) /* 0xFFFFBDC7: !_valveOpen || _finishing || _draining */
#define IRIS_ERR_STALE_OPENER_ID  (-16954) /* 0xFFFFBDC6: settingsID < _valveOpenerSettingsID */

#define IRIS_FOURCC_JPEG          0x6a706567u /* 'jpeg' */
#define IRIS_FOURCC_AVC1          0x61766331u /* 'avc1' */
#define IRIS_FOURCC_HVC1          0x68766331u /* 'hvc1' */

/* ---- 1. Boot-arg parser (shared with camera_isp_pro.h semantics) ------------------------------- */

static inline bool
iris_fix_parse_bootargs(const char *args)
{
	const char *p;
	bool enabled = false;

	if (args == NULL) {
		return false;
	}
	/* Umbrella vayu_f38=1 enables iris_fix unless explicitly overridden by vayu_cam_iris_fix=0 */
	for (p = args; (p = strstr(p, "vayu_f38=")) != NULL; p += 9) {
		if (p == args || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n') {
			char *end = NULL;
			long v = strtol(p + 9, &end, 10);
			if (end != p + 9) {
				enabled = (v != 0);
				break;
			}
		}
	}
	for (p = args; (p = strstr(p, "vayu_cam_iris_fix=")) != NULL; p += 18) {
		if (p == args || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n') {
			char *end = NULL;
			long v = strtol(p + 18, &end, 10);
			if (end != p + 18) {
				enabled = (v != 0);
				break;
			}
		}
	}
	return enabled;
}

/* ---- 2. BWIrisStagingNode enqueueIrisRequest: recovery state machine --------------------------- */

struct iris_staging_snapshot {
	bool    valve_open;
	bool    finishing;
	bool    draining;
	bool    emitted_first_audio;
	int64_t opener_id;
	int     emitted_count;
};

enum iris_enqueue_action {
	IRIS_ACT_OK = 0,                 /* original enqueue succeeded (rc == 0) */
	IRIS_ACT_OPEN_VALVE_AND_RETRY,   /* valve closed (not finishing/draining): call openValveWithIrisRequest:, retry */
	IRIS_ACT_CLEAR_DRAIN_AND_RETRY,  /* stale drain flag stuck while not finishing: close/reopen valve, retry */
	IRIS_ACT_SYNC_OPENER_AND_RETRY,  /* settingsID < _valveOpenerSettingsID (-16954): sync opener ID, retry */
	IRIS_ACT_ABORT_FINISHING,        /* _finishingAllEnqueuedRequests == true: genuine teardown, do not touch */
	IRIS_ACT_PASSTHROUGH,            /* unrecognized status or already retried: return original status */
};

static inline enum iris_enqueue_action
iris_fix_enqueue_decision(const struct iris_staging_snapshot *st, int64_t settings_id, int orig_rc, int attempt)
{
	if (orig_rc == 0) {
		return IRIS_ACT_OK;
	}
	if (st == NULL || attempt >= 2) {
		return IRIS_ACT_PASSTHROUGH;
	}
	if (st->finishing) {
		/* Node is genuinely shutting down; never force-open a tearing-down graph */
		return IRIS_ACT_ABORT_FINISHING;
	}
	if (orig_rc == IRIS_ERR_VALVE_CLOSED) {
		if (st->draining) {
			return IRIS_ACT_CLEAR_DRAIN_AND_RETRY;
		}
		if (!st->valve_open) {
			return IRIS_ACT_OPEN_VALVE_AND_RETRY;
		}
		return IRIS_ACT_PASSTHROUGH;
	}
	if (orig_rc == IRIS_ERR_STALE_OPENER_ID) {
		if (settings_id >= 0 && settings_id < st->opener_id) {
			return IRIS_ACT_SYNC_OPENER_AND_RETRY;
		}
		return IRIS_ACT_PASSTHROUGH;
	}
	return IRIS_ACT_PASSTHROUGH;
}

/* ---- 3. Drift-bounded monotonic PTS synchronizer for Live Photo video/still/audio alignment ---- */

struct iris_pts_tracker {
	bool     have;
	uint64_t last_pts;
	uint64_t resyncs;
};

/*
 * Rebuilds presentation timestamps on the clean sensor period grid while keeping them strictly
 * monotonic AND within +-2 periods of real host capture time (`raw_start = frame_done - readout`).
 * This prevents video/still PTS from drifting away from host-stamped audio during Live Photo
 * circular buffering when AE changes frame_lines or sensors switch modes.
 */
static inline uint64_t
iris_fix_pts_sync(struct iris_pts_tracker *tr, uint64_t raw_start, uint64_t period, bool continuous_mode)
{
	uint64_t candidate, drift;
	int64_t delta, n;

	if (tr == NULL || period == 0) {
		return raw_start;
	}
	if (!tr->have) {
		tr->have = true;
		tr->last_pts = raw_start;
		return raw_start;
	}
	/* Large backward jump (clock reset / invalid frame) */
	if (raw_start + 4u * period < tr->last_pts) {
		if (!continuous_mode) {
			tr->last_pts = raw_start;
			tr->resyncs++;
			return raw_start;
		}
		/* In continuous Live Photo / recording mode, never go backwards: step 1 period */
		tr->last_pts += period;
		return tr->last_pts;
	}
	/* Large forward gap outside continuous mode resets timeline cleanly */
	if (raw_start > tr->last_pts + 4u * period && !continuous_mode) {
		tr->last_pts = raw_start;
		tr->resyncs++;
		return raw_start;
	}
	delta = (int64_t)raw_start - (int64_t)tr->last_pts;
	n = (delta + (int64_t)(period / 2u)) / (int64_t)period;
	if (n < 1) {
		n = 1;
	}
	candidate = tr->last_pts + (uint64_t)n * period;
	/*
	 * Drift guard: if accumulated period rounding or an AE frame_lines change drifted candidate
	 * more than 2 periods away from real host time, gently pull it back (still strictly > last_pts).
	 */
	drift = candidate > raw_start ? candidate - raw_start : raw_start - candidate;
	if (drift > 2u * period) {
		uint64_t floor_pts = tr->last_pts + (period / 4u > 1u ? period / 4u : 1u);
		candidate = raw_start > floor_pts ? raw_start : floor_pts;
		tr->resyncs++;
	}
	if (candidate <= tr->last_pts) {
		candidate = tr->last_pts + 1u;
	}
	tr->last_pts = candidate;
	return candidate;
}

/* ---- 4. Live Photo still outputFormat & movie codec compatibility helpers ---------------------- */

/*
 * When vayu_cam_photo_jpeg=1 forces photo_format=0, FigCaptureStillImageSettings in Live Photo mode
 * (movie_mode > 0) expects a valid FourCC ('jpeg' = 0x6a706567) rather than 0, so the still +
 * iris movie pair validates cleanly inside BWFigCaptureSession / BWIrisStagingNode.
 */
static inline int
iris_fix_still_format(int asked_format, int forced_photo_format, int movie_mode, bool iris_fix_on)
{
	if (forced_photo_format < 0) {
		return asked_format;
	}
	if (iris_fix_on && forced_photo_format == 0 && movie_mode > 0) {
		return (int)IRIS_FOURCC_JPEG;
	}
	return forced_photo_format;
}

/*
 * On vayu (no Apple AVE hardware), only software VCPHEVC ('hvc1') is registered for VideoToolbox
 * encoding. Rewriting 'avc1' -> 'hvc1' in Live Photo / movie recording settings prevents -12908
 * (kVTCouldNotFindVideoEncoderErr) inside BWQuickTimeMovieFileSinkNode.
 */
static inline bool
iris_fix_should_rewrite_codec_str(const char *codec)
{
	return codec != NULL && strcmp(codec, "avc1") == 0;
}

#endif /* CAMERA_IRIS_FIX_H */
