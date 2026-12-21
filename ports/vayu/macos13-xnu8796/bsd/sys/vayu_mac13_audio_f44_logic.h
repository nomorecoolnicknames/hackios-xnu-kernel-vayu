/*
 * vayu_mac13_audio_f44_logic.h
 *
 * Pure C11 freestanding logic header for F44-06 (macOS 13.4 Audio fixes A1-A8):
 *   - A1: Speaker device matching ("Built-in Speakers" / "HakiosBuiltInSpeakers"
 *         + legacy "Vayu Speaker" / "com.hakios.maudio.speaker")
 *   - A2: Refcounted microphone ownership (per-client fMicWanted + global
 *         gMicActiveClients + kernel-side refcount step for /dev/hakios-mic)
 *   - A3: Accurate playback drop accounting (taken / lost / stretch_lost,
 *         guarded against sink over-reporting and no-sink buffer pressure)
 *   - A4/A5: Opt-in macOS audio boot-arg resolution (macos_audio_f44=1):
 *            implies vayu_audio_amp=1 & vayu_audio_xnu_tlmm=1 unless explicitly
 *            overridden to 0, enforces balanced stereo L/R within hardware-safe
 *            ceilings (DVC_TOP=55 / EAR_DVC_TOP=52, eliminating 12 dB skew),
 *            and reports exact ceiling status for accurate kernel logging
 *   - A7: CoreAudio HAL element validation (accepts elements 0/1/2 for volume
 *         and mute controls + stereo channel names; rejects >= 3)
 *   - A8: Jack state transition logic (clears stale jack_present on state <= 0,
 *         including sysctl errors state < 0)
 *
 * Freestanding C11: uses only <stdint.h>, <stdbool.h>, <stddef.h>.
 * Safe to include from XNU C, XNU C++ (extern "C"), macOS HAL C, and host tests.
 */
#ifndef VAYU_MAC13_AUDIO_F44_LOGIC_H
#define VAYU_MAC13_AUDIO_F44_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Constants matching bsd/dev/vayu_audio.c & bsd/sys/hakios.audio.uc.h ---- */

#define VAYU_MAC13_DVC_DEFAULT          52u /* -6 dB */
#define VAYU_MAC13_DVC_TOP              55u /* 0 dB (TAS2562 bottom speaker ceiling) */
#define VAYU_MAC13_EAR_DVC_DEFAULT      46u /* -18 dB */
#define VAYU_MAC13_EAR_DVC_TOP          52u /* -6 dB (TAS2564 earpiece hardware ceiling) */
#define VAYU_MAC13_DVC_MAX_LR_DIFF      (VAYU_MAC13_DVC_TOP - VAYU_MAC13_EAR_DVC_TOP) /* 3 steps = 6 dB */

#define VAYU_MAC13_UC_MAX_FRAMES        256u
#define VAYU_MAC13_AUDIO_FRAME_BYTES    4u

#define VAYU_MAC13_HAL_ELEM_MAIN        0u
#define VAYU_MAC13_HAL_ELEM_LEFT        1u
#define VAYU_MAC13_HAL_ELEM_RIGHT       2u

/* ---- Opt-in boot-arg resolution (default 0: strictly opt-in) ---- */

struct vayu_mac13_f44_flags_in {
	bool f44_master_explicit;
	uint32_t f44_master_arg;
	bool mic_refcount_explicit;
	uint32_t mic_refcount_arg;
	bool drop_acct_explicit;
	uint32_t drop_acct_arg;
	bool amp_auto_explicit;
	uint32_t amp_auto_arg;
};

struct vayu_mac13_f44_flags {
	bool f44_master;
	bool mic_refcount;
	bool drop_acct;
	bool amp_auto;
};

static inline struct vayu_mac13_f44_flags
vayu_mac13_resolve_f44_flags(const struct vayu_mac13_f44_flags_in *in)
{
	struct vayu_mac13_f44_flags out;
	bool master;

	out.f44_master = false;
	out.mic_refcount = false;
	out.drop_acct = false;
	out.amp_auto = false;
	if (in == NULL) {
		return out;
	}
	master = in->f44_master_explicit && (in->f44_master_arg != 0u);
	out.f44_master = master;
	out.mic_refcount = in->mic_refcount_explicit ? (in->mic_refcount_arg != 0u) : master;
	out.drop_acct = in->drop_acct_explicit ? (in->drop_acct_arg != 0u) : master;
	out.amp_auto = in->amp_auto_explicit ? (in->amp_auto_arg != 0u) : master;
	return out;
}

/* ---- A2: Refcounted microphone ownership ---- */

enum vayu_mac13_mic_action {
	VAYU_MAC13_MIC_NOOP  = 0,
	VAYU_MAC13_MIC_START = 1, /* refcount transitioned 0 -> 1: call vayu_audio_mic_want(true) */
	VAYU_MAC13_MIC_STOP  = 2  /* refcount transitioned 1 -> 0: call vayu_audio_mic_want(false) */
};

struct vayu_mac13_mic_refcount {
	uint32_t active_clients; /* gMicActiveClients */
};

struct vayu_mac13_mic_client {
	bool mic_wanted; /* per-client fMicWanted */
};

static inline enum vayu_mac13_mic_action
vayu_mac13_mic_client_set(struct vayu_mac13_mic_refcount *rc,
    struct vayu_mac13_mic_client *client, bool want)
{
	if (rc == NULL || client == NULL) {
		return VAYU_MAC13_MIC_NOOP;
	}
	if (want == client->mic_wanted) {
		/* Idempotent: repeated open(1) or close(0) on the same client is a no-op. */
		return VAYU_MAC13_MIC_NOOP;
	}
	if (want) {
		uint32_t prev = rc->active_clients;

		client->mic_wanted = true;
		if (rc->active_clients < UINT32_MAX) {
			rc->active_clients++;
		}
		return (prev == 0u) ? VAYU_MAC13_MIC_START : VAYU_MAC13_MIC_NOOP;
	}
	client->mic_wanted = false;
	if (rc->active_clients > 0u) {
		rc->active_clients--;
		if (rc->active_clients == 0u) {
			return VAYU_MAC13_MIC_STOP;
		}
	}
	return VAYU_MAC13_MIC_NOOP;
}

static inline enum vayu_mac13_mic_action
vayu_mac13_mic_client_close(struct vayu_mac13_mic_refcount *rc,
    struct vayu_mac13_mic_client *client)
{
	return vayu_mac13_mic_client_set(rc, client, false);
}

/*
 * Kernel-side refcount step in vayu_audio.c shared between HakiosAudioUserClient
 * (vayu_audio_mic_want) and /dev/hakios-mic (ios_mic_open / ios_mic_close).
 * Returns true iff the underlying capture state must transition (0 -> 1 or 1 -> 0).
 */
static inline bool
vayu_mac13_mic_kernel_refcount_step(uint32_t *refcount, bool on)
{
	if (refcount == NULL) {
		return false;
	}
	if (on) {
		uint32_t prev = *refcount;

		if (*refcount < UINT32_MAX) {
			(*refcount)++;
		}
		return prev == 0u;
	}
	if (*refcount == 0u) {
		return false;
	}
	(*refcount)--;
	return *refcount == 0u;
}

/* ---- A3: Accurate playback drop accounting ---- */

struct vayu_mac13_write_accounting {
	uint32_t requested;
	uint32_t taken;
	uint32_t lost;
};

static inline struct vayu_mac13_write_accounting
vayu_mac13_audio_account_write(uint32_t requested, bool has_sink,
    bool has_recorder, uint32_t sink_taken)
{
	struct vayu_mac13_write_accounting acct;

	acct.requested = requested;
	if (has_sink) {
		acct.taken = (sink_taken > requested) ? requested : sink_taken;
	} else if (has_recorder) {
		acct.taken = requested;
	} else {
		acct.taken = 0u;
	}
	acct.lost = requested - acct.taken;
	return acct;
}

/* ---- A4 & A5: Amp auto-enable, balanced stereo L/R & ceiling status ---- */

struct vayu_mac13_boot_cfg {
	bool macos_full;        /* macos_audio_full=1 */
	bool f44_amp_auto;      /* opt-in: macos_audio_f44=1 or macos_audio_amp_auto=1 (default 0) */
	bool amp_explicit;      /* vayu_audio_amp was explicitly passed in boot-args */
	uint32_t amp_arg;
	bool tlmm_explicit;     /* vayu_audio_xnu_tlmm was explicitly passed in boot-args */
	uint32_t tlmm_arg;
	bool ear_explicit;      /* vayu_audio_ear was explicitly passed in boot-args */
	uint32_t ear_arg;
	bool dvc_explicit;      /* vayu_audio_dvc was explicitly passed in boot-args */
	uint32_t dvc_arg;
	bool dvc_max_explicit;  /* vayu_audio_dvc_max was explicitly passed in boot-args */
	uint32_t dvc_max_arg;
	bool ear_dvc_explicit;  /* vayu_audio_ear_dvc was explicitly passed in boot-args */
	uint32_t ear_dvc_arg;
	bool sound_keep;        /* vayu_sound_keep=1 */
};

struct vayu_mac13_resolved_cfg {
	uint32_t amp_enabled;       /* 0 or 1 */
	uint32_t xnu_tlmm;          /* 0 or 1 */
	bool ear_enabled;
	uint32_t dvc_index;         /* <= dvc_most <= VAYU_MAC13_DVC_TOP (55) */
	uint32_t dvc_most;          /* <= VAYU_MAC13_DVC_TOP (55) */
	uint32_t ear_dvc_index;     /* <= VAYU_MAC13_EAR_DVC_TOP (52) */
	bool ear_at_ceiling;        /* ear_dvc_index == VAYU_MAC13_EAR_DVC_TOP */
	int32_t dvc_db;             /* 2 * dvc_index - 110 */
	int32_t ear_dvc_db;         /* 2 * ear_dvc_index - 110 */
	int32_t lr_imbalance_db;    /* dvc_db - ear_dvc_db */
	bool amp_auto_implied;      /* true iff macos_full && f44_amp_auto implied amp or tlmm */
	bool lr_balance_corrected;  /* true iff ear_dvc_index was lifted to fix >6 dB L/R skew */
	uint32_t ear_dvc_before;    /* original clamped ear_dvc_index before L/R correction */
};

static inline int32_t
vayu_mac13_dvc_to_db(uint32_t index)
{
	return 2 * (int32_t)index - 110;
}

static inline struct vayu_mac13_resolved_cfg
vayu_mac13_audio_resolve_boot_cfg(const struct vayu_mac13_boot_cfg *cfg)
{
	struct vayu_mac13_resolved_cfg r;
	uint32_t dvc = VAYU_MAC13_DVC_DEFAULT;
	uint32_t dvc_most = VAYU_MAC13_DVC_DEFAULT;
	uint32_t ear = 0u;
	uint32_t ear_dvc = VAYU_MAC13_EAR_DVC_DEFAULT;
	bool auto_en;

	r.amp_enabled = 0u;
	r.xnu_tlmm = 0u;
	r.ear_enabled = false;
	r.dvc_index = dvc;
	r.dvc_most = dvc_most;
	r.ear_dvc_index = ear_dvc;
	r.ear_at_ceiling = false;
	r.dvc_db = vayu_mac13_dvc_to_db(dvc);
	r.ear_dvc_db = vayu_mac13_dvc_to_db(ear_dvc);
	r.lr_imbalance_db = r.dvc_db - r.ear_dvc_db;
	r.amp_auto_implied = false;
	r.lr_balance_corrected = false;
	r.ear_dvc_before = ear_dvc;
	if (cfg == NULL) {
		return r;
	}

	auto_en = cfg->macos_full && cfg->f44_amp_auto;

	/*
	 * A5: When macos_audio_full=1 AND opt-in f44_amp_auto=1, cleanly imply
	 * vayu_audio_amp=1 and vayu_audio_xnu_tlmm=1 unless explicitly overridden
	 * (including explicit =0, which always wins).
	 */
	if (cfg->amp_explicit) {
		r.amp_enabled = (cfg->amp_arg != 0u) ? 1u : 0u;
	} else if (auto_en) {
		r.amp_enabled = 1u;
		r.amp_auto_implied = true;
	}

	if (cfg->tlmm_explicit) {
		r.xnu_tlmm = (cfg->tlmm_arg != 0u) ? 1u : 0u;
	} else if (auto_en) {
		r.xnu_tlmm = 1u;
		r.amp_auto_implied = true;
	}

	/* Defaults under macos_audio_full=1 */
	if (cfg->macos_full) {
		dvc = VAYU_MAC13_DVC_TOP;
		dvc_most = VAYU_MAC13_DVC_TOP;
		ear = 1u;
	}

	if (cfg->dvc_explicit) {
		dvc = cfg->dvc_arg;
	}
	if (cfg->dvc_max_explicit) {
		dvc_most = cfg->dvc_max_arg;
	}
	if (cfg->ear_explicit) {
		ear = cfg->ear_arg;
	}

	if (dvc_most > VAYU_MAC13_DVC_TOP) {
		dvc_most = VAYU_MAC13_DVC_TOP;
	}
	if (cfg->sound_keep && !cfg->macos_full && dvc_most > VAYU_MAC13_DVC_DEFAULT) {
		dvc_most = VAYU_MAC13_DVC_DEFAULT;
	}
	if (dvc > dvc_most) {
		dvc = dvc_most;
	}

	if (cfg->ear_dvc_explicit) {
		ear_dvc = cfg->ear_dvc_arg;
	} else if (cfg->macos_full) {
		ear_dvc = (dvc > VAYU_MAC13_EAR_DVC_TOP) ? VAYU_MAC13_EAR_DVC_TOP : dvc;
	}
	if (ear_dvc > VAYU_MAC13_EAR_DVC_TOP) {
		ear_dvc = VAYU_MAC13_EAR_DVC_TOP;
	}
	r.ear_dvc_before = ear_dvc;

	/*
	 * A4: Balanced stereo L/R under opt-in macos_audio_f44=1 + macos_audio_full=1.
	 * Legacy mac13-f43 boot-args passed vayu_audio_dvc=52 (-6 dB) and
	 * vayu_audio_ear_dvc=46 (-18 dB), creating a 12 dB L/R imbalance.
	 * When ear is enabled and not explicitly muted (ear_dvc > 0), keep the gap
	 * within VAYU_MAC13_DVC_MAX_LR_DIFF (6 dB = DVC_TOP 55 vs EAR_DVC_TOP 52)
	 * while never exceeding hardware ceiling EAR_DVC_TOP (52).
	 */
	if (auto_en && ear != 0u && ear_dvc > 0u && dvc > ear_dvc &&
	    (dvc - ear_dvc) > VAYU_MAC13_DVC_MAX_LR_DIFF) {
		uint32_t balanced = (dvc > VAYU_MAC13_EAR_DVC_TOP) ? VAYU_MAC13_EAR_DVC_TOP : dvc;

		if (balanced > ear_dvc) {
			ear_dvc = balanced;
			r.lr_balance_corrected = true;
		}
	}

	r.ear_enabled = (ear != 0u);
	r.dvc_index = dvc;
	r.dvc_most = dvc_most;
	r.ear_dvc_index = ear_dvc;
	r.ear_at_ceiling = (ear_dvc == VAYU_MAC13_EAR_DVC_TOP);
	r.dvc_db = vayu_mac13_dvc_to_db(dvc);
	r.ear_dvc_db = vayu_mac13_dvc_to_db(ear_dvc);
	r.lr_imbalance_db = r.dvc_db - r.ear_dvc_db;
	return r;
}

/* ---- A7: CoreAudio HAL property element validation ---- */

static inline bool
vayu_mac13_hal_element_allowed(uint32_t element, bool is_volume_control,
    bool is_mute_control, bool is_stereo_output_device,
    bool is_element_name_selector)
{
	if (element == VAYU_MAC13_HAL_ELEM_MAIN) {
		return true;
	}
	if (element == VAYU_MAC13_HAL_ELEM_LEFT || element == VAYU_MAC13_HAL_ELEM_RIGHT) {
		if (is_volume_control || is_mute_control) {
			return true;
		}
		if (is_stereo_output_device && is_element_name_selector) {
			return true;
		}
	}
	return false;
}

/* ---- A8: Jack state transition logic (clears stale state on state < 0) ---- */

enum vayu_mac13_jack_event {
	VAYU_MAC13_JACK_UNCHANGED = 0,
	VAYU_MAC13_JACK_ATTACH    = 1, /* state >= 1 and was absent */
	VAYU_MAC13_JACK_DETACH    = 2  /* state <= 0 (unplugged OR sysctl error < 0) and was present */
};

static inline enum vayu_mac13_jack_event
vayu_mac13_jack_transition(int32_t state, bool currently_present)
{
	if (state >= 1 && !currently_present) {
		return VAYU_MAC13_JACK_ATTACH;
	}
	if (state <= 0 && currently_present) {
		return VAYU_MAC13_JACK_DETACH;
	}
	return VAYU_MAC13_JACK_UNCHANGED;
}

static inline bool
vayu_mac13_jack_route_active(int32_t jack_state, int32_t route_sysctl)
{
	return (jack_state >= 1) && (route_sysctl == 1);
}

/* ---- A1: Speaker device matching (Built-in Speakers + legacy Vayu Speaker) ---- */

static inline bool
vayu_mac13_streq(const char *a, const char *b)
{
	size_t i = 0u;

	if (a == NULL || b == NULL) {
		return false;
	}
	while (a[i] != '\0' && b[i] != '\0') {
		if (a[i] != b[i]) {
			return false;
		}
		i++;
	}
	return a[i] == b[i];
}

static inline bool
vayu_mac13_audio_is_speaker_device(const char *name, const char *uid)
{
	if (uid != NULL) {
		if (vayu_mac13_streq(uid, "HakiosBuiltInSpeakers") ||
		    vayu_mac13_streq(uid, "com.hakios.maudio.speaker")) {
			return true;
		}
	}
	if (name != NULL) {
		if (vayu_mac13_streq(name, "Built-in Speakers") ||
		    vayu_mac13_streq(name, "Vayu Speaker")) {
			return true;
		}
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_MAC13_AUDIO_F44_LOGIC_H */
