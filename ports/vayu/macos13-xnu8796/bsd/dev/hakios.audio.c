/*
 * /dev/hakios-audio: the sound that iOS plays (see sys/hakios.audio.h).
 *
 * What is written goes two ways:
 *
 *   to a sink   a driver that plays it: the virtio sound device under QEMU
 *               (hakios.virtio_sound.c). On the phone there is none yet (hakios.speaker.c
 *               is where it begins).
 *
 *   into a recording, with boot-arg rec_sound=N: the first N seconds of sound are also kept
 *               in one piece of memory that is left in place when the kernel returns to the
 *               loader, which hands it to the host ("xl sound"; under QEMU, the monitor's
 *               pmemsave), where tools/sound.py makes a WAV file of it. Only what is played
 *               takes room, the silence in between does not: every write is stored with the
 *               time it was made.
 *
 *                 struct rec_header, then per write: struct rec_block, frames * 4 bytes
 *
 *               With rec_sound_fed=1 as well, the recording has instead what the speakers' guard
 *               let through (hakios.guard.c, on the phone): what reaches the amplifiers. With
 *               rec_sound_mic=1, what the main microphone hears (hakios.mic.c, mic=3), in both
 *               channels.
 *
 * When the writer has stopped, a line in the log says how long it wrote, at what rate, how much
 * of it was not silence and how loud: the only way to "hear" a machine one cannot listen to.
 * (The audio server writes for as long as its device runs, a second or two beyond the sound.)
 *
 * macos_vol_sync=1: the volume of the system's output, as the macOS HAL (HakiosAudio.driver) sets it,
 * is the speakers' volume too. The HAL reaches this file through its IOKit user client
 * (iokit/Kernel/HakiosAudio.cpp: hakios_audio_user_volume(), which calls audio_ioctl() with no device
 * and no process), and what it sets is taken exactly as iOS's plug-in's HAKIOS_AUDIO_SET_VOLUME is,
 * so that the sound's path (bsd/dev/vayu_audio.c, the watcher) sets the amplifiers by it. Each such
 * change is said in the log with its generation, and each arms one look at the panel for the volume's
 * OSD (bsd/dev/vayu_vol_osd.c: how long the picture keeps changing after it). With 0 or absent,
 * nothing is said and nothing is watched: the volume is taken and used exactly as before, and a
 * volume that came this way is not marked (struct hakios_audio_volume_state's hal).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/hakios.audio.h>
#include <sys/vayu_mac13_audio_f44_logic.h>
#include <sys/vayu_audio.h>
#include <sys/vayu_haptic.h>
#include <sys/vayu_modem.h>
#include <sys/vayu_slpi.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/vm_kern.h>

extern uint64_t kvtophys(vm_offset_t va);       /* pmap_paddr_t */

#define CHUNK_FRAMES    1024            /* what one pass of write() moves */
#define QUIET_MS        500             /* no write for this long: the writer has stopped */
#define SILENCE         8               /* samples no larger than this are silence */
#define REC_MAX_SECONDS 1200            /* 220 MB */

struct rec_header {
	char     magic[8];              /* "RWSND001" */
	uint32_t rate, channels;        /* HAKIOS_AUDIO_RATE, HAKIOS_AUDIO_CHANNELS; the samples are 16-bit */
	uint32_t blocks;
	uint32_t reserved;
};
struct rec_block {
	uint64_t nanoseconds;           /* when it was written, since the kernel started */
	uint32_t frames;
	uint32_t reserved;
};

/* { physical address, bytes, kernel address } of the recording, for the loader: osfmk/arm64/loader_return.c */
extern uint64_t loader_sound[3];

static LCK_GRP_DECLARE(audio_lck_grp, "hakios-audio");
static LCK_MTX_DECLARE(audio_lock, &audio_lck_grp);

static hakios_audio_sink_t audio_sink;
static bool audio_initialized;
static bool f44_drop_acct; /* opt-in: macos_audio_f44=1 or macos_audio_drop_acct=1 */

static uint8_t *rec_base;
static bool rec_fed;                    /* boot-arg rec_sound_fed=1: what the guard let through is recorded, not what was written */
static bool rec_mic;                    /* boot-arg rec_sound_mic=1: what the microphone hears (hakios.mic.c) */
static uint64_t rec_size, rec_used;
static uint64_t rec_frames, rec_frames_max;

/* the stretch of writing in progress */
static uint64_t stretch_first, stretch_last;    /* mach_absolute_time() of its first and its latest write */
static uint64_t stretch_frames, stretch_latest; /* frames written, and how many of them by the latest write */
static uint64_t stretch_sound, stretch_lost;    /* frames in writes that were not silence; frames the sink did not take */
static uint32_t stretch_peak;                   /* the largest sample, as an absolute value */
static thread_call_t report_call;
static bool report_armed;

static void
audio_report(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t frames, latest, sound, lost, deadline, since = 0, lasted = 0;
	uint32_t loudest;

	lck_mtx_lock(&audio_lock);
	absolutetime_to_nanoseconds(mach_absolute_time() - stretch_last, &since);
	if (since < QUIET_MS * NSEC_PER_MSEC) {
		/* still writing: look again later */
		clock_interval_to_deadline(2 * QUIET_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(report_call, deadline);
		lck_mtx_unlock(&audio_lock);
		return;
	}
	absolutetime_to_nanoseconds(stretch_last - stretch_first, &lasted);
	frames = stretch_frames;
	latest = stretch_latest;
	sound = stretch_sound;
	lost = stretch_lost;
	loudest = stretch_peak;
	stretch_frames = stretch_sound = stretch_lost = 0;
	stretch_peak = 0;
	report_armed = false;
	lck_mtx_unlock(&audio_lock);

	printf("hakios-audio: %llu.%02llu s written", frames / HAKIOS_AUDIO_RATE,
	    frames % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE);
	if (lasted >= NSEC_PER_SEC) {
		/* what was written before the latest write took the time between the first and the latest */
		printf(" at %llu frames a second", (frames - latest) * NSEC_PER_SEC / lasted);
	}
	printf(", %llu.%02llu s of it sound, peak %u%% of full scale", sound / HAKIOS_AUDIO_RATE,
	    sound % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE, loudest * 100 / 32768);
	if (lost) {
		printf(", %llu ms lost (the sink was full)", lost * 1000 / HAKIOS_AUDIO_RATE);
	}
	printf("\n");
}

/* With audio_lock held. */
static void
audio_record(const int16_t *frames, uint32_t count)
{
	struct rec_header *header = (struct rec_header *)rec_base;
	struct rec_block *block;
	uint64_t bytes = (uint64_t)count * HAKIOS_AUDIO_FRAME;

	if (rec_base == NULL || rec_frames >= rec_frames_max || rec_used + sizeof(*block) + bytes > rec_size) {
		return;
	}
	block = (struct rec_block *)(rec_base + rec_used);
	absolutetime_to_nanoseconds(mach_absolute_time(), &block->nanoseconds);
	block->frames = count;
	block->reserved = 0;
	memcpy(block + 1, frames, bytes);
	rec_used += sizeof(*block) + bytes;
	rec_frames += count;
	header->blocks++;
	loader_sound[1] = rec_used;
	if (rec_frames >= rec_frames_max) {
		printf("hakios-audio: recording finished: %llu s in %u writes\n", rec_frames / HAKIOS_AUDIO_RATE, header->blocks);
	}
}

bool
hakios_audio_recording_fed(void)
{
	return rec_fed && rec_base != NULL && rec_frames < rec_frames_max;
}

bool
hakios_audio_recording_mic(void)
{
	return rec_mic && rec_base != NULL && rec_frames < rec_frames_max;
}

/* From the speakers' feeder: what the guard let through, into the recording (rec_sound_fed=1). */
void
hakios_audio_record_fed(const int16_t *frames, uint32_t count)
{
	lck_mtx_lock(&audio_lock);
	audio_record(frames, count);
	lck_mtx_unlock(&audio_lock);
}

static uint32_t
audio_play(const int16_t *frames, uint32_t count)
{
	uint32_t loudest = 0, taken = count;
	uint64_t deadline;

	for (uint32_t i = 0; i < count * HAKIOS_AUDIO_CHANNELS; i++) {
		uint32_t level = frames[i] < 0 ? -(int32_t)frames[i] : frames[i];

		if (level > loudest) {
			loudest = level;
		}
	}
	lck_mtx_lock(&audio_lock);
	if (!rec_fed && !rec_mic) {
		audio_record(frames, count);
	}
	if (audio_sink != NULL) {
		struct vayu_mac13_write_accounting acct =
		    vayu_mac13_audio_account_write(count, true, false, audio_sink(frames, count));

		taken = acct.taken;
		stretch_lost += acct.lost;
	} else if (f44_drop_acct) {
		bool has_rec = rec_base != NULL && !rec_fed && !rec_mic && rec_frames < rec_frames_max;
		struct vayu_mac13_write_accounting acct =
		    vayu_mac13_audio_account_write(count, false, has_rec, 0);

		taken = acct.taken;
		stretch_lost += acct.lost;
	}
	stretch_last = mach_absolute_time();
	if (stretch_frames == 0) {
		stretch_first = stretch_last;
	}
	stretch_frames += count;
	stretch_latest = count;
	if (loudest > SILENCE) {
		stretch_sound += count;
	}
	if (loudest > stretch_peak) {
		stretch_peak = loudest;
	}
	if (!report_armed && report_call != NULL) {
		report_armed = true;
		clock_interval_to_deadline(2 * QUIET_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(report_call, deadline);
	}
	lck_mtx_unlock(&audio_lock);
	return taken;
}

void
hakios_audio_set_sink(const char *name, hakios_audio_sink_t sink)
{
	lck_mtx_lock(&audio_lock);
	audio_sink = sink;
	lck_mtx_unlock(&audio_lock);
	printf("hakios-audio: sound goes to %s\n", name);
}

static int
audio_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
audio_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
audio_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t frames[CHUNK_FRAMES * HAKIOS_AUDIO_CHANNELS];
	int error = 0;

	while (uio_resid(uio) >= HAKIOS_AUDIO_FRAME) {
		user_ssize_t bytes = uio_resid(uio);

		if (bytes > (user_ssize_t)sizeof(frames)) {
			bytes = sizeof(frames);
		}
		bytes -= bytes % HAKIOS_AUDIO_FRAME;
		error = uiomove((caddr_t)frames, (int)bytes, uio);
		if (error) {
			break;
		}
		audio_play(frames, (uint32_t)(bytes / HAKIOS_AUDIO_FRAME));
	}
	return error;
}

/* the speakers' volume, as iOS sets it (sys/hakios.audio.h): kept for the sink's driver to look at */
static uint32_t volume_below, volume_generation;
static bool volume_muted;
static uint32_t vol_sync;               /* macos_vol_sync=1: the macOS HAL's volume, and its OSD, watched */
static bool volume_hal;                 /* the last setting came from the macOS HAL, and vol_sync is on */

/*
 * The one place a volume is taken, and whether it came from the macOS HAL: iOS's plug-in asks through
 * its device's ioctl (a device, and the calling process); the HAL's user client has neither, and calls
 * audio_ioctl() with a null device and a null process. Only the second kind is marked, and only while
 * macos_vol_sync=1 is on -- so that a reader sees no difference from before the boot-arg at 0.
 */
static void
audio_volume_set(uint32_t below, uint32_t muted, bool hal)
{
	uint32_t generation;

	lck_mtx_lock(&audio_lock);
	volume_below = below;
	volume_muted = muted != 0;
	volume_hal = hal && vol_sync != 0;
	generation = ++volume_generation;
	lck_mtx_unlock(&audio_lock);
	if (hal && vol_sync != 0) {
		printf("hakios-audio: macos_vol_sync: the system's volume: %s%u.%03u dB under the loudest (setting %u)\n",
		    muted ? "muted; " : "", below / 8, below % 8 * 125, generation);
		hakios_vol_osd_note();
	}
}

static int
audio_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, struct proc *p)
{
	const struct hakios_audio_volume *volume = (const struct hakios_audio_volume *)data;

	if (command != HAKIOS_AUDIO_SET_VOLUME) {
		return ENOTTY;
	}
	audio_volume_set(volume->below, volume->muted, dev == 0 && p == NULL);
	printf("hakios-audio: the volume: %s%u.%03u dB under the loudest\n", volume->muted ? "muted; " : "", volume->below / 8,
	    volume->below % 8 * 125);
	return 0;
}

bool
hakios_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	lck_mtx_lock(&audio_lock);
	*below = volume_below;
	*muted = volume_muted;
	*generation = volume_generation;
	lck_mtx_unlock(&audio_lock);
	return *generation != 0;
}

bool
hakios_audio_volume_get(struct hakios_audio_volume_state *state)
{
	lck_mtx_lock(&audio_lock);
	state->below = volume_below;
	state->muted = volume_muted;
	state->generation = volume_generation;
	state->hal = volume_hal;
	lck_mtx_unlock(&audio_lock);
	return state->generation != 0;
}

static const struct cdevsw audio_cdevsw = {
	.d_open = audio_open, .d_close = audio_close, .d_read = eno_rdwrt, .d_write = audio_write,
	.d_ioctl = audio_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
audio_recording_init(void)
{
	struct rec_header *header;
	uint32_t seconds = 0, fed = 0;
	vm_offset_t memory = 0;
	uint64_t size;

	if (!PE_parse_boot_argn("rec_sound", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	if (seconds > REC_MAX_SECONDS) {
		seconds = REC_MAX_SECONDS;
	}
	/* the samples, and a block header for every write of ten milliseconds or more */
	size = sizeof(*header) + (uint64_t)seconds * (HAKIOS_AUDIO_RATE * HAKIOS_AUDIO_FRAME + 100 * sizeof(struct rec_block));
	size = round_page(size);
	/* one piece of physical memory: the loader will send it over USB as it lies */
	if (kmem_alloc_contig(kernel_map, &memory, size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("hakios-audio: no memory for a recording of %u s (%llu MB)\n", seconds, size >> 20);
		return;
	}
	header = (struct rec_header *)memory;
	memcpy(header->magic, "RWSND001", 8);
	header->rate = HAKIOS_AUDIO_RATE;
	header->channels = HAKIOS_AUDIO_CHANNELS;
	rec_size = size;
	rec_used = sizeof(*header);
	rec_frames_max = (uint64_t)seconds * HAKIOS_AUDIO_RATE;
	rec_base = (uint8_t *)memory;
	loader_sound[0] = kvtophys(memory);
	loader_sound[1] = rec_used;
	loader_sound[2] = (uint64_t)memory;
	PE_parse_boot_argn("rec_sound_fed", &fed, sizeof(fed));
	rec_fed = fed != 0;
	fed = 0;
	PE_parse_boot_argn("rec_sound_mic", &fed, sizeof(fed));
	rec_mic = fed != 0;
	printf("hakios-audio: recording the first %u s of sound%s, into %llu MB at %#llx\n", seconds,
	    rec_fed ? " as the speakers' guard lets it through" : rec_mic ? " the microphone hears (in both channels)" : "", size >> 20,
	    loader_sound[0]);
}

void
hakios_audio_init(void)
{
	int major = cdevsw_add(-1, &audio_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-audio") == NULL) {
		printf("hakios-audio: cannot create the device\n");
		return;
	}
	audio_initialized = true;
	{
		struct vayu_mac13_f44_flags_in f44_in = { 0 };
		struct vayu_mac13_f44_flags f44_out;

		f44_in.f44_master_explicit = PE_parse_boot_argn("macos_audio_f44", &f44_in.f44_master_arg, sizeof(f44_in.f44_master_arg));
		f44_in.drop_acct_explicit = PE_parse_boot_argn("macos_audio_drop_acct", &f44_in.drop_acct_arg, sizeof(f44_in.drop_acct_arg));
		f44_out = vayu_mac13_resolve_f44_flags(&f44_in);
		f44_drop_acct = f44_out.drop_acct;
	}
	PE_parse_boot_argn("macos_vol_sync", &vol_sync, sizeof(vol_sync));
	if (vol_sync != 0) {
		vol_sync = 1;
		printf("hakios-audio: macos_vol_sync=1: the macOS HAL's volume is the speakers' too, and the volume's OSD is watched\n");
		hakios_vol_osd_start();
	}
	report_call = thread_call_allocate(audio_report, NULL);
	audio_recording_init();
	hakios_virtio_sound_init();
	hakios_speaker_init();
	vayu_audio_init();
	vayu_modem_init();              /* boot-arg vayu_modem=1..3: the modem probe (load, start, QRTR services, stop) */
	vayu_slpi_init();               /* boot-arg vayu_slpi=1..3: the sensors DSP probe (load, start, QRTR services, stop) */
	hakios_haptic_init();
	hakios_torch_init();
	hakios_camera_init();
}

/* The macOS IOKit user client uses the same sink and statistics as the iOS char device. */
int
hakios_audio_user_write_ex(const int16_t *frames, uint32_t count, uint32_t *taken_out)
{
	uint32_t taken;

	if (!audio_initialized) return ENXIO;
	if (!frames || count == 0 || count > 256) return EINVAL;
	taken = audio_play(frames, count);
	if (taken_out != NULL) {
		*taken_out = taken;
	}
	return 0;
}

int
hakios_audio_user_write(const int16_t *frames, uint32_t count)
{
	return hakios_audio_user_write_ex(frames, count, NULL);
}

int
hakios_audio_user_volume(uint32_t below, uint32_t muted)
{
	if (!audio_initialized) return ENXIO;
	if (below > 48 * 8 || muted > 1) return EINVAL;
	struct hakios_audio_volume volume = { below, muted };
	return audio_ioctl(0, HAKIOS_AUDIO_SET_VOLUME, (caddr_t)&volume, 0, NULL);
}
