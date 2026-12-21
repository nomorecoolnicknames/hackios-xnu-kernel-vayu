/*
 * PORT NOTE (xnu-12377, i27-11): from the 8796 line's bsd/dev/vayu_audio.c (that tree; the wording of the
 * header below is that file's). What the port changed, and nothing else:
 *
 *  - <vm/vm_kern.h> -> <sys/vayu_dma_compat.h>: kmem_alloc()/kmem_alloc_contig() are in vm/vm_kern_xnu.h here, and
 *    ml_io_map()/kvtophys() keep the 8796 signatures (sys/vayu_dma_compat.h, A-K3);
 *  - loader_log_putc() from sys/vayu_loader.h, not an extern here;
 *  - the SMMU's lock: on 8796 a global lck_mtx_t, taken with lck_mtx_lock(&hakios_smmu_lock); here the lock has one
 *    owner and is taken through the calls of sys/vayu_locks.h (hakios_smmu_lock()/hakios_smmu_unlock()). Nothing else
 *    about the SMMU changed: the same match registers, the same contexts;
 *  - the driver starts from the audio family's VAYU_HOOK (bsd/dev/hakios.audio.c, vayu_audio27=1), not from
 *    bsd_init.c's hakios_audio_init() chain; its own boot arguments are the 8796 ones (vayu_audio=N, ...);
 *  - VAYU_12377_ABI.h for vayu_arg()/VAYU_HOOK().
 *
 * The audio DSP itself (vayu_pas.c, GLINK, QRTR and RPMh: sys/vayu_pas.h) and the voice packets (dev/vayu_voice.h)
 * are other ports of this tree; this file only names them.
 */
/*
 * The speakers of the POCO X3 Pro (vayu, SM8150-AC). Every address below belongs to this phone,
 * and nothing here is touched unless boot-arg vayu_audio=N asks for it.
 *
 * Two TI smart amplifiers, set up over I2C and fed by the SoC's quaternary MI2S, which the audio
 * DSP drives (the bring-up notes has the evidence for every
 * number here):
 *
 *   0x4c  TAS2562, the bottom speaker (Android's right channel): SDZ GPIO 92, IRQ GPIO 91
 *   0x4d  TAS2564, the earpiece / top speaker (left channel):     SDZ GPIO 89, IRQ GPIO 90
 *
 * on the bus of QUP0 serial engine 7 (i2c@89c000, GPIO 98 data and 99 clock, function qup7),
 * on which the phone's device tree has nothing else enabled. As on redwood (hakios.speaker.c),
 * I2C is done by hand: the two pins are taken from the serial engine as GPIOs for one transaction
 * and given back as they were found, so no QUP clock is involved. MI2S: GPIO 137 bit clock, 138
 * word select, 139 data to the amplifiers, 140 their I/V feedback (function qua_mi2s, only while
 * the DSP runs the port). SDZ is the chips' active-low hardware shutdown.
 *
 *   vayu_audio=1   reads, nothing else: the pins above (function, pull, drive, level); the shared
 *                  memory -- has the audio DSP run since the phone was started (its SMP2P item
 *                  443 to us), and its last words (item 423); with vayu_audio_i2c=1 also the
 *                  amplifiers' page, book and chip ID registers (0x00, 0x7f, 0x7d), but only
 *                  if both SDZ pins already read high: the chips are not woken for it; with
 *                  vayu_audio_i2c=2 they are: SDZ driven high (the driver's tas256x_hw_reset():
 *                  out of hardware shutdown into software shutdown, no output stage), 20 ms, the
 *                  same reads, and the two pins put back as found but driven low (hardware
 *                  shutdown, also when a run before left them high). No amplifier register is
 *                  written in either case; every pin write and transaction leaves a timestamped
 *                  breadcrumb, and a transaction gives up after 5 ms. Both need
 *                  vayu_audio_xnu_tlmm=1: by this port's rule XNU does not write TLMM, and the pins
 *                  are the loader's (xnuloader/loader.c, vayu_audio_pins=1 raises SDZ, and with
 *                  vayu_audio_ids=1 reads the IDs itself); without it the SDZ pins are only read
 *
 *   vayu_audio=2   ... and the audio DSP (bsd/dev/vayu_pas.c): TrustZone asked whether it offers image 1
 *                  (and which calling convention), its image (adsp.mdt, adsp.b02-b13 from fw/ of the
 *                  small image or /fw of the root; the phone's modem partition image/,
 *                  the phone's modem firmware) checked, a DSP left running stopped,
 *                  TrustZone given the header (image 1) and the place (0x8be00000), the image
 *                  written and read back; GLINK's items 478/479 and our SMP2P item 429 made in the
 *                  shared memory (nobody makes them before us on vayu); "adsp: on" to the
 *                  always-on processor; authenticated and out of reset; "up" waited for
 *                  (vayu_audio_wait=S, default 10)
 *   vayu_audio=3   ... and GLINK with it (IPCRTR, apr_audio_svc), QRTR's hello and the services it
 *                  tells of (vayu_audio_listen=S, default 3), APR: the core service asked until
 *                  the audio services say they are up (vayu_audio_apr_wait=S, default 10), and
 *                  their versions
 *
 *   vayu_jack=1    (with vayu_audio>=3) ... and the 3.5 mm jack's codec (bsd/dev/vayu_jack.c):
 *                  the audio DSP's SLIMbus NGD brought up in register mode, the WCD934x's chip ID
 *                  read, its efuse and eight bring-up writes; no sound is made
 *   vayu_jack=2    (with vayu_audio=4 vayu_sound=2) ... and the headphones: the codec's MCLK and
 *                  init, then the tone through the AFE's SLIMbus port 0x400C (the codec's ports
 *                  18/19, channels 146/147); the amplifiers stay off
 *   vayu_jack=3    ... and the 3.5 mm jack's MBHC armed and polled (kern.vayu_jack / kern.vayu_jack_gen,
 *                  the codec stays up); the tone goes to the jack only when headphones are plugged
 *                  at stream start, otherwise to the speaker, and with the feeder (vayu_sound=5) the
 *                  route follows the jack while the stream runs. vayu_jack_gain=N (1/8 dB, 0 by
 *                  default, at most 6 dB) is the guard's gain while on the headphones.
 *
 *                  At the end of the steps the DSP is kept vayu_audio_secs=S (default 2), then
 *                  shut down, unless vayu_audio_keep=1. vayu_audio_cx=1: RPMh's cx.lvl raised to
 *                  384 while it boots, and left there (a shared rail is never voted down from
 *                  here); by default it is not touched. vayu_pause=MS before each first-time
 *                  write (default 2200: time for the loader's log).
 *
 *   vayu_bt_a2dp=1 (bsd/dev/vayu_bt.c) is read here, not parsed: while the controller's link owns the sound --
 *                  a headset's synchronous link (a call, SCO/eSCO) or A2DP media over the ACL link -- the speaker
 *                  amplifiers are not driven (faded out and shut down, as on the dynamic jack route) and each way
 *                  the state changes is said once (sys/vayu_bt_audio.h, bt_watch() below). An A2DP stream is sent
 *                  by bluetoothd over the ACL link and never comes through this driver. With vayu_bt_a2dp=0 (the
 *                  default) the query answers false and nothing here changes.
 *   vayu_bt_sco=1  (with vayu_bt_a2dp=1, also parsed in bsd/dev/vayu_bt.c) ... and the headset's PCM: a call's
 *                  two directions go through the AFE's SLIMbus port 0x400e (channel 157, to the controller) and
 *                  0x400f (channel 161, from it), mono 16-bit at the rate the link's coding asks for (8 kHz CVSD
 *                  and companded links, 16 kHz for mSBC) -- reports/P/BT-SCO-AND-SMB5-SPEC.md, "BT SCO". The
 *                  playback stream keeps its ASM session and changes its COPP and its format for the call; the
 *                  capture keeps session 2 and its reads and changes its wire to 0x400f; the codec's own widgets
 *                  stay out of both (a headset has the microphone). Off by default: without it a call keeps the
 *                  phone's own path, exactly as before.
 *   vayu_audio=4   ... and sound (vayu_sound=1|2|3|6; see "step 4" below): the port, then a quiet tone
 *                  through the DSP, then the bottom speaker's amplifier at a low level
 *
 *   vayu_audio_selftest=1 (with vayu_audio=4 and vayu_audio27=1) one short PASS/FAIL check of the three paths
 *                  a run depends on, before the sound step and the keep mode (see "selftest" below)
 *   vayu_voice=N   (with vayu_audio>=3) the q6voice path of a call (MVM, CVS, CVP; see "voice" below):
 *                  1 the loopback (no modem, no call), 2 a VoLTE call, 3 a CS (CSFB) call, 4 the
 *                  sessions and the vocproc without START VOICE, 5 the AFE's own loopback only.
 *                  Needs vayu_jack>=2 (the codec's microphones), vayu_audio_xnu_tlmm=1 for the
 *                  amplifier, and vayu_mic=1 off.
 *
 * TLMM tiles: NORTH 0x03900000 (GPIO 89-92), SOUTH 0x03d00000 (98, 99, 137-140), 0x1000 per pin
 * (drivers/pinctrl/qcom/pinctrl-sm8150.c; vayu_qup_spi.c of branch vayu-qup found the first
 * tile alias at 0x03100000 unsafe to write). SMEM: reserved-memory smem@86000000, 2 MB.
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <sys/vayu_12377_abi.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/hakios.audio.h>
#include <sys/vayu_audio.h>
#include <sys/vayu_pas.h>
#include <sys/vayu_bt_audio.h>
#include <sys/vayu_jack.h>
#include <sys/vayu_audio2.h>
#include <sys/vayu_dma_compat.h>
#include <sys/vayu_loader.h>
#include <sys/vayu_locks.h>
/* F43_03_I27_CALL_MIC_SHARE */
#include <sys/vayu_cam27_f43_logic.h>

#include "vayu_voice.h"                 /* the voice services' packets (MVM/CVS/CVP); host-tested */


static uint32_t level, want_i2c, xnu_tlmm;
static bool audio_inited;               /* guard against running vayu_audio_init() twice */
static bool audio27_default_sound;      /* vayu_audio27=1 without explicit vayu_sound=: default to feeder sound=5 */
static bool selftest_only_mode;         /* vayu_audio_selftest=1 without vayu_audio27/vayu_sound: run selftest once */
static uint32_t mic_ios;                /* vayu_mic=1: /dev/hakios-mic for iOS's audio plug-in */
static uint32_t call_mic_share;         /* f43 (vayu_call_mic_share=1): pause /dev/hakios-mic during voice calls */
static volatile bool mic_paused_for_call;
static volatile bool call_conv_rearm;
static uint32_t audio2;                 /* vayu_audio2=1: iOS's own IOAudio2 device (iokit/Kernel/vayu.audio2.cpp) */
static uint32_t mic_order = 1;          /* 1: the codec's TX first, then AFE 0x4001 (R15); 0: the AFE port first (test9) */
static uint32_t mic_words_once;         /* the ASM read command's words, said once per boot */
static uint32_t command_step = 4;       /* the step command()'s lines carry (6 while the microphones are up) */
static bool feed_quiet;                 /* vayu_sound_keep=1 after its first session: the "done" lines of the commands not said,
                                         * the feeder's line every minute and the level line every 10th second */
static vm_offset_t north, south;
static bool sdz_driven;                 /* set once a step drives an SDZ pin; the quiesce only undoes what was done */

/* Every line to the loader's log as well: what is done to the amplifiers should be known even if the kernel dies. */
static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {        /* (not on the way out: loader_return runs with interrupts off) */
		printf("%s", line);
	}
	return length;
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static void
spin_us(uint32_t us)
{
	uint64_t until;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &until);
	until += mach_absolute_time();
	while (mach_absolute_time() < until) {
	}
}

/*
 * A breadcrumb: the time since the thread began and what was just done, to the loader's log as
 * well (say()): if the next one never comes, the last one says where it stopped.
 */
static uint64_t crumb_since;

static int crumb(const char *format, ...) __printflike(1, 2);

static int
crumb(const char *format, ...)
{
	char line[240];
	uint64_t ns;
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	absolutetime_to_nanoseconds(mach_absolute_time() - crumb_since, &ns);
	return say("vayu-audio: +%llu.%03llu ms: %s\n", ns / 1000000, (ns / 1000) % 1000, line);
}

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_NORTH_PHYS         0x03900000UL
#define TLMM_SOUTH_PHYS         0x03d00000UL
#define TLMM_TILE_SIZE          0x100000UL
#define CFG_OUTPUT              (1u << 9)

#define PIN_SDA                 98      /* the serial engine's first pin is the data line, the second the clock */
#define PIN_SCL                 99
#define PIN_SDZ_LEFT            89      /* 0x4d */
#define PIN_SDZ_RIGHT           92      /* 0x4c */

static vm_offset_t
tile(unsigned pin)
{
	return (pin >= 89 && pin <= 92) ? north : south;
}

static vm_offset_t
gpio_cfg(unsigned pin)                  /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
{
	return tile(pin) + 0x1000UL * pin;
}

static vm_offset_t
gpio_io(unsigned pin)                   /* bit 0 in, bit 1 out */
{
	return tile(pin) + 0x1000UL * pin + 4;
}

static const struct {
	unsigned pin;
	const char *what;
} pins[] = {
	{ 98, "I2C data (qup7 = 1)" }, { 99, "I2C clock (qup7 = 1)" },
	{ 89, "SDZ of 0x4d, TAS2564" }, { 90, "IRQ of 0x4d" }, { 92, "SDZ of 0x4c, TAS2562" }, { 91, "IRQ of 0x4c" },
	{ 137, "MI2S bit clock (qua_mi2s = 1)" }, { 138, "MI2S word select" }, { 139, "MI2S data 0, to the amplifiers" },
	{ 140, "MI2S data 1, their feedback" },
};

static void
show_pins(void)
{
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(gpio_cfg(pins[i].pin)), io = rd(gpio_io(pins[i].pin));

		say("vayu-audio: 1: gpio%u (%s): cfg %#x: function %u, pull %u, %u mA, %s, reads %u\n", pins[i].pin, pins[i].what,
		    cfg, (cfg >> 2) & 15, cfg & 3, (((cfg >> 6) & 7) + 1) * 2,
		    (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
	}
}

static bool
pin_high(unsigned pin)
{
	return rd(gpio_io(pin)) & 1;
}

/* ---- I2C by hand (hakios.speaker.c) ---------------------------------------------------------------- */

static void
half_bit(void)
{
	spin_us(5);                     /* 100 kHz at most */
}

static uint32_t taken_cfg[2], taken_io[2];

/*
 * A line is pulled low (the pin drives 0) or let go (the pin is an input and the bus's pull-ups
 * raise it). Function 0 (GPIO); the pull bits are the ones found on the pin when it was taken
 * (the maintainers' exception, 2026-10-23: pull bits preserved); drive strength 2 mA.
 */
static void
line(unsigned pin, bool high)
{
	uint32_t pull = taken_cfg[pin == PIN_SDA ? 0 : 1] & 3;

	wr(gpio_io(pin), 0);
	wr(gpio_cfg(pin), pull | (high ? 0 : CFG_OUTPUT));
}

static void
i2c_start(void)
{
	line(PIN_SDA, true);
	line(PIN_SCL, true);
	half_bit();
	line(PIN_SDA, false);
	half_bit();
	line(PIN_SCL, false);
	half_bit();
}

static void
i2c_stop(void)
{
	line(PIN_SDA, false);
	half_bit();
	line(PIN_SCL, true);
	half_bit();
	line(PIN_SDA, true);
	half_bit();
}

static uint64_t i2c_deadline;           /* mach_absolute_time() past which a transaction gives up */
static bool i2c_late;
static bool i2c_quiet;                  /* while sound plays: a crumb only for a transaction that fails */

static bool
i2c_overdue(void)
{
	if (!i2c_late && mach_absolute_time() > i2c_deadline) {
		i2c_late = true;
	}
	return i2c_late;
}

static bool
i2c_bit(bool out)
{
	bool in;

	if (i2c_overdue()) {
		return true;            /* (reads as "not acknowledged": the transaction ends) */
	}

	line(PIN_SDA, out);
	half_bit();
	line(PIN_SCL, true);
	for (unsigned stretched = 0; !pin_high(PIN_SCL) && stretched < 100; stretched++) {
		half_bit();
	}
	half_bit();
	in = pin_high(PIN_SDA);
	line(PIN_SCL, false);
	return in;
}

/* Returns true if the byte was acknowledged. */
static bool
i2c_write(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		i2c_bit((byte >> bit) & 1);
	}
	return !i2c_bit(true);
}

static uint8_t
i2c_read(bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)(byte << 1 | i2c_bit(true));
	}
	i2c_bit(!more);
	return byte;
}

static void
bus_give_back(void)
{
	wr(gpio_io(PIN_SDA), taken_io[0] & 2);
	wr(gpio_io(PIN_SCL), taken_io[1] & 2);
	wr(gpio_cfg(PIN_SDA), taken_cfg[0]);
	wr(gpio_cfg(PIN_SCL), taken_cfg[1]);
}

/* The two pins taken from the serial engine for one transaction. False if the bus is not at rest: then nothing is driven. */
static bool
bus_take(void)
{
	taken_cfg[0] = rd(gpio_cfg(PIN_SDA));
	taken_cfg[1] = rd(gpio_cfg(PIN_SCL));
	taken_io[0] = rd(gpio_io(PIN_SDA));
	taken_io[1] = rd(gpio_io(PIN_SCL));
	line(PIN_SDA, true);
	line(PIN_SCL, true);
	half_bit();
	if (!pin_high(PIN_SDA) || !pin_high(PIN_SCL)) {
		bus_give_back();
		return false;
	}
	return true;
}

/* An 8-bit register of a TAS256x (book and page as they stand). False if nobody answers. */
static bool
register_read(uint8_t address, uint8_t reg, uint8_t *value)
{
	bool answered;
	uint64_t limit;

	nanoseconds_to_absolutetime(5 * NSEC_PER_MSEC, &limit);   /* a 3-byte read takes ~0.4 ms at 100 kHz */
	i2c_deadline = mach_absolute_time() + limit;
	i2c_late = false;
	if (!i2c_quiet) {
		crumb("i2c %#x reg %#x: taking gpio%u/%u (cfg %#x/%#x)", address, reg, PIN_SDA, PIN_SCL, rd(gpio_cfg(PIN_SDA)),
		    rd(gpio_cfg(PIN_SCL)));
	}
	if (!bus_take()) {
		say("vayu-audio: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", PIN_SDA,
		    pin_high(PIN_SDA), PIN_SCL, pin_high(PIN_SCL));
		return false;
	}
	i2c_start();
	answered = i2c_write((uint8_t)(address << 1)) && i2c_write(reg);
	if (answered) {
		i2c_start();
		answered = i2c_write((uint8_t)(address << 1 | 1));
	}
	if (answered) {
		*value = i2c_read(false);
	}
	i2c_stop();
	bus_give_back();
	if (!i2c_quiet || i2c_late || !answered) {
		crumb("i2c %#x reg %#x: %s; pins given back (cfg %#x/%#x)", address, reg, i2c_late ? "TIMED OUT (5 ms)" :
		    answered ? "answered" : "not acknowledged", rd(gpio_cfg(PIN_SDA)), rd(gpio_cfg(PIN_SCL)));
	}
	return answered && !i2c_late;
}

/*
 * Consecutive registers of a TAS256x written in one transaction (auto-increment): the way the
 * driver's bulk_write() sets a coefficient (the digital volume, 4 bytes), which the chip takes only
 * whole -- written a byte at a time, it keeps its old value (run 180852: page 2 0x0c read 0x40 again).
 */
static bool
register_write_burst(uint8_t address, uint8_t reg, const uint8_t *values, unsigned count)
{
	bool answered;
	uint64_t limit;

	nanoseconds_to_absolutetime(5 * NSEC_PER_MSEC, &limit);
	i2c_deadline = mach_absolute_time() + limit;
	i2c_late = false;
	if (!bus_take()) {
		say("vayu-audio: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not written\n", PIN_SDA,
		    pin_high(PIN_SDA), PIN_SCL, pin_high(PIN_SCL));
		return false;
	}
	i2c_start();
	answered = i2c_write((uint8_t)(address << 1)) && i2c_write(reg);
	for (unsigned i = 0; answered && i < count; i++) {
		answered = i2c_write(values[i]);
	}
	i2c_stop();
	bus_give_back();
	if (i2c_late || !answered) {
		crumb("i2c %#x reg %#x <- %u bytes: %s", address, reg, count, i2c_late ? "TIMED OUT (5 ms)" : "NOT ACKNOWLEDGED");
	}
	return answered && !i2c_late;
}

/* An 8-bit register of a TAS256x written (book and page as they stand). False if a byte is not acknowledged. */
static bool
register_write(uint8_t address, uint8_t reg, uint8_t value)
{
	bool answered;
	uint64_t limit;

	nanoseconds_to_absolutetime(5 * NSEC_PER_MSEC, &limit);
	i2c_deadline = mach_absolute_time() + limit;
	i2c_late = false;
	if (!bus_take()) {
		say("vayu-audio: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not written\n", PIN_SDA,
		    pin_high(PIN_SDA), PIN_SCL, pin_high(PIN_SCL));
		return false;
	}
	i2c_start();
	answered = i2c_write((uint8_t)(address << 1)) && i2c_write(reg) && i2c_write(value);
	i2c_stop();
	bus_give_back();
	if (i2c_late || !answered) {
		crumb("i2c %#x reg %#x <- %#x: %s; pins given back (cfg %#x/%#x)", address, reg, value, i2c_late ? "TIMED OUT (5 ms)" :
		    "NOT ACKNOWLEDGED", rd(gpio_cfg(PIN_SDA)), rd(gpio_cfg(PIN_SCL)));
	}
	return answered && !i2c_late;
}

/* ---- the amplifiers --------------------------------------------------------------------------------- */

#define TAS_PAGE                0x00            /* book 0, page 0: the page select */
#define TAS_BOOK                0x7f            /* the book select */
#define TAS_CHIPID              0x7d            /* 0x10 or 0x20: TAS2562; 0x00: TAS2564 (tas256x-regmap.c) */

static const struct {
	uint8_t address;
	unsigned sdz;
	const char *what;
} amplifiers[] = {
	{ 0x4c, PIN_SDZ_RIGHT, "TAS2562, bottom speaker" },
	{ 0x4d, PIN_SDZ_LEFT, "TAS2564, earpiece" },
};

static const char *
chip_name(uint8_t id)
{
	switch (id) {
	case 0x10:
	case 0x20: return "TAS2562";
	case 0x00: return "TAS2564";
	}
	return "neither TAS2562 nor TAS2564";
}

static uint32_t sdz_found_cfg[2], sdz_found_io[2];

/* Both chips out of hardware shutdown: SDZ a GPIO output, high (function 0, 2 mA, no pull). */
static void
sdz_raise(void)
{
	for (unsigned i = 0; i < 2; i++) {
		unsigned pin = amplifiers[i].sdz;

		sdz_found_cfg[i] = rd(gpio_cfg(pin));
		sdz_found_io[i] = rd(gpio_io(pin));
		crumb("about to drive gpio%u (SDZ of %#x) high: cfg %#x io %#x -> cfg %#x (pull kept, as gpio_direction_output)",
		    pin, amplifiers[i].address, sdz_found_cfg[i], sdz_found_io[i], sdz_found_cfg[i] | CFG_OUTPUT);
		sdz_driven = true;
		wr(gpio_io(pin), 2);
		crumb("gpio%u io written: reads %#x", pin, rd(gpio_io(pin)));
		wr(gpio_cfg(pin), sdz_found_cfg[i] | CFG_OUTPUT);
		crumb("gpio%u cfg written: cfg %#x io %#x", pin, rd(gpio_cfg(pin)), rd(gpio_io(pin)));
	}
	spin_us(20000);                         /* (tas256x_hw_reset(): 20 ms before the first transfer) */
	crumb("20 ms later: gpio%u io %#x, gpio%u io %#x", PIN_SDZ_RIGHT, rd(gpio_io(PIN_SDZ_RIGHT)), PIN_SDZ_LEFT,
	    rd(gpio_io(PIN_SDZ_LEFT)));
}

/*
 * ... and put back: the configuration as found, the output value low -- whatever was found (run
 * 172738 left both driven high when a panic cut the step short), the chips end in hardware shutdown.
 */
static void
sdz_restore(void)
{
	for (unsigned i = 0; i < 2; i++) {
		unsigned pin = amplifiers[i].sdz;

		wr(gpio_io(pin), 0);
		wr(gpio_cfg(pin), sdz_found_cfg[i]);
		crumb("gpio%u put back: cfg %#x, reads %u", pin, rd(gpio_cfg(pin)), pin_high(pin));
	}
	sdz_driven = false;
}

static void
ask_amplifiers(void)
{
	bool woke = false;

	crumb("amplifiers: SDZ gpio%u cfg %#x io %#x, gpio%u cfg %#x io %#x", PIN_SDZ_RIGHT, rd(gpio_cfg(PIN_SDZ_RIGHT)),
	    rd(gpio_io(PIN_SDZ_RIGHT)), PIN_SDZ_LEFT, rd(gpio_cfg(PIN_SDZ_LEFT)), rd(gpio_io(PIN_SDZ_LEFT)));
	if (want_i2c >= 2 && (!pin_high(PIN_SDZ_LEFT) || !pin_high(PIN_SDZ_RIGHT))) {
		sdz_raise();
		woke = true;
	}
	for (unsigned i = 0; i < sizeof(amplifiers) / sizeof(amplifiers[0]); i++) {
		uint8_t page = 0xff, book = 0xff, id = 0xff;

		if (!pin_high(amplifiers[i].sdz)) {
			say("vayu-audio: 1: %#x (%s): SDZ gpio%u reads low, the chip is in shutdown: not asked\n", amplifiers[i].address,
			    amplifiers[i].what, amplifiers[i].sdz);
			continue;
		}
		if (!register_read(amplifiers[i].address, TAS_PAGE, &page) || !register_read(amplifiers[i].address, TAS_BOOK, &book)) {
			say("vayu-audio: 1: %#x (%s): no answer\n", amplifiers[i].address, amplifiers[i].what);
			continue;
		}
		if (page != 0 || book != 0) {
			say("vayu-audio: 1: %#x (%s): book %#x page %#x, not 0/0: the chip ID is not read (that would need a write)\n",
			    amplifiers[i].address, amplifiers[i].what, book, page);
			continue;
		}
		if (!register_read(amplifiers[i].address, TAS_CHIPID, &id)) {
			say("vayu-audio: 1: %#x (%s): no answer for the chip ID\n", amplifiers[i].address, amplifiers[i].what);
			continue;
		}
		say("vayu-audio: 1: %#x (%s): chip ID %#x: %s\n", amplifiers[i].address, amplifiers[i].what, id, chip_name(id));
	}
	if (woke) {
		sdz_restore();
	}
	crumb("amplifiers: done");
}

/* ---- the audio DSP (sys/vayu_pas.h) --------------------------------------------------------------- */

/*
 * dt: qcom,lpass@17300000 (qcom,pil-tz-generic): pas-id 1, firmware "adsp", smem-id 423,
 * memory-region pil_adsp_region@8be00000 (0x2200000: the image's last segment ends at 0x8e000000
 * exactly), vdd_cx = cx.lvl; qcom,smp2p-adsp: smem <443 429>, remote-pid 2, qcom,ipc <apcs 0 10>.
 * cx.lvl is the only rail it names, and the application processors' one vote for it is what
 * UEFI, the display and UFS stand on: it is not touched unless vayu_audio_cx=1 asks, and then only
 * raised to 384 (Linux's proxy vote: the cx domain at its top) and never voted down again.
 */
static struct vayu_rproc adsp = {
	.name = "adsp", .firmware = "adsp", .pas_id = 1, .memory = 0x8be00000, .memory_size = 0x2200000,
	.smem_host = 2, .smp2p_theirs = 443, .smp2p_ours = 429, .crash_item = 423, .apcs_smp2p = 10,
	.rails = { NULL, NULL }, .rail_level = 384, .rails_shared = true,
};

/*
 * dt: qcom,glink/adsp: remote-pid 2, mboxes <apcs-hmss-global 8>, interrupt SPI 156 (not listened
 * to: the edge's thread looks every millisecond); qcom,adsp_qrtr "IPCRTR" intents <0x800 5 0x2000
 * 3 0x4400 2>; qcom,apr_tal_rpmsg "apr_audio_svc" intents <0x200 20>.
 */
enum { CHANNEL_QRTR, CHANNEL_APR };
static struct vayu_qrtr qrtr;
static void apr_input(void *context, const uint8_t *data, uint32_t length);
static struct vayu_glink glink = {
	.rp = &adsp, .apcs_glink = 8, .fifo_size = 16384, .channels = 2,
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } },
	                           .input = vayu_qrtr_input, .context = &qrtr },
		[CHANNEL_APR] = { .name = "apr_audio_svc", .intents = { { 0x200, 20 }, { 0, 0 }, { 0, 0 } }, .input = apr_input },
	},
};
static struct vayu_qrtr qrtr = { .glink = &glink, .channel = &glink.channel[CHANNEL_QRTR] };

/* ---- APR: the audio services' protocol on apr_audio_svc (hakios.adsp.c, step 11) ---------------------------- */

/*
 * A packet is a header of five words (kind and header length, the packet's length; from and to: a
 * service, a domain -- we are 5, the DSP 4 -- and a port each; a token the answer carries back; an
 * opcode) and what the opcode takes (Linux: drivers/soc/qcom/apr.c; Android's q6core.c). The DSP's
 * core service (3) answers whether the audio services are up and which it has. The header itself is
 * struct vayu_apr_header of vayu_voice.h: the voice packets (MVM/CVS/CVP) are built there and tested
 * on the host, and this transport sends them byte for byte.
 */
#define APR_DOMAIN_ADSP                 4
#define APR_DOMAIN_APPS                 5
#define APR_SVC_ADSP_CORE               3
#define APR_MSG_TYPE_SEQ_CMD            2
#define APR_HDR_FIELD(type, bytes)      ((uint16_t)((type) << 8 | ((bytes) / 4) << 4))
#define AVCS_GET_VERSIONS               0x00012905u
#define AVCS_CMD_ADSP_EVENT_GET_STATE   0x0001290cu
#define AVCS_CMDRSP_ADSP_EVENT_GET_STATE 0x0001290du

static struct {
	uint16_t from_port;             /* the answer's source port: a new session's handle */
	uint32_t opcode, token, length;
	uint32_t words[64];
	volatile bool there;
} apr_answer;
static uint32_t apr_in, apr_out, apr_next_token = 1, apr_waited_for;
static void sound_events(uint8_t service, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length);
static int voice_say(const char *format, ...) __printflike(1, 2);

static void
apr_input(void *context __unused, const uint8_t *data, uint32_t length)
{
	struct vayu_apr_header header;
	uint32_t header_length, payload;

	if (length < sizeof(header)) {
		say("vayu-audio: apr: %u bytes, no APR packet\n", length);
		return;
	}
	memcpy(&header, data, sizeof(header));
	header_length = ((header.field >> 4) & 0xf) * 4;
	if (header_length < sizeof(header) || header_length > length) {
		say("vayu-audio: apr: a header of %u bytes in a packet of %u: dropped\n", header_length, length);
		return;
	}
	/*
	 * The packet's own size is the DSP's word: below the header it would make the payload wrap to about 4 GB, and the copy
	 * below would then read from beyond this packet. Such a packet is dropped. (the check of upstream 5429d38)
	 */
	if ((header.size < length ? header.size : length) < header_length) {
		say("vayu-audio: apr: a packet of %u bytes with a header of %u: dropped\n", header.size < length ? header.size : length,
		    header_length);
		return;
	}
	payload = (header.size < length ? header.size : length) - header_length;
	apr_in++;
	if (apr_in <= 40) {
		uint32_t w[4] = { 0, 0, 0, 0 };

		memcpy(w, data + header_length, payload < sizeof(w) ? payload : sizeof(w));
		say("vayu-audio: apr: < service %u of domain %u (port %u) to %u of %u (port %u): opcode %#x, token %u, %u bytes: %#x %#x "
		    "%#x %#x\n", header.from_service, header.from_domain, header.from_port, header.to_service, header.to_domain,
		    header.to_port, header.opcode, header.token, payload, w[0], w[1], w[2], w[3]);
	}
	if (apr_waited_for == 0 || header.token != apr_waited_for) {
		uint32_t words[16];

		bzero(words, sizeof(words));
		memcpy(words, data + header_length, payload < sizeof(words) ? payload : sizeof(words));
		sound_events(header.from_service, header.opcode, header.token, words, payload);
		return;
	}
	bzero(apr_answer.words, sizeof(apr_answer.words));
	memcpy(apr_answer.words, data + header_length, payload < sizeof(apr_answer.words) ? payload : sizeof(apr_answer.words));
	apr_answer.from_port = header.from_port;
	apr_answer.length = payload;
	apr_answer.opcode = header.opcode;
	apr_answer.token = header.token;
	apr_answer.there = true;
}

/* A packet already built (header and all) and its answer waited for (ms): true if answered (in apr_answer). */
static bool
apr_ask_raw(const uint8_t *packet, uint32_t length, uint32_t token, uint32_t ms)
{
	bool answered = false;
	int error;

	if (!glink.channel[CHANNEL_APR].open) {
		return false;
	}
	apr_answer.there = false;
	apr_waited_for = token;
	error = vayu_glink_send(&glink, &glink.channel[CHANNEL_APR], packet, length);
	if (error != 0) {
		say("vayu-audio: apr: > opcode %#x to service %u: NOT SENT (%d)\n",
		    ((const struct vayu_apr_header *)packet)->opcode, ((const struct vayu_apr_header *)packet)->to_service,
		    error);
	} else {
		apr_out++;
		for (uint32_t waited = 0; waited < ms && !answered; waited++) {
			answered = apr_answer.there && apr_answer.token == token;
			if (!answered) {
				delay_for_interval(1, NSEC_PER_MSEC);
			}
		}
	}
	apr_waited_for = 0;
	return answered;
}

/*
 * A command to one of the DSP's services and its answer waited for (ms): true if answered (in
 * apr_answer). One at a time. from_port is what the DSP sees as the packet's source (a session index
 * of ours; the voice services want 0..7 there), to_port the destination (0 for a create, the
 * session's handle afterwards).
 */
static bool
apr_ask_ports(uint8_t service, uint16_t from_port, uint16_t to_port, uint32_t opcode, const void *payload,
    uint32_t length, uint32_t ms)
{
	uint8_t packet[sizeof(struct vayu_apr_header) + 256];
	struct vayu_apr_header *header = (struct vayu_apr_header *)packet;

	if (length > sizeof(packet) - sizeof(*header)) {
		return false;
	}
	bzero(packet, sizeof(packet));
	vapr_header(header, service, from_port, to_port, apr_next_token++, opcode, (uint32_t)sizeof(*header) + length);
	if (length != 0) {
		memcpy(packet + sizeof(*header), payload, length);
	}
	return apr_ask_raw(packet, (uint32_t)sizeof(*header) + length, header->token, ms);
}

/* The same with one port for both ends (AFE, ASM, ADM). */
static bool
apr_ask(uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length, uint32_t ms)
{
	return apr_ask_ports(service, port, port, opcode, payload, length, ms);
}

/* A command not waited for (a write): what comes back goes to sound_events(). */
static bool
apr_post(uint8_t service, uint16_t port, uint32_t token, uint32_t opcode, const void *payload, uint32_t length)
{
	uint8_t packet[sizeof(struct vayu_apr_header) + 64];
	struct vayu_apr_header *header = (struct vayu_apr_header *)packet;

	if (length > sizeof(packet) - sizeof(*header) || !glink.channel[CHANNEL_APR].open) {
		return false;
	}
	bzero(packet, sizeof(packet));
	vapr_header(header, service, port, port, token, opcode, (uint32_t)sizeof(*header) + length);
	memcpy(packet + sizeof(*header), payload, length);
	if (vayu_glink_send(&glink, &glink.channel[CHANNEL_APR], packet, (uint32_t)sizeof(*header) + length) != 0) {
		return false;
	}
	apr_out++;
	return true;
}

/* ---- step 4: sound on the bottom speaker (hakios.sound.c's way, vayu's numbers) ---------------------- */

/*
 * What the audio services are told so that the bottom speaker plays, as Android's do it
 * (techpack/audio asoc/sm8150.c, msm-dai-q6-v2.c, dsp/q6afe.c, q6adm.c, q6asm.c; Linux's
 * sound/soc/qcom/qdsp6/): the quaternary MI2S port (AFE 0x1006) with its bit clock
 * (QUAD_MI2S_IBIT 0x106, 48000 x 16 x 2 = 1.536 MHz, couple-no), SD0, stereo, 16 bits, word select
 * ours, 48 kHz; a device path to it (ADM, no processing); a stream (ASM, 16-bit PCM, no
 * processing) routed to the path, its samples in memory of ours that the DSP reads through the
 * application processors' SMMU as stream 0x1b21 (dt: qcom,msm-audio-ion iommus <&apps_smmu 0x1b21
 * 0>, qcom,smmu-sid-mask 0xf: the stream's low bits, 1, in bits 32-35 of every address it is given).
 * The pins (137 bit clock, 138 word select, 139 data out, 140 data in) are switched to qua_mi2s by
 * the loader (vayu_audio_mi2s=1). With vayu_audio=4:
 *
 *   vayu_sound=1  the port only: clock on, I2S set, started; whether 137/138 toggle is looked at
 *                 (reads); the apps SMMU's matching for 0x1b21 read (no write); held, then stopped
 *   vayu_sound=2  ... and the stream: the SMMU given a context of ours for 0x1b21 (put back after),
 *                 ADM and ASM opened, 1 kHz at -30 dBFS written for vayu_audio_secs (at most 3);
 *                 the DSP's "write done" events say whether it takes 48 kHz. The amplifiers stay off.
 *   vayu_sound=3  ... and the bottom speaker's amplifier (TAS2562 at 0x4c; the earpiece's stays in
 *                 hardware shutdown, unless vayu_audio_ear=1): needs vayu_audio_xnu_tlmm=1 (this port's narrow exception for
 *                 98/99 and 89/92). Set up as Android's driver sets it (tas256x.c: software reset;
 *                 I/V sense off; misc 0xcf; I2S at 48 kHz, 16-bit slots, falling edge, offset 1;
 *                 the right channel; clock config 0x0c; halt timer 838 ms; interrupts masked; and the
 *                 vendor's power-up writes: DC blocker off, limiter off, brown-out protection on, TX
 *                 configuration 0x11, ICN; comparator hysteresis and I/V sense on at power-up), its
 *                 digital volume (book 0 page 2 0x0c-0x0f, Q2.30 big-endian, written in one burst as the
 *                 driver's bulk_write: the chip ignores single bytes; 2 dB steps) at vayu_audio_dvc (default
 *                 52 = 0x2013739e = -6 dB, which is also the cap; vayu_audio_dvc_max=N raises the cap up to
 *                 55 = 0x40000000 = 0 dB, the vendor's level), powered up only once the DSP takes the tone, its faults (over-temperature,
 *                 over-current, clock error, brownout, UVLO, OVLO: 0x24 bits 0-2, 0x25 bits 1-3) read
 *                 every 100 ms, any of them -> shut down at once. vayu_amp_vendor=0 makes none of the
 *                 vendor's extra writes: the sequence is as it was before them.
 *                 Then shutdown, SDZ low. Android's speaker protection (TI's algorithm in the DSP)
 *                 is not there: the levels stay far under anything that needs it.
 *                 vayu_audio_ear=1 drives the earpiece's TAS2564 at 0x4d (SDZ 89) with it and at the
 *                 same moments: left channel, receiver mode, 16 dBV and vayu_audio_ear_dvc (default 46 = -18 dB, at most 52).
 *   vayu_sound=4  the port and the stream kept running for vayu_sound_secs (default 40, at most 86400) with
 *                 what iOS writes to /dev/hakios-audio (feed(), below); the amplifiers are not touched
 *   vayu_sound=5  ... and the guard and the watcher (watch(), below): the bottom speaker's amplifier on while
 *                 there is sound; driven only with vayu_audio_amp=1 vayu_audio_xnu_tlmm=1, else only said
 *
 *   vayu_sound_pre=N vayu_sound_pre2=M  short steps (1-3, 6) before the main one; then the jack is given back,
 *                 so e.g. vayu_sound=5 vayu_sound_pre=2 vayu_sound_pre2=6 = headphone tone, recording, then the speaker feeder
 *   vayu_sound_then=N  a second step in the same boot after vayu_sound's (1-3 or 6), e.g. vayu_sound=2
 *                 vayu_sound_then=6: the headphone tone, then the microphones
 *   vayu_sound=6  the handset microphones, nothing played: the AFE's SLIMbus port 0x4001 (the codec's TX7 and TX8,
 *                 channels 135/136), a 3 s capture (vayu_mic_secs=N, 1..30) through ASM session 2 and an ADM live
 *                 recording path, the level (peak and integer RMS) of each channel every second. Needs vayu_jack=2
 *                 (the codec); the speaker amplifiers are never touched.
 *   vayu_sound_diag=1  with sound: the feeder's own numbers (the ring's fill at each refill, the periods the
 *                 ring could not fill and the zeros written for them, the frames the sink dropped, the longest
 *                 pass of the feeder and of watch(), which carries the amplifier's I2C); what is played does not
 *                 change, the existing lines do not either (tester, 2026-10-26: the speaker crackles)
 *   vayu_audio_fade=0  with vayu_sound=5: the watcher's digital volume in one write of each chip instead of the
 *                 2 dB steps (each step is three I2C transactions and 1 ms: a fade from -110 dB to index 52
 *                 holds the feeder ~130 ms, most of the DSP's 8 x 20 ms queue); default 1, the steps
 *   vayu_sound_quiet_ms=N  with vayu_sound=5: how long iOS writes silence before the amplifier is faded out and
 *                 shut down (default 3000; 0: never while the feeder runs)
 *   vayu_sound_keep=1  with vayu_sound=4|5: no vayu_sound_secs: the sound step on demand for as long as the kernel
 *                 runs -- up when iOS plays, down after vayu_sound_idle_ms (default 10000) without sound, out of the
 *                 call's way (vayu_call_audio=1); the DVC held to -6 dB at the most (sound_on_demand(), below)
 *
 *   vayu_mic=1    the microphone for iOS: /dev/hakios-mic, the node the audio plug-in (userland/src/audio_plugin.c,
 *                 its device "Codec") opens while its input runs. Needs vayu_jack>=2 and vayu_audio>=3 (the codec
 *                 and the DSP), and it implies vayu_audio_keep=1: the DSP and the codec are not shut down at the
 *                 end of the steps. The path is the one vayu_sound=6 uses -- AFE port 0x4001 (SLIMbus TX, the
 *                 codec's TX7/TX8 on channels 135/136), ASM session 2, an ADM live-recording path -- but it is
 *                 brought up only while iOS has the node open, and its samples go into a ring that
 *                 /dev/hakios-mic gives to the plug-in: 16-bit signed, one channel, 48 kHz (TX7/AMIC3, the
 *                 capture's channel 0), which is exactly what the plug-in declares to CoreAudio. It coexists with
 *                 the playback feeder (vayu_sound=5): the capture has its own 32 KB buffer, mapped in a second
 *                 region of the same SMMU context (stream 0x1b21), while the playback keeps the first. Every DSP
 *                 command of the capture is logged as "vayu-audio: mic: ..."; one level line every 10 s while the
 *                 node is open.
 *   vayu_audio2=1 (with vayu_audio=4 vayu_sound=5 vayu_sound_keep=1 and vayu_jack>=2; its input is the same
 *                 capture, made without the plug-in's node) iOS's own audio device: the IOKit class IOAudio2Device
 *                 (iokit/Kernel/vayu.audio2.cpp, its contract in sys/vayu_audio2.h) is published once the keep mode
 *                 below is up, and what CoreAudio writes into its
 *                 output ring arrives here through vayu_audio2_play() -- the same ring and the same on-demand session
 *                 as /dev/hakios-audio, so the guard, the amplifiers and the jack's route are the ones this file
 *                 already drives -- while vayu_audio2_record() gives it what the microphones hear and its volume
 *                 controls set the level the watcher would otherwise read from the plug-in's ioctl. Nothing of it
 *                 exists without vayu_audio2=1, and the plug-in is not used in the same run: one ring, one reader and
 *                 one writer (sys/vayu_audio2.h).
 *   vayu_audio_selftest=1 (with vayu_audio=4 and vayu_audio27=1) one short check of the three paths a run depends on,
 *                 run once, before the sound step and the keep mode: 1 s of the same 1 kHz tone at -30 dBFS through
 *                 the DSP with the amplifiers off (the periods it gives back, its write errors, its underflows -- the
 *                 ASM session's own counters), the capture asked for the way a reader asks for it (the ASM reads, their
 *                 errors, the frames the ring received), the TAS2562's chip ID over the I2C when
 *                 vayu_audio_xnu_tlmm=1 has already powered it, and the codec's MBHC state. Each of the four says
 *                 PASS, FAIL or SKIP and why; one line then names the run's answer (audio_selftest(), below). It powers
 *                 nothing, writes no register, and without the argument none of it runs.
 */

static LCK_GRP_DECLARE(vayu_audio_lock_group, "vayu-audio");
static LCK_MTX_DECLARE(apr_lock, &vayu_audio_lock_group);       /* one APR command and its answer at a time */
static LCK_MTX_DECLARE(mic_lock, &vayu_audio_lock_group);       /* the capture path's state, for the node and quiesce */

/*
 * R18: a command that got no answer at all (apr_ask timed out) says the DSP is gone, and a teardown that
 * follows must not spend its 1000 ms per command on it: a path taken down after the DSP has stopped
 * answering is four commands (stream close, device path close, port stop, unmap) = four seconds of a
 * kernel thread asleep on a mutex that will never be answered. Set where apr_ask fails, cleared by any
 * answer; mic_off() uses it to skip the DSP's part and says so once.
 */
static bool mic_dsp_gone;

#define APR_SVC_AFE             4
#define APR_SVC_ASM             7
#define APR_SVC_ADM             8
#define APR_BASIC_RSP_RESULT    0x000110e8u

static const char *
dsp_error(uint32_t status)
{
	static const char *const names[] = { "ok", "failed", "bad parameter", "unsupported", "version", "unexpected", "panic",
		                             "no resource", "bad handle", "already", "not ready", "pending", "busy", "aborted",
		                             "preempted", "continue", "immediate", "not implemented", "need more", "no memory",
		                             "not there" };

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "an error this does not know";
}

/* One command and its answer: true if the basic answer has status 0, or the answer is `wanted' (its first two words
 * copied out to word0/word1 before another command can overwrite apr_answer). */
static bool
command_words(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t wanted, uint32_t *word0, uint32_t *word1)
{
	bool ok;

	if (word0 != NULL) {
		*word0 = 0;
	}
	if (word1 != NULL) {
		*word1 = 0;
	}
	/*
	 * apr_answer and apr_waited_for are one per kernel: the playback feeder's thread and the microphone's feed
	 * (its own thread, while iOS records) both send commands. One at a time, and the words a caller needs are
	 * copied out before the lock goes: another command must not overwrite them between this function's return
	 * and the caller's read.
	 */
	lck_mtx_lock(&apr_lock);
	if (!apr_ask(service, port, opcode, payload, length, 1000)) {
		say("vayu-audio: %u: %s (opcode %#x to service %u, port %#x): NO ANSWER\n", command_step, what, opcode, service, port);
		mic_dsp_gone = true;
		lck_mtx_unlock(&apr_lock);
		return false;
	}
	mic_dsp_gone = false;
	if (apr_answer.opcode == APR_BASIC_RSP_RESULT && apr_answer.words[0] == opcode) {
		if (apr_answer.words[1] != 0 || !feed_quiet) {
			say("vayu-audio: %u: %s: %s%s\n", command_step, what, apr_answer.words[1] == 0 ? "done" : "REFUSED: ",
			    apr_answer.words[1] == 0 ? "" : dsp_error(apr_answer.words[1]));
		}
		ok = apr_answer.words[1] == 0 && wanted == 0;
		lck_mtx_unlock(&apr_lock);
		return ok;
	}
	if (wanted != 0 && apr_answer.opcode == wanted) {
		if (word0 != NULL) {
			*word0 = apr_answer.words[0];
		}
		if (word1 != NULL) {
			*word1 = apr_answer.words[1];
		}
		lck_mtx_unlock(&apr_lock);
		return true;
	}
	say("vayu-audio: %u: %s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", command_step, what,
	    apr_answer.opcode, apr_answer.length, apr_answer.words[0], apr_answer.words[1]);
	lck_mtx_unlock(&apr_lock);
	return false;
}

static bool
command(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length, uint32_t wanted)
{
	return command_words(what, service, port, opcode, payload, length, wanted, NULL, NULL);
}

/* A command of the microphone's iOS path: the same, but every line says "vayu-audio: mic: ...". */
static bool
mic_command_words(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t wanted, uint32_t *word0, uint32_t *word1)
{
	bool ok;

	if (word0 != NULL) {
		*word0 = 0;
	}
	if (word1 != NULL) {
		*word1 = 0;
	}
	lck_mtx_lock(&apr_lock);
	if (!apr_ask(service, port, opcode, payload, length, 1000)) {
		say("vayu-audio: mic: %s (opcode %#x to service %u, port %#x): NO ANSWER\n", what, opcode, service, port);
		mic_dsp_gone = true;
		lck_mtx_unlock(&apr_lock);
		return false;
	}
	mic_dsp_gone = false;
	if (apr_answer.opcode == APR_BASIC_RSP_RESULT && apr_answer.words[0] == opcode) {
		say("vayu-audio: mic: %s (opcode %#x, service %u, port %#x): %s%s\n", what, opcode, service, port,
		    apr_answer.words[1] == 0 ? "done" : "REFUSED: ", apr_answer.words[1] == 0 ? "" : dsp_error(apr_answer.words[1]));
		ok = apr_answer.words[1] == 0 && wanted == 0;
		lck_mtx_unlock(&apr_lock);
		return ok;
	}
	if (wanted != 0 && apr_answer.opcode == wanted) {
		if (word0 != NULL) {
			*word0 = apr_answer.words[0];
		}
		if (word1 != NULL) {
			*word1 = apr_answer.words[1];
		}
		lck_mtx_unlock(&apr_lock);
		return true;
	}
	say("vayu-audio: mic: %s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", what, apr_answer.opcode,
	    apr_answer.length, apr_answer.words[0], apr_answer.words[1]);
	lck_mtx_unlock(&apr_lock);
	return false;
}

static bool
mic_command(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t wanted)
{
	return mic_command_words(what, service, port, opcode, payload, length, wanted, NULL, NULL);
}

/* ---- AFE: the quaternary MI2S port ---- */

#define AFE_PORT_CMD_DEVICE_START               0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP                0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2               0x000100efu
#define AFE_SVC_CMD_SET_PARAM                   0x000100f3u
#define AFE_MODULE_AUDIO_DEV_INTERFACE          0x0001020cu
#define AFE_PARAM_ID_I2S_CONFIG                 0x0001020du
#define AFE_PARAM_ID_SLIMBUS_CONFIG             0x00010212u     /* q6afe.c:42 */
#define AFE_MODULE_CDC_DEV_CFG                  0x00010234u     /* HYPOTHESIS: wcd934x.c:9905-9925, q6afe.c:2809-2830 */
#define AFE_PARAM_ID_CDC_SLIMBUS_SLAVE_CFG      0x00010235u     /* HYPOTHESIS: wcd934x.c:9905-9925, q6afe.c:2809-2830 */
#define AFE_MODULE_CLOCK_SET                    0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                  0x00010290u
#define PORT                    0x1006          /* AFE_PORT_ID_QUATERNARY_MI2S_RX */
#define CLOCK_QUAD_MI2S_IBIT    0x106
#define CLOCK_COUPLE_NO         1
#define RATE                    48000
#define BIT_CLOCK               (RATE * 16 * 2)

static uint16_t port_id = PORT;

struct afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

struct afe_clock_set {
	uint32_t version, id, hz;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));

struct afe_i2s {
	uint32_t version;
	uint16_t bits, lines, stereo, ws_source;
	uint32_t rate;
	uint16_t data_format, reserved;
} __attribute__((packed));

struct afe_slimbus {
	uint32_t minor;
	uint16_t dev_id, bit_width, data_format, num_channels;
	uint8_t shared_ch[8];
	uint32_t sample_rate;
} __attribute__((packed));                       /* q6afe.c:419-446; msm-dai-q6-v2.c:2236-2291, 2557-2590 */

struct afe_slave_cfg {
	uint32_t minor_version, enum_addr_lsw, enum_addr_msw;
	uint16_t tx_port_offset, rx_port_offset;
} __attribute__((packed));                       /* HYPOTHESIS: wcd934x.c:9905-9925, q6afe.c:2809-2830 */

/* A parameter of the AFE as a whole (its clocks): in the packet. */
static bool
afe_service_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	uint32_t *head = (uint32_t *)packet;
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	head[0] = (uint32_t)sizeof(*p) + size;          /* payload size; address 0 and handle 0: in band */
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_SVC_CMD_SET_PARAM, packet, 16 + (uint32_t)sizeof(*p) + size, 0);
}

static bool
afe_port_param(const char *what, uint16_t port, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = port;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, packet, 16 + (uint32_t)sizeof(*p) + size, 0);
}

/* The same, for the microphone's iOS path: logged as "vayu-audio: mic: ...". */
static bool
mic_afe_port_param(const char *what, uint16_t port, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = port;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return mic_command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, packet, 16 + (uint32_t)sizeof(*p) + size, 0);
}

/*
 * The capture path is shared by the boot test (vayu_sound=6, whose lines carry step 6) and by iOS's feed
 * (vayu_mic=1, whose lines all say "mic"). The flag is only ever set on the microphone's own thread.
 */
static bool mic_ios_mode;

static const char *
mic_tag(void)
{
	return mic_ios_mode ? "mic" : "6";
}

/* A line of the capture's path: "vayu-audio: mic: ..." for iOS's feed, "vayu-audio: 6: ..." for the boot test. */
static int
mic_say(const char *format, ...) __printflike(1, 2);

static int
mic_say(const char *format, ...)
{
	char line[280];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	return say("vayu-audio: %s: %s", mic_tag(), line);
}

static bool
mic_step_command(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t wanted)
{
	return mic_ios_mode ? mic_command(what, service, port, opcode, payload, length, wanted) :
	    command(what, service, port, opcode, payload, length, wanted);
}

/* The same, with the answer's first two words copied out before another command can overwrite them. */
static bool
mic_step_command_words(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload,
    uint32_t length, uint32_t wanted, uint32_t *word0, uint32_t *word1)
{
	return mic_ios_mode ? mic_command_words(what, service, port, opcode, payload, length, wanted, word0, word1) :
	    command_words(what, service, port, opcode, payload, length, wanted, word0, word1);
}

static bool
mic_step_afe_port_param(const char *what, uint16_t port, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	return mic_ios_mode ? mic_afe_port_param(what, port, module, param, data, size) :
	    afe_port_param(what, port, module, param, data, size);
}

#define JACK_AFE_PORT           0x400C          /* AFE_PORT_ID_SLIMBUS_MULTI_CHAN_6_RX (q6afe.c:113-114); HAL's SLIMBUS_6_RX */
#define JACK_GAIN_MAX           (6 * 8)         /* vayu_jack_gain: at most 6 dB before the guard while on the jack */

static bool clock_on;                           /* the quaternary MI2S bit clock is on */
static bool jack_port_on;                       /* the port 0x400c is started (the jack's path is up) */
static bool mi2s_port_on;                       /* the port 0x1006 is started */
static bool audio_route_jack;                   /* the stream is routed to 0x400c: the watcher leaves the speaker amplifier alone */
static uint32_t route_switches;                 /* route_switch() calls that took */
static uint32_t jack_gain;                      /* vayu_jack_gain, 1/8 dB, 0..JACK_GAIN_MAX: the guard's gain on the jack */
static uint32_t speaker_gain = HAKIOS_GUARD_MAX_GAIN;  /* vayu_sound_gain, 1/8 dB: the guard's gain for the speaker */

/*
 * vayu_bt_sco=1 (bsd/dev/vayu_bt.c, sys/vayu_bt_audio.h): the headset's call is the third route of the
 * playback stream -- the AFE's SLIMbus port 0x400e, channel 157, mono 16-bit at the link's own rate -- and
 * the capture's wire moves to 0x400f, channel 161. The numbers and their provenance are at the route's own
 * section below ("vayu_bt_sco"); these are the state and the format the stream must run at while it lasts.
 */
static bool audio_route_bt;                     /* the playback feed 0x400e: the headset's call */
static bool bt_sco_port_on;                     /* the port 0x400e is started */
static bool bt_sco_given_up;                    /* a bring-up failed: one attempt per link, not ten a second */
static uint32_t bt_sco_rate;                    /* the rate the link asked for, 0 while no call */
static uint64_t last_bt_look;                   /* the 100 ms between two looks at the link's state */
static uint32_t audio_rate = RATE;              /* the stream's and its AFE port's rate */
static uint32_t audio_channels = 2;             /* its channels: 2 on the speaker and the jack, 1 on a call */
#define PERIOD_FRAMES           960             /* 20 ms */
#define PERIOD_BYTES            (PERIOD_FRAMES * 4)
static uint32_t audio_period_bytes = PERIOD_BYTES;      /* one 20 ms period of that format */
static uint32_t audio_period_frames = PERIOD_FRAMES;

static bool bt_sco_port_stop(void);             /* (the "vayu_bt_sco" section below: 0x400e's own stop) */

static bool
afe_clock(bool on)
{
	struct afe_clock_set clock = { 1, CLOCK_QUAD_MI2S_IBIT, BIT_CLOCK, CLOCK_COUPLE_NO, 0, on };

	return afe_service_param(on ? "the quaternary MI2S bit clock (0x106) at 1.536 MHz, on" : "the MI2S bit clock, off",
	           AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
}

/* The jack's port: the SLIMbus configuration, started, then the codec's path up. */
static bool
afe_port_start_slimbus_rx(void)
{
	struct afe_slimbus slim = { .minor = 1, .dev_id = 0 /* AFE_SLIMBUS_DEVICE_1 */, .bit_width = 16,
		               .data_format = 0, .num_channels = 2, .shared_ch = { 146, 147 }, .sample_rate = RATE };
	uint16_t start[2] = { JACK_AFE_PORT, 0 };
	uint32_t slave = 0;
	uint32_t order = 0;

	if (jack_port_on) {                     /* (a stop that failed left it running; only the path is down) */
		return vayu_jack_path_on();
	}
	crumb("4: the port 0x400c: SLIMbus configuration, start (AFE)");
	PE_parse_boot_argn("vayu_jack_afe_slave", &slave, sizeof(slave));
	PE_parse_boot_argn("vayu_jack_order", &order, sizeof(order));
	/*
	 * vayu_jack_order=1 (task H, a test): the codec's path first, the data source after it. On Android the DAPM
	 * power-up -- and the vendor's wcd9xxx_cfg_slim_sch_rx() inside it, which connects and activates the SLIM
	 * channels -- completes before the PCM trigger starts the AFE port, so data never enters a port whose RX path
	 * is not clocked yet. Here the port is started first (combo3k log: 0x400c at 285.222, the codec's path
	 * 285.226-285.499) and the port FIFOs overflow in that window. If that latched the overflow, this order fixes it.
	 */
	if (order != 0 && !vayu_jack_path_on()) {
		say("vayu-audio: 4: vayu_jack_order=1: the codec's path did not come up; the port 0x400c is not started\n");
		return false;
	}
	if (slave != 0) {
		struct afe_slave_cfg cfg = { 1, 0x02500100, 0x00000217, 0, 16 };

		/* (the ids are HYPOTHESIS: wcd934x.c:9905-9925, q6afe.c:2809-2830) */
		if (!afe_service_param("the codec's SLIMbus slave configuration (HYPOTHESIS)", AFE_MODULE_CDC_DEV_CFG,
		    AFE_PARAM_ID_CDC_SLIMBUS_SLAVE_CFG, &cfg, sizeof(cfg))) {
			return false;
		}
	}
	if (!afe_port_param("the port 0x400c: SLIMbus, 2 channels 146/147, 16 bits, 48 kHz", JACK_AFE_PORT,
	    AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_SLIMBUS_CONFIG, &slim, sizeof(slim))) {
		if (order != 0) {
			vayu_jack_path_off();
		}
		return false;
	}
	if (!command("the port 0x400c, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0)) {
		if (order != 0) {
			vayu_jack_path_off();
		}
		return false;
	}
	jack_port_on = true;
	if (order == 0 && !vayu_jack_path_on()) {
		command("the port 0x400c, stopped (the jack's path did not come up)", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP,
		    start, sizeof(start), 0);
		jack_port_on = false;
		return false;
	}
	return true;
}

/* The speaker's port: the bit clock, the I2S configuration, started. */
static bool
afe_port_start_mi2s(void)
{
	struct afe_i2s i2s = { .version = 1, .bits = 16, .lines = 1 /* SD0 */, .stereo = 1, .ws_source = 1 /* ours */,
		               .rate = RATE, .data_format = 0 };
	uint16_t start[2] = { PORT, 0 };

	if (mi2s_port_on) {                     /* (a stop that failed left it running) */
		if (!clock_on) {
			clock_on = afe_clock(true);
		}
		return clock_on;
	}
	crumb("4: the port: bit clock, I2S configuration, start (AFE)");
	clock_on = afe_clock(true);
	if (!clock_on || !afe_port_param("the port 0x1006: I2S, SD0, stereo, 16 bits, 48 kHz, word select ours", PORT,
	    AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_I2S_CONFIG, &i2s, sizeof(i2s))) {
		return false;
	}
	mi2s_port_on = command("the port 0x1006, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0);
	return mi2s_port_on;
}

/* One port down: the jack's path first, then its port; the speaker's port, then its bit clock. */
static bool
afe_port_stop(uint16_t port)
{
	uint16_t stop[2] = { port, 0 };
	bool ok = true;

	if (port == JACK_AFE_PORT) {
		if (!jack_port_on) {
			return true;
		}
		vayu_jack_path_off();
		ok = command("the port 0x400c, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0);
		if (ok) {
			jack_port_on = false;
		}
		return ok;
	}
	if (mi2s_port_on) {
		ok = command("the port 0x1006, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0);
		if (ok) {
			mi2s_port_on = false;
		}
	}
	if (clock_on) {
		ok = afe_clock(false) && ok;
		clock_on = false;
	}
	return ok;
}

static bool
afe_on(void)
{
	/* vayu_jack=3: the jack only when the MBHC sees a plug (1 headphones, or 2 a headset with vayu_jack_mic=1);
	 * vayu_jack=2 always uses it. */
	if (vayu_jack_ready() && (vayu_jack_plugged() || !vayu_jack_keep())) {
		vayu_jack_set_route(1);         /* vayu_jack=3: only when headphones are plugged at stream start */
		port_id = JACK_AFE_PORT;
		audio_route_jack = true;
		return afe_port_start_slimbus_rx();
	}

	vayu_jack_set_route(0);                 /* the MI2S path: the speaker amplifier */
	port_id = PORT;
	audio_route_jack = false;
	return afe_port_start_mi2s();
}

static void
afe_off(void)
{
	afe_port_stop(JACK_AFE_PORT);
	afe_port_stop(PORT);
	bt_sco_port_stop();                     /* (vayu_bt_sco: the headset's own port, down with the rest) */
	port_id = PORT;
	audio_route_jack = false;
	audio_route_bt = false;
	bt_sco_rate = 0;
	audio_rate = RATE;
	audio_channels = 2;
	audio_period_frames = PERIOD_FRAMES;
	audio_period_bytes = PERIOD_BYTES;
}

/* Whether the bit clock and the word select move at the pins (reads only; the reads are slower than the clock). */
static void
pin_activity(void)
{
	static const unsigned watched[2] = { 137, 138 };

	for (unsigned i = 0; i < 2; i++) {
		uint32_t changes = 0, ones = 0, last = rd(gpio_io(watched[i])) & 1;

		for (unsigned n = 0; n < 20000; n++) {
			uint32_t now = rd(gpio_io(watched[i])) & 1;

			changes += now != last;
			ones += now;
			last = now;
		}
		say("vayu-audio: 4: gpio%u (%s; cfg %#x, function %u): %u changes and %u ones in 20000 reads%s\n", watched[i],
		    i == 0 ? "bit clock" : "word select", rd(gpio_cfg(watched[i])), (rd(gpio_cfg(watched[i])) >> 2) & 15, changes,
		    ones, changes ? ": IT MOVES" : ": still");
	}
}

/* ---- the DSP's view of our memory: stream 0x1b21 of the apps SMMU (hakios.sound.c) ---- */

static vm_offset_t smmu_base, smmu_second, smmu_context;
#define SMMU_PHYS               0x15000000UL    /* dt: apps-smmu@15000000 */
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))       /* bit 31 valid, [30:16] mask, [14:0] stream */
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))       /* [17:16] 0 translate 1 bypass 2 fault, [7:0] context */
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define PTE_ADDRESS             0x0000fffffffff000ull
#define AUDIO_PTE               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)
#define AUDIO_STREAM            0x1b21
#define AUDIO_ADDRESSES         0x10000000ull   /* our choice: nothing else uses this context */
#define AUDIO_STREAM_BITS       (1ull << 32)    /* 0x1b21 & 0xf */
#define PERIODS                 8
#define BUFFER_BYTES            (PERIODS * 4096)

static struct {
	bool found, on, passed;
	uint32_t page, pages, match, context, old_smr, old_s2cr, old_sctlr;
	vm_offset_t tables;
} space;
static vm_offset_t buffer, mic_buf;            /* playback's 32 KB, and the capture's own 32 KB (vayu_mic=1) */
static uint64_t buffer_address, mic_buf_address;
static bool mic_space_held;                     /* the capture's feed holds the SMMU context up */

static void
smmu_put(vm_offset_t base, const char *name, uint32_t offset, uint32_t value)
{
	say("vayu-audio: %u: smmu: about to write %s (+%#x): %#x\n", command_step, name, offset, value);
	wr(base + offset, value);
}

/* Reads only: is 0x1b21 matched already (and how), which match register and context are free. */
static bool
space_find(void)
{
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts;

	if (space.on) {                          /* a mapping of ours, made for the playback or for the capture: reuse it */
		return true;
	}
	if (smmu_base == 0) {
		smmu_base = ml_io_map(SMMU_PHYS, 0x2000);
	}
	scr0 = rd(smmu_base + SMMU_SCR0);
	idr0 = rd(smmu_base + SMMU_IDR0);
	idr1 = rd(smmu_base + SMMU_IDR1);
	matches = idr0 & 0xff;
	contexts = idr1 & 0xff;
	say("vayu-audio: %u: smmu: scr0 %#x idr0 %#x idr1 %#x: %u match registers, %u contexts\n", command_step, scr0, idr0,
	    idr1, matches, contexts);
	if (scr0 & 1u << 3) {
		say("vayu-audio: %u: smmu: 16-bit stream numbers (EXIDS), which nothing here is written for\n", command_step);
		return false;
	}
	space.page = idr1 >> 31 ? 0x10000 : 0x1000;
	space.pages = 2u << (idr1 >> 28 & 7);
	space.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu_base + SMMU_SMR(n)), s2cr = rd(smmu_base + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if (((stream ^ AUDIO_STREAM) & ~mask) == 0) {
				say("vayu-audio: %u: smmu: match register %u covers stream %#x already: stream %#x mask %#x, s2cr %#x\n",
				    command_step, n, AUDIO_STREAM, stream, mask, s2cr);
				if ((s2cr >> 16 & 3) == 1) {
					space.passed = true;
					return true;
				}
				say("vayu-audio: %u: smmu: ... and does not let it through untranslated: somebody's, left alone\n", command_step);
				return false;
			}
		} else if (space.match == ~0u) {
			space.match = n;
			space.old_smr = smr;
			space.old_s2cr = s2cr;
		}
	}
	for (space.context = 0; space.context < contexts && used[space.context]; space.context++) {
	}
	if (space.match == ~0u || space.context >= contexts) {
		say("vayu-audio: %u: smmu: no match register or no context left\n", command_step);
		return false;
	}
	smmu_second = ml_io_map(SMMU_PHYS + space.page, 0x1000);
	smmu_context = ml_io_map(SMMU_PHYS + (space.pages + space.context) * space.page, 0x1000);
	space.old_sctlr = rd(smmu_context + SMMU_CB_SCTLR);
	say("vayu-audio: %u: smmu: nothing set up for stream %#x; free: match register %u (smr %#x, s2cr %#x), context %u at %#lx "
	    "(sctlr %#x)\n", command_step, AUDIO_STREAM, space.match, space.old_smr, space.old_s2cr, space.context,
	    SMMU_PHYS + (space.pages + space.context) * space.page, space.old_sctlr);
	if (space.old_sctlr & 1) {
		say("vayu-audio: %u: smmu: CONTEXT %u IS ON although no stream goes through it: somebody's, left alone\n", command_step,
		    space.context);
		return false;
	}
	space.found = true;
	return true;
}

static void
space_faults(void)
{
	uint32_t status, global;

	if (!space.on) {
		return;
	}
	status = rd(smmu_context + SMMU_CB_FSR);
	global = rd(smmu_base + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("vayu-audio: %u: smmu: the DSP was refused nothing (fsr %#x, sgfsr 0)\n", command_step, status);
		return;
	}
	say("vayu-audio: %u: smmu: THE SMMU REFUSED A REQUEST: context %u status %#x address %#llx syndrome %#x; global %#x stream "
	    "%#x\n", command_step, space.context, status, (uint64_t)rd(smmu_context + SMMU_CB_FAR + 4) << 32 |
	    rd(smmu_context + SMMU_CB_FAR), rd(smmu_context + SMMU_CB_FSYNR0), global, rd(smmu_base + SMMU_SGFSYNR1));
}

/* Our buffer behind the DSP's addresses from AUDIO_ADDRESSES on, through a context of ours. */
static bool
space_on(void)
{
	uint64_t *root, *second, *third, table_root;
	uint32_t sees = 1u << 31 | AUDIO_STREAM;
	unsigned pages = BUFFER_BYTES / 4096;
	unsigned mic_pages = mic_buf != 0 ? BUFFER_BYTES / 4096 : 0;

	if (kmem_alloc(kernel_map, &space.tables, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	root = (uint64_t *)space.tables;
	second = (uint64_t *)(space.tables + 4096);
	third = (uint64_t *)(space.tables + 8192);
	root[AUDIO_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	second[AUDIO_ADDRESSES >> 21 & 0x1ff] = kvtophys((vm_offset_t)third) | 3;
	for (unsigned page = 0; page < pages; page++) {
		third[(AUDIO_ADDRESSES >> 12 & 0x1ff) + page] = kvtophys(buffer + 4096 * page) | AUDIO_PTE;
	}
	/*
	 * The capture's own pages, in the second region of the same mapping: the playback's stream 0x1b21 and
	 * the microphone's session 2 are both the DSP's stream 0x1b21, so they share one context and one set of
	 * tables; only the addresses the DSP is given differ.
	 */
	for (unsigned page = 0; page < mic_pages; page++) {
		third[(AUDIO_ADDRESSES >> 12 & 0x1ff) + pages + page] = kvtophys(mic_buf + 4096 * page) | AUDIO_PTE;
	}
	for (vm_offset_t line = space.tables; line < space.tables + 3 * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	table_root = kvtophys(space.tables) | (uint64_t)space.context << 48;
	crumb("%u: smmu: ABOUT TO BE WRITTEN: context %u, page tables at %#llx for %u KB at %#llx; match register %u sends %#x there",
	    command_step, space.context, table_root & PTE_ADDRESS, (pages + mic_pages) * 4, AUDIO_ADDRESSES, space.match,
	    AUDIO_STREAM);
	smmu_put(smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	smmu_put(smmu_second, "cba2r", SMMU_CBA2R(space.context), SMMU_CBA2R_64_BIT);
	smmu_put(smmu_second, "cbar", SMMU_CBAR(space.context), SMMU_CBAR_STAGE_1);
	smmu_put(smmu_context, "tcr2", SMMU_CB_TCR2, SMMU_TCR2);
	smmu_put(smmu_context, "tcr", SMMU_CB_TCR, SMMU_TCR_39_BITS);
	smmu_put(smmu_context, "ttbr0 low", SMMU_CB_TTBR0, (uint32_t)table_root);
	smmu_put(smmu_context, "ttbr0 high", SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	smmu_put(smmu_context, "ttbr1 low", SMMU_CB_TTBR1, 0);
	smmu_put(smmu_context, "ttbr1 high", SMMU_CB_TTBR1 + 4, 0);
	smmu_put(smmu_context, "mair0", SMMU_CB_MAIR0, SMMU_MAIR0);
	smmu_put(smmu_context, "mair1", SMMU_CB_MAIR1, 0);
	smmu_put(smmu_context, "fsr", SMMU_CB_FSR, SMMU_FSR_ALL);
	smmu_put(smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
	smmu_put(smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(smmu_context + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			say("vayu-audio: %u: smmu: it does not finish forgetting old translations\n", command_step);
			return false;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	smmu_put(smmu_context, "sctlr", SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	space.on = true;
	smmu_put(smmu_base, "s2cr", SMMU_S2CR(space.match), space.context);
	smmu_put(smmu_base, "smr", SMMU_SMR(space.match), sees);
	if (rd(smmu_base + SMMU_SMR(space.match)) != sees || (rd(smmu_base + SMMU_S2CR(space.match)) & 0x300ff) != space.context ||
	    !(rd(smmu_context + SMMU_CB_SCTLR) & 1) || rd(smmu_context + SMMU_CB_TTBR0) != (uint32_t)table_root) {
		say("vayu-audio: %u: smmu: IT DID NOT TAKE WHAT WAS WRITTEN (smr %#x s2cr %#x sctlr %#x ttbr0 %#x): the hypervisor may "
		    "own it\n", command_step, rd(smmu_base + SMMU_SMR(space.match)), rd(smmu_base + SMMU_S2CR(space.match)),
		    rd(smmu_context + SMMU_CB_SCTLR), rd(smmu_context + SMMU_CB_TTBR0));
		return false;
	}
	crumb("%u: smmu: STREAM %#x GOES THROUGH CONTEXT %u with our page tables", command_step, AUDIO_STREAM, space.context);
	return true;
}

static void
space_off(void)
{
	if (mic_space_held) {
		/* The capture's feed has its own pages in this mapping and may need it after the playback stops. */
		return;
	}
	if (!space.on) {
		return;
	}
	space_faults();
	smmu_put(smmu_base, "smr (as found)", SMMU_SMR(space.match), space.old_smr);
	smmu_put(smmu_base, "s2cr (as found)", SMMU_S2CR(space.match), space.old_s2cr);
	smmu_put(smmu_context, "sctlr (as found)", SMMU_CB_SCTLR, space.old_sctlr);
	space.on = false;
}

/* The mapping once, whoever asks first (the SMMU lock held). */
static bool
space_ensure(void)
{
	if (space.passed || space.on) {
		return true;
	}
	return space_find() && space_on();
}

/* ---- ADM and ASM: the path and the stream ---- */

#define ADM_CMD_DEVICE_OPEN_V5                  0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5               0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5                 0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5          0x00010325u
#define ADM_PATH_PLAYBACK                       1
#define ADM_MATRIX_AUDIO_RX                     0
#define ADM_TOPOLOGY_NONE                       0x00010312u
#define ASM_CMD_SHARED_MEM_MAP_REGIONS          0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS       0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS        0x00010d94u
#define ASM_STREAM_CMD_OPEN_WRITE_V3            0x00010db3u
#define ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2        0x00010d98u
#define ASM_SESSION_CMD_RUN_V2                  0x00010daau
#define ASM_DATA_CMD_WRITE_V2                   0x00010dabu
#define ASM_DATA_EVENT_WRITE_DONE_V2            0x00010d99u
#define ASM_SESSION_EVENT_RX_UNDERFLOW          0x00010c17u
#define ASM_STREAM_CMD_CLOSE                    0x00010bcdu
#define ASM_TOPOLOGY_NONE                       0x00010c68u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2      0x00010da5u
#define ASM_SHMEM_4K_POOL                       3
#define SESSION                                 1
#define STREAM_PORT                             (SESSION << 8 | 1)
#define WRITE_TOKEN                             0x80000000u
#define PCM_CHANNEL_FL                          1
#define PCM_CHANNEL_FR                          2

/* vayu_sound=6: the handset microphones (MIC_TX.md sections 4 and 5; mainline q6afe.c:91, q6asm.c:50-51) */
#define MIC_AFE_PORT                            0x4001u         /* AFE_PORT_ID_SLIMBUS_MULTI_CHAN_0_TX */
#define ADM_PATH_LIVE_RECORDING                 2
#define ADM_MATRIX_AUDIO_TX                     1               /* mainline q6adm.c:35 */
#define ASM_STREAM_CMD_OPEN_READ_V3             0x00010db4u
#define ASM_STREAM_CMD_SET_ENCDEC_PARAM         0x00010c10u
#define ASM_PARAM_ID_ENCDEC_ENC_CFG_BLK_V2      0x00010da3u
#define ASM_DATA_CMD_READ_V2                    0x00010dacu
#define ASM_DATA_EVENT_READ_DONE_V2             0x00010d9au
#define MIC_SESSION                             2               /* (the speakers' is 1) */
#define MIC_STREAM_PORT                         (MIC_SESSION << 8 | 1)
/*
 * The token of a read carries a generation as well as the period, and the DSP echoes it back in its
 * READ_DONE. A capture that is taken down and built again (a rebuild) reuses the same 8 pages and the
 * same tokens unless the generation changes, so a READ_DONE of the old capture would be taken for data
 * of the new one and would put 20 ms of stale samples into the ring, out of order.
 *
 * The bits are chosen around the vendor's token layout (q6asm.c:62-72: u8 stream_id, session_id,
 * buf_index, flags): the period stays in the low nibble, which this driver has always used as the
 * stream-id field and which the DSP demonstrably echoes, and the generation goes into the flags byte's
 * unused upper nibble (bits 26-29; bits 24/25 are the vendor's direction and no-wait flags, and bit 30
 * is this driver's own marker). buf_index, session_id and the defined flags stay 0, as the vendor
 * leaves them for a read.
 */
#define MIC_READ_TOKEN                          0x40000000u
#define MIC_READ_PERIOD_MASK                    0xfu
#define MIC_READ_GEN_SHIFT                      26
#define MIC_READ_GEN_MASK                       0xfu
#define MIC_PERIODS                             8
#define MIC_PERIOD_FRAMES                       960             /* 20 ms at 48 kHz */
#define MIC_PERIOD_BYTES                        (MIC_PERIOD_FRAMES * 4) /* 2 channels of 16 bits: 3840; one 4096-byte page each */
/*
 * asm_data_cmd_read_done_v2: 11 words (the vendor's q6asm.c:2260 wants (READDONE_IDX_SEQ_ID + 1) * 4
 * bytes and test10's first capture got 44): status, address lsw, address msw, the map handle, the bytes
 * written, the offset, two timestamp words, flags, ... and the seq id last. Word 3 is the handle we were
 * given by ASM_CMD_SHARED_MEM_MAP_REGIONS and word 4 is the size (test10: 0xb0c3f138 and 0xf00 = 3840).
 * Reading the size from word 3 turned every period into a full 3840-byte one (and hid the short and
 * empty periods the "data available" accounting is for).
 */
#define MIC_READDONE_WORDS                      11
#define MIC_READDONE_MIN_WORDS                  6               /* status, address lsw/msw, handle, size, offset */
#define MIC_READDONE_HANDLE                     3
#define MIC_READDONE_SIZE                       4
#define MIC_READ_TIMEOUT_MS                     150             /* (7.5 periods: a read the DSP never answers) */
#define MIC_ZERO_REBUILD_PERIODS                50              /* ~1 s of exact zeros after the codec's re-arm */
#define MIC_EMPTY_PERIODS_MAX                   250             /* 5 s of periods the DSP answers with no bytes at all */

static bool mapped, copp_open, stream_open;
static uint32_t map_handle, copp;
static volatile uint32_t returned, written_done, underflows, write_errors;

static bool mic_mapped, mic_stream_open, mic_copp_open, mic_port_on;
static uint32_t mic_map_handle, mic_copp, mic_seconds, mic_peaks[2];
static volatile uint32_t mic_read_ready, mic_reads_done, mic_read_errors;
static volatile uint32_t mic_read_sizes[MIC_PERIODS];
static volatile uint32_t mic_words_logged;
static volatile uint32_t mic_generation;        /* the token tag of the reads in flight (see MIC_READ_TOKEN) */
static volatile uint32_t mic_read_short;        /* periods the DSP filled with less than a whole period */
static volatile uint32_t mic_size_order_said;   /* the other READ_DONE word order was seen, and said */

/*
 * R18. What test12 proved about the second capture of a boot: every layer of the codec's path is
 * brought up again (M1-M9 write the same values, the TX ports go 0 -> 1, CONNECT_SRC/DEF_ACT_CHAN/
 * RECONFIG_NOW are acked), and yet the DSP reads exact zeros. The codec's own TX port status at M-off
 * says why: after the working first capture TX7 is found closed with an underflow latched (it was in
 * the framer's frame and ran out of data when its decimator was stopped), after every later capture it
 * is still enabled with nothing latched at all (it was never in a frame). A second
 * AFE_PORT_CMD_DEVICE_START of 0x4001 therefore does not re-arm the framer's TX channel map; only the
 * first start after boot does.
 *
 * R17 answered that by keeping the whole capture up between the node's opens (vayu_mic_keep_ms, 30
 * minutes of ASM reads nobody asked for, with the port and session 2 live next to every playback) --
 * and the two runs that had it (test13) hung the kernel within 13 and 37 s, no panic, no log
 * (R18-report.md). R18 does the opposite and stays bounded: the path is ALWAYS taken down when the
 * node closes, and a capture that follows another one is re-initialised from scratch when it opens:
 *   - the channels 135/136 are removed from the framer while nothing runs (vayu_jack_mic_chan_clear),
 *     so M7's CONNECT_SRC/DEF_ACT_CHAN are a definition and not a re-activation;
 *   - a port that is still on is stopped, waited for, configured and started again (vayu_mic_cold=0
 *     turns this off for an A/B);
 *   - every wait is a bounded command timeout (apr_ask's 1000 ms) or a fixed delay, and nothing loops
 *     without a bound: the feed ends when the node closes, on 150 ms without a READ_DONE, or on the
 *     re-arm/rebuild limits.
 */
static uint16_t mic_port_id = MIC_AFE_PORT;     /* vayu_mic_port: the AFE SLIMbus TX port (0x4001..0x400f) */
/*
 * The capture's wire: the codec's TX7/TX8 as channels 135 and 136 at 48 kHz, two channels of 16 bits -- or,
 * while a headset's call is up (vayu_bt_sco=1), the AFE's SLIMBUS_MULTI_CHAN_7_TX, port 0x400f, channel 161,
 * one channel at the link's own rate (reports/P/BT-SCO-AND-SMB5-SPEC.md, "BT SCO"). Nothing else of the path
 * changes: the same session 2, the same mapped periods, the same reads and the same ring iOS reads.
 */
static uint16_t mic_codec_port = MIC_AFE_PORT;  /* what vayu_mic_port asked for: the codec's own port */
static uint8_t mic_channels[2] = { 135, 136 };  /* the wire's SLIMbus channels */
static uint32_t mic_wire_channels = 2;          /* 1 on the headset's call */
static uint32_t mic_wire_rate = RATE;           /* 48000 on the codec, the link's rate on the headset */
static bool mic_wire_codec = true;              /* the codec's own widgets are part of this capture */
static bool mic_cold_start = true;              /* vayu_mic_cold: stop/param/start a port that is still on */
static uint32_t mic_captures;                   /* captures brought up in this boot (>1: a re-initialisation) */

/*
 * The size word of an ASM_DATA_EVENT_READ_DONE_V2 (see MIC_READDONE_*): the bytes the DSP actually wrote.
 * The handle word is checked against ours so that a size and a handle can never be confused: the opposite
 * order is accepted only if the two words really are swapped, and said once. `*bad' is set for a reply
 * that is not about this period at all (a status, a length, a handle or an address that does not fit).
 */
static uint64_t mic_address(void);      /* (the DSP's address of the capture's first period; defined below) */

static uint32_t
mic_read_done_size(const uint32_t *payload, uint32_t length, uint32_t period, bool *bad)
{
	uint64_t address = mic_address() + (uint64_t)4096 * period;
	uint32_t size;

	*bad = false;
	if (length < MIC_READDONE_MIN_WORDS * 4 || payload[0] != 0) {
		*bad = true;
		return 0;
	}
	if (payload[MIC_READDONE_HANDLE] == mic_map_handle) {
		size = payload[MIC_READDONE_SIZE];
	} else if (payload[MIC_READDONE_SIZE] == mic_map_handle) {
		if (!mic_size_order_said) {
			mic_size_order_said = 1;
			mic_say("the READ_DONE has the size in word 3 and the map handle in word 4 (the other order): "
			    "word 3 is used from here on\n");
		}
		size = payload[MIC_READDONE_HANDLE];
	} else {
		*bad = true;            /* (not our mapping: a reply from another session, or a laid-out one this does not know) */
		return 0;
	}
	/*
	 * The DSP echoes the period's address; the vendor refuses a READ_DONE that names another one
	 * (q6asm.c:2296-2315). Only the low word is compared: it already names the 4 KB page (0x10008000 +
	 * 0x1000 x period), and the high word is the stream tag of AUDIO_STREAM_BITS rather than an address.
	 */
	if ((uint32_t)address != payload[1]) {
		mic_say("a READ_DONE names %#x, not period %u's address %#x\n", payload[1], period, (uint32_t)address);
		*bad = true;
		return 0;
	}
	if (size > MIC_PERIOD_BYTES) {
		size = MIC_PERIOD_BYTES;
	}
	/* the "data available" answer: an empty or a short period is data about the path, not an error of the copy */
	if (size < MIC_PERIOD_BYTES) {
		OSIncrementAtomic((volatile SInt32 *)&mic_read_short);
	}
	return size;
}

/* The DSP's events: every write's "done", underflows, the microphones' reads (on the GLINK edge's thread). */
static void
sound_events(uint8_t service, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length)
{
	if (service == VAPR_SVC_MVM || service == VAPR_SVC_CVS || service == VAPR_SVC_CVP) {
		voice_say("an event from service %u: opcode %#x, token %u, %u bytes: %#x %#x %#x %#x\n", service, opcode,
		    token, length, length > 0 ? payload[0] : 0, length > 4 ? payload[1] : 0, length > 8 ? payload[2] : 0,
		    length > 12 ? payload[3] : 0);
		return;
	}
	if (service != APR_SVC_ASM) {
		return;
	}
	if ((opcode == ASM_DATA_EVENT_WRITE_DONE_V2 || opcode == APR_BASIC_RSP_RESULT) && (token & WRITE_TOKEN)) {
		if (opcode == APR_BASIC_RSP_RESULT || (length >= 16 && payload[3] != 0)) {
			OSIncrementAtomic((volatile SInt32 *)&write_errors);
		}
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		OSBitOrAtomic(1u << (token & 31), &returned);
	} else if (opcode == ASM_SESSION_EVENT_RX_UNDERFLOW) {
		OSIncrementAtomic((volatile SInt32 *)&underflows);
	} else if ((token & MIC_READ_TOKEN) && ((token >> MIC_READ_GEN_SHIFT) & MIC_READ_GEN_MASK) == mic_generation &&
	    (token & MIC_READ_PERIOD_MASK) < MIC_PERIODS) {
		uint32_t period = token & MIC_READ_PERIOD_MASK;

		if (opcode == ASM_DATA_EVENT_READ_DONE_V2) {
			bool bad;
			uint32_t size = mic_read_done_size(payload, length, period, &bad);

			if (bad) {
				OSIncrementAtomic((volatile SInt32 *)&mic_read_errors);
			}
			mic_read_sizes[period] = size;
			OSIncrementAtomic((volatile SInt32 *)&mic_reads_done);
			OSBitOrAtomic(1u << period, &mic_read_ready);
			if (!mic_words_logged) {
				char line[220];
				int at = 0;

				mic_words_logged = 1;
				for (uint32_t i = 0; i < length / 4 && i < MIC_READDONE_WORDS && at < (int)sizeof(line) - 12; i++) {
					at += snprintf(line + at, sizeof(line) - (size_t)at, " %#x", payload[i]);
				}
				mic_say("the first READ_DONE: opcode %#x, token %#x, %u bytes:%s\n", opcode, token, length,
				    line);
			}
		} else if (opcode == APR_BASIC_RSP_RESULT && length >= 8 && payload[1] != 0) {
			mic_read_sizes[period] = 0;
			OSIncrementAtomic((volatile SInt32 *)&mic_read_errors);
			OSBitOrAtomic(1u << period, &mic_read_ready);
		}
	}
}

/* A playback device path to `port'; its COPP in *copp. The checks are the ones stream_on has always made. */
static bool
adm_open(uint16_t port, uint32_t *opened)
{
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_PLAYBACK, port, 0xffff, ADM_TOPOLOGY_NONE, 2, 16, RATE,
		                           { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	uint32_t status = 0, opened_copp = 0;

	if (!command_words("a device path to the port: playback, no processing, 2 channels of 16 bits at 48 kHz", APR_SVC_ADM,
	    port, ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), ADM_CMDRSP_DEVICE_OPEN_V5, &status, &opened_copp)) {
		return false;
	}
	if (status != 0) {
		say("vayu-audio: 4: the device path: REFUSED: %s\n", dsp_error(status));
		return false;
	}
	*opened = opened_copp & 0xffff;
	say("vayu-audio: 4: the device path is open: COPP %u\n", *opened);
	return true;
}

static bool
adm_close(uint32_t closed)
{
	return command("the device path, closed", APR_SVC_ADM, (uint16_t)closed, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0);
}

/*
 * The device path closed, with one retry: the headset's route (vayu_bt_sco=1) opens and closes a COPP
 * every time a call starts or ends, and the DSP's number of them is fixed -- a close that fails must not
 * leave one taken for the rest of the run.
 */
static bool
adm_close_sure(uint32_t closed)
{
	if (adm_close(closed)) {
		return true;
	}
	delay_for_interval(5, NSEC_PER_MSEC);
	return adm_close(closed);
}

/* Session 1 to one COPP on the playback (AUDIO_RX) matrix. */
static bool
matrix_route(uint32_t to)
{
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_RX, 1, SESSION, 1, { 0, 0 } };

	route.copp[0] = (uint16_t)to;
	return command("session 1 routed to the device path", APR_SVC_ADM, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route),
	           0);
}

static bool
stream_on(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property;
		uint32_t low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, (uint32_t)buffer_address, (uint32_t)(buffer_address >> 32),
		                          BUFFER_BYTES };
	struct {
		uint32_t flags;
		uint16_t sink, bits;
		uint32_t topology, format;
	} __attribute__((packed)) write = { 0, 0, 16, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
	struct {
		uint32_t size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) format = { 20, 2, 16, RATE, 1, 0, { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	uint32_t run[3] = { 0, 0, 0 };
	uint32_t found_handle = 0;

	crumb("4: the DSP is given our periods (ASM), a device path to the port (ADM) and a stream routed to it (ASM)");
	if (!command_words("our periods, mapped for the DSP", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map),
	    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &found_handle, NULL)) {
		return false;
	}
	mapped = true;
	map_handle = found_handle;
	say("vayu-audio: 4: our %u KB at %#llx are the DSP's handle %#x\n", BUFFER_BYTES / 1024, buffer_address, map_handle);
	if (!adm_open(port_id, &copp)) {
		return false;
	}
	copp_open = true;
	if (!command("the stream, opened for writing: 16-bit PCM, no processing", APR_SVC_ASM, STREAM_PORT,
	    ASM_STREAM_CMD_OPEN_WRITE_V3, &write, sizeof(write), 0)) {
		return false;
	}
	stream_open = true;
	return matrix_route(copp) &&
	       command("the stream's format: 2 channels of 16 bits at 48 kHz", APR_SVC_ASM, STREAM_PORT,
	           ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &format, sizeof(format), 0) &&
	       command("the session, run", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), 0);
}

static void
stream_off(void)
{
	uint32_t handle = map_handle;

	if (stream_open) {
		command("the stream, closed", APR_SVC_ASM, STREAM_PORT, ASM_STREAM_CMD_CLOSE, NULL, 0, 0);
		stream_open = false;
	}
	if (copp_open) {
		adm_close(copp);
		copp_open = false;
	}
	if (mapped) {
		command("our periods, unmapped", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &handle, sizeof(handle), 0);
		mapped = false;
	}
}

/* ---- the amplifiers: TAS2562 at 0x4c (bottom) and TAS2564 at 0x4d (earpiece) ---- */

#define TAS_RESET               0x01
#define TAS_POWER               0x02            /* [3] I sense off, [2] V sense off, [1:0] 0 active, 1 mute, 2 shutdown */
#define TAS_POWER_OFF           0x0e            /* I/V sense off, shutdown */
#define TAS_POWER_ON            0x0c            /* I/V sense off, active */
#define TAS_POWER_ON_IV         0x00            /* I/V sense on, active (tas256x.h:37-43; tas256x-codec.c:366) */
#define TAS_DCBLOCKER           0x03            /* [6] DC blocker disabled (tas256x.h:50-53; tas256x.c:994-1004) */
#define TAS_MISC                0x04
#define TAS_TDM0                0x06            /* [5] ramp 44.1, [3:1] rate (4: 44.1/48 kHz) */
#define TAS_TDM1                0x07            /* [5:1] RX offset, [0] RX edge (0 falling) */
#define TAS_TDM2                0x08            /* [5:4] RX slot config (2: mono right, 1: mono left), [3:2] word, [1:0] slot (0: 16) */
#define TAS_TDM4                0x0a            /* TX configuration 4: I/V data (0x11 right, 0xf1 left; tas256x.h:130) */
#define TAS_LIMITER             0x12            /* [0] limiter enable (tas256x.h:352-354; tas256x.c:1327-1340) */
#define TAS_BOP                 0x14            /* [4] brown-out shutdown, [1] mute, [0] enable (tas256x.h:366-372) */
#define TAS_MASK0               0x1a
#define TAS_MASK1               0x1b
#define TAS_LATCHED0            0x24            /* [2] TDM clock error, [1] over-current, [0] over-temperature */
#define TAS_LATCHED1            0x25            /* [3] VBAT OVLO, [2] VBAT UVLO, [1] brownout */
#define TAS_INT_CONFIG          0x30            /* [5:3] clock halt timer, [2] clear latched */
#define TAS_CLOCK_CONFIG        0x38
#define TAS_DVC                 0x0c            /* book 0 page 2: 0x0c-0x0f, big-endian Q2.30 */
#define TAS_FAULTS0             0x07
#define TAS_FAULTS1             0x0e
#define TAS_ICN_THRESHOLD       0x64            /* book 0 page 2: ICN threshold, 4 bytes (tas256x.h:315) */
#define TAS_ICN_HYSTERESIS      0x6c            /* book 0 page 2: ICN hysteresis, 4 bytes (tas256x.h:316) */
#define TAS_ICN_PAGE            0xfd            /* book 0 page 0xfd: the ICN configuration (tas256x.c:873-884) */
#define TAS_ICN_PAGE_CONFIG     0x0d            /* page 0xfd: test page configuration */
#define TAS_CLASSD_CONFIG1      0x19            /* page 0xfd: class-D configuration 1 */
#define TAS_MISC_CLASSD         0x21            /* book 0 page 1: [3] comparator hysteresis (tas256x.h:389-391) */
#define TAS_CMP_HYST            0x08            /* (tas256x.h:390: 1 << 3) */
#define TAS_PLAYBACK0           0x03            /* book 0 page 0: DC blocker, and on the TAS2564 RX mode and level */
#define TAS_TEST_PAGE_LOCK      0x0d            /* book 0 page 0xfd: the test-page unlock (tas256x.h:383) */
#define TAS_DAC_MODULATOR       0x12            /* book 0 page 0xfd: DAC modulator dither (tas256x.h:384) */
#define TAS_ICN_IMPROVE         0x46            /* book 0 page 0xfd: ICN improvement (tas256x.h:387) */
#define TAS_CLASSD_CONFIG2      0x32            /* book 0 page 0xfd: class-D configuration 2 (tas256x.h:324) */
#define TAS_ICN_SW              0x3e            /* book 0 page 0: ICN switch (tas256x.h:318) */

static const uint8_t dvc_table[56][4] = {       /* tas256x.c dvc_pcm[0..55]: -110 dB to 0 dB, 2 dB a step */
	{ 0x00, 0x00, 0x0D, 0x43 }, { 0x00, 0x00, 0x10, 0xB3 }, { 0x00, 0x00, 0x15, 0x05 }, { 0x00, 0x00, 0x1A, 0x77 },
	{ 0x00, 0x00, 0x21, 0x51 }, { 0x00, 0x00, 0x29, 0xF1 }, { 0x00, 0x00, 0x34, 0xCE }, { 0x00, 0x00, 0x42, 0x7A },
	{ 0x00, 0x00, 0x53, 0xB0 }, { 0x00, 0x00, 0x69, 0x5B }, { 0x00, 0x00, 0x84, 0xA3 }, { 0x00, 0x00, 0xA6, 0xFA },
	{ 0x00, 0x00, 0xD2, 0x37 }, { 0x00, 0x01, 0x08, 0xA5 }, { 0x00, 0x01, 0x4D, 0x2A }, { 0x00, 0x01, 0xA3, 0x6E },
	{ 0x00, 0x02, 0x10, 0x08 }, { 0x00, 0x02, 0x98, 0xC1 }, { 0x00, 0x03, 0x44, 0xE0 }, { 0x00, 0x04, 0x1D, 0x90 },
	{ 0x00, 0x05, 0x2E, 0x5B }, { 0x00, 0x06, 0x85, 0xC8 }, { 0x00, 0x08, 0x36, 0x22 }, { 0x00, 0x0A, 0x56, 0x6D },
	{ 0x00, 0x0D, 0x03, 0xA7 }, { 0x00, 0x10, 0x62, 0x4E }, { 0x00, 0x14, 0xA0, 0x51 }, { 0x00, 0x19, 0xF7, 0x86 },
	{ 0x00, 0x20, 0xB0, 0xBD }, { 0x00, 0x29, 0x27, 0x9E }, { 0x00, 0x33, 0xCF, 0x8E }, { 0x00, 0x41, 0x39, 0xD3 },
	{ 0x00, 0x52, 0x1D, 0x51 }, { 0x00, 0x67, 0x60, 0x45 }, { 0x00, 0x82, 0x24, 0x8A }, { 0x00, 0xA3, 0xD7, 0x0A },
	{ 0x00, 0xCE, 0x43, 0x29 }, { 0x01, 0x03, 0xAB, 0x3D }, { 0x01, 0x46, 0xE7, 0x5E }, { 0x01, 0x9B, 0x8C, 0x27 },
	{ 0x02, 0x06, 0x1B, 0x8A }, { 0x02, 0x8C, 0x42, 0x40 }, { 0x03, 0x35, 0x25, 0x29 }, { 0x04, 0x09, 0xC2, 0xB1 },
	{ 0x05, 0x15, 0x6D, 0x69 }, { 0x06, 0x66, 0x66, 0x66 }, { 0x08, 0x0E, 0x9F, 0x97 }, { 0x0A, 0x24, 0xB0, 0x63 },
	{ 0x0C, 0xC5, 0x09, 0xAC }, { 0x10, 0x13, 0x79, 0x88 }, { 0x14, 0x3D, 0x13, 0x62 }, { 0x19, 0x7A, 0x96, 0x7F },
	{ 0x20, 0x13, 0x73, 0x9E }, { 0x28, 0x61, 0x9A, 0xEA }, { 0x32, 0xD6, 0x46, 0x18 }, { 0x40, 0x00, 0x00, 0x00 },
};
/*
 * The level (lead, 2026-10-24): -6 dB by default and at most, 6 dB under the vendor's 0 dB (tas256x.c:262), as there is
 * no speaker protection loop here (TI's runs in Android's DSP); vayu_audio_dvc_max=N (up to 55 = 0 dB) allows more.
 * The guard's limiter (vayu_sound=5) stays in either case. (tester, run 202605: keyboard clicks audible at -20 dB.)
 */
#define DVC_DEFAULT             52              /* -6 dB */
#define DVC_TOP                 55              /* 0 dB, the vendor's level: the table's last row (tas256x.c:69, row 55) */
#define EAR_DVC_DEFAULT         46              /* -18 dB: 0x080e9f97, 2 dB a step below 52 (-6 dB), 55 being 0 dB */
#define EAR_DVC_TOP             52              /* -6 dB, whatever vayu_audio_dvc_max says */
static uint32_t dvc_most = DVC_DEFAULT;         /* vayu_audio_dvc_max */

/* tas256x.c:12-13 (written at 857-871): the ICN threshold and hysteresis the vendor sets for -80 dB (tas256x.h:315-316) */
static const uint8_t icn_threshold[4] = { 0x00, 0x01, 0x2f, 0x2c };
static const uint8_t icn_hysteresis[4] = { 0x00, 0x01, 0x5d, 0xc0 };

struct amp {
	uint8_t addr;
	unsigned sdz_pin;
	const char *name;
	bool tas2564;
	bool live;                      /* prepared and perhaps powered: stop/quiesce drive its SDZ low */
	bool prepared;                  /* the whole set-up went through: it may be started */
	bool sdz_raised;                /* this driver drove SDZ high and has not driven it low since */
};

static struct amp amp_bottom = {
	.addr = 0x4c, .sdz_pin = PIN_SDZ_RIGHT, .name = "TAS2562, bottom speaker",
};
static struct amp amp_ear = {
	.addr = 0x4d, .sdz_pin = PIN_SDZ_LEFT, .name = "TAS2564, earpiece", .tas2564 = true,
};

static bool amp_ear_enabled;             /* vayu_audio_ear=1 */
static uint32_t dvc_index = DVC_DEFAULT;
static uint32_t ear_dvc_index = EAR_DVC_DEFAULT;
static uint32_t amp_vendor = 1;         /* vayu_amp_vendor=0: the vendor's power-up writes are not made */
static uint32_t amp_boost = 1;          /* vayu_amp_boost=0: the TAS2562's boost voltage and current limit left at reset */
static uint32_t amp_limiter = 1;        /* vayu_amp_limiter=0: the TAS2562's own limiter stays off, as Android leaves it */

/*
 * The TAS2562's boost and limiter, as the vendor's init writes them (tas256x-codec.c:1786-1810 calls the setters with
 * the defaults of tas256x.c:261-282) -- tester, 2026-10-25: music distorted when loud, with the battery at ~20 %:
 *   boost max voltage   book 0 page 0 0x34 [3:0] = bst_vltg 0xa + 1 (tas256x.c:269, setter l.1288-1294; tas2562.h:647-649)
 *   boost current limit page 0 0x40 [5:0] = bst_ilm 0x36 (tas256x.c:270, setter l.1305-1318; tas256x.h:348-350)
 *   VBAT filter         page 0 0x3b [6:5] = vbat_lpf 2 (tas256x.c:282; tas256x.h:305-307)
 *   limiter             page 2 0x14 max attenuation -9 dB (index 7), 0x18 threshold max 9 V (index 13), 0x1c threshold
 *                       min 4 V (index 3), 0x20 inflection 3.3 V (index 13), 0x24 tracking slope 1 V/V (index 0), each
 *                       4 bytes in one burst (the tables at tas256x.c:101-170; tas256x.h:338-342); page 0 0x12 [3:1]
 *                       attack rate 1, [5:4] attack step 1, [0] enable; 0x13 [5:3] release rate 6, [7:6] release step 1
 *                       (tas256x.c:272-276; tas256x.h:352-364)
 * The vendor leaves the limiter itself off (lim_switch 0): under Android the DSP's speaker protection does that job,
 * which does not run here -- so here it is on (vayu_amp_limiter=0: off). A write that does not take is said and the
 * limiter left off; the boost likewise left as it was. Neither stops the amplifier from playing.
 */
static const uint8_t lim_params[5][4] = {
	{ 0x2D, 0x6A, 0x86, 0x6F },     /* 0x14: lim_max_attn[7], -9 dB */
	{ 0x48, 0x00, 0x00, 0x00 },     /* 0x18: vbat_lim_max_thd[13], 9 V */
	{ 0x20, 0x00, 0x00, 0x00 },     /* 0x1c: vbat_lim_min_thd[3], 4 V */
	{ 0x33, 0x33, 0x33, 0x33 },     /* 0x20: vbat_lim_infl_pt[13], 3.3 V */
	{ 0x10, 0x00, 0x00, 0x00 },     /* 0x24: vbat_lim_track_slope[0], 1 V/V */
};

/* The log prefix: the bottom speaker's lines stay as they were; the earpiece's say which chip they are about. */
static const char *
amp_tag(const struct amp *a)
{
	return a->tas2564 ? "amp 0x4d" : "amp";
}

/* A register written and read back (page as it stands); false, and said, if either fails or it reads otherwise. */
static bool
amp_set(struct amp *a, const char *what, uint8_t reg, uint8_t value)
{
	uint8_t back = 0xff;

	if (!register_write(a->addr, reg, value) || !register_read(a->addr, reg, &back) || back != value) {
		say("vayu-audio: 4: %s: %s (%#x <- %#x): %s (reads %#x)\n", amp_tag(a), what, reg, value, back == 0xff ? "NO ANSWER" :
		    "DOES NOT READ BACK", back);
		return false;
	}
	say("vayu-audio: 4: %s: %s: %#x <- %#x, reads back\n", amp_tag(a), what, reg, value);
	return true;
}

static uint8_t
amp_get(struct amp *a, uint8_t reg)
{
	uint8_t value = 0xff;

	register_read(a->addr, reg, &value);
	return value;
}

/* Book 0's page select (register 0x00), written and read back; false, and said, if it does not take. */
static bool
amp_page(struct amp *a, uint8_t page)
{
	if (register_write(a->addr, TAS_PAGE, page) && amp_get(a, TAS_PAGE) == page) {
		return true;
	}
	say("vayu-audio: 4: %s: page %#x not selected\n", amp_tag(a), page);
	return false;
}

/* A byte read, changed -- the bits of `clear_bits' cleared, the bits of `set_bits' set -- and written back through amp_set(). */
static bool
amp_patch(struct amp *a, const char *what, uint8_t reg, uint8_t clear_bits, uint8_t set_bits)
{
	uint8_t value = amp_get(a, reg);

	return amp_set(a, what, reg, (uint8_t)((value & ~clear_bits) | set_bits));
}

/* Four bytes written in one burst (as the DVC is) and read back; false, and said, if either fails or they read otherwise. */
static bool
amp_burst4(struct amp *a, const char *what, uint8_t reg, const uint8_t *values)
{
	uint8_t back[4];
	bool same = true;

	if (!register_write_burst(a->addr, reg, values, 4)) {
		say("vayu-audio: 4: %s: %s (%#x <- %02x%02x%02x%02x): NOT WRITTEN\n", amp_tag(a), what, reg, values[0], values[1],
		    values[2], values[3]);
		return false;
	}
	for (unsigned i = 0; i < 4; i++) {
		back[i] = amp_get(a, (uint8_t)(reg + i));
		same = same && back[i] == values[i];
	}
	say("vayu-audio: 4: %s: %s (%#x, one burst): %02x%02x%02x%02x, reads %02x%02x%02x%02x%s\n", amp_tag(a), what, reg, values[0],
	    values[1], values[2], values[3], back[0], back[1], back[2], back[3], same ? "" : ": DOES NOT READ BACK");
	return same;
}

/* A test-page register (book 0 page 0xfd) written; its read-back is not documented, so a value that reads otherwise is only said. */
static bool
amp_test_write(struct amp *a, const char *what, uint8_t reg, uint8_t value)
{
	if (!register_write(a->addr, reg, value)) {
		say("vayu-audio: 4: %s: %s (page 0xfd, %#x <- %#x): NOT WRITTEN\n", amp_tag(a), what, reg, value);
		return false;
	}
	say("vayu-audio: 4: %s: %s (page 0xfd, %#x <- %#x): reads %#x\n", amp_tag(a), what, reg, value, amp_get(a, reg));
	return true;
}

/* SDZ of an amplifier (GPIO 92 or 89), driven, pull kept (this port's narrow exception). */
static void
amp_sdz(struct amp *a, bool high)
{
	uint32_t cfg = rd(gpio_cfg(a->sdz_pin));

	crumb("4: about to drive gpio%u (SDZ of %#x) %s: cfg %#x -> %#x", a->sdz_pin, a->addr, high ? "high" : "low", cfg,
	    cfg | CFG_OUTPUT);
	wr(gpio_io(a->sdz_pin), high ? 2 : 0);
	wr(gpio_cfg(a->sdz_pin), cfg | CFG_OUTPUT);
	a->sdz_raised = high;
	crumb("4: gpio%u: cfg %#x io %#x", a->sdz_pin, rd(gpio_cfg(a->sdz_pin)), rd(gpio_io(a->sdz_pin)));
}

/* Out of hardware shutdown, reset, set up as Android's driver sets it up; left shut down (software). */
static bool
amp_prepare(struct amp *a)
{
	uint8_t id = 0xff, value;
	uint32_t index = a->tas2564 ? ear_dvc_index : dvc_index;
	bool raised = false, lim_ready = false;

	a->prepared = false;
	say("vayu-audio: 4: %s: vendor power-up writes %s (vayu_amp_vendor)\n", amp_tag(a), amp_vendor ? "on" : "off");
	if (!pin_high(a->sdz_pin)) {
		a->live = true;
		amp_sdz(a, true);
		raised = true;
		spin_us(20000);
	}
	a->live = true;
	if (!register_read(a->addr, TAS_CHIPID, &id) || (a->tas2564 ? id != 0x00 : (id != 0x10 && id != 0x20))) {
		say("vayu-audio: 4: %s: chip ID %#x at %#x is not %s's: nothing written\n", amp_tag(a), id, a->addr,
		    a->tas2564 ? "TAS2564" : "TAS2562");
		if (a->tas2564) {
			if (raised) {
				amp_sdz(a, false);
			}
			a->live = false;
			a->prepared = false;
		}
		return false;
	}
	say("vayu-audio: 4: %s: %s (ID %#x); about to set it up (DVC index %u = %d dB)\n", amp_tag(a), chip_name(id), id, index,
	    2 * (int)index - 110);
	if (!register_write(a->addr, TAS_RESET, 1)) {
		say("vayu-audio: 4: %s: the software reset is not acknowledged\n", amp_tag(a));
		return false;
	}
	spin_us(20000);
	if (amp_get(a, TAS_PAGE) != 0 || amp_get(a, TAS_BOOK) != 0) {
		say("vayu-audio: 4: %s: after the reset not on book 0 page 0\n", amp_tag(a));
		return false;
	}
	/*
	 * TAS_TDM2 [5:4]: 2 = mono right, what 0x4c has always had; 1 = mono left for 0x4d
	 * (TAS256X_TDMCONFIGURATIONREG2_RXSCFG54_MONO_LEFT, tas256x.h:116; the value
	 * tas256x_update_rx_cfg() gives rx_cfg = 1, tas256x.c:1528-1556).
	 */
	if (!amp_set(a, "power: I/V sense off, shut down", TAS_POWER, TAS_POWER_OFF) ||
	    !amp_set(a, "misc (Android's 0xcf)", TAS_MISC, 0xcf) ||
	    (value = amp_get(a, TAS_TDM0), !amp_set(a, "I2S: 48 kHz", TAS_TDM0, (uint8_t)((value & ~0x2e) | 0x08))) ||
	    (value = amp_get(a, TAS_TDM1), !amp_set(a, "I2S: falling edge, offset 1", TAS_TDM1, (uint8_t)((value & ~0x3f) | 0x02))) ||
	    (value = amp_get(a, TAS_TDM2), !amp_set(a, a->tas2564 ? "I2S: 16-bit words and slots, the left channel" :
	    "I2S: 16-bit words and slots, the right channel", TAS_TDM2,
	    (uint8_t)((value & ~0x3f) | (a->tas2564 ? 0x10 : 0x20)))) ||
	    !amp_set(a, "clock configuration (Android's 0x0c)", TAS_CLOCK_CONFIG, 0x0c) ||
	    (value = amp_get(a, TAS_INT_CONFIG), !amp_set(a, "clock halt timer 838 ms", TAS_INT_CONFIG, (uint8_t)(value | 0x38))) ||
	    !amp_set(a, "interrupts masked", TAS_MASK0, 0xff) || !amp_set(a, "interrupts masked", TAS_MASK1, 0xff)) {
		return false;
	}
	if (amp_vendor) {
		/*
		 * The vendor's power-up writes that this driver was missing, page 0 and book 0:
		 *   0x03 bit 6 = 1: the DC blocker off (tas256x.h:50-53 DCBLOCKER_DISABLED;
		 *       tas256x.c:994-1004 tas256x_HPF_FF_Bypass)
		 *   0x12 bit 0 = 0: the limiter off (tas256x.h:352-354; tas256x.c:1327-1340;
		 *       lim_switch defaults to 0 at tas256x.c:272)
		 *   0x14: (value & ~0x12) | 0x01: brown-out protection on, its mute and shutdown
		 *       off (tas256x.h:366-372; defaults bop_enable 1, bop_mute 0, bosd_enable 0
		 *       at tas256x.c:277-279; the setters at tas256x.c:1412-1440)
		 *   0x0a: the TX configuration for I/V data: the vendor writes 0x11 for the right
		 *       channel and 0xf1 for the left (tas256x.c:949 and :953; the register at
		 *       tas256x.h:130; 0x4c is the right channel, vayu-sm8150.dtsi:341-342).
		 */
		if (!amp_patch(a, "DC blocker off", TAS_DCBLOCKER, 0, 0x40) ||
		    !amp_patch(a, "limiter off", TAS_LIMITER, 0x01, 0) ||
		    !amp_patch(a, "brown-out protection on, mute and shutdown off", TAS_BOP, 0x12, 0x01) ||
		    !amp_set(a, a->tas2564 ? "TX: I/V data, the left channel" : "TX: I/V data, the right channel", TAS_TDM4,
		    a->tas2564 ? 0xf1 : 0x11)) {
			return false;
		}
		if (!amp_page(a, TAS_ICN_PAGE)) {
			amp_page(a, 0);
			return false;
		}
		/* The ICN configuration (tas256x.c:873-884, called from probe at tas256x-codec.c:1006); its read-back on this
		 * page is not documented, so a value that reads otherwise is only said. */
		register_write(a->addr, TAS_ICN_PAGE_CONFIG, 0x0d);
		say("vayu-audio: 4: %s: ICN test page configuration (page 0xfd, 0x0d <- 0x0d): reads %#x\n", amp_tag(a),
		    amp_get(a, TAS_ICN_PAGE_CONFIG));
		register_write(a->addr, TAS_CLASSD_CONFIG1, 0x80);
		say("vayu-audio: 4: %s: class-D configuration 1 (page 0xfd, 0x19 <- 0x80): reads %#x\n", amp_tag(a),
		    amp_get(a, TAS_CLASSD_CONFIG1));
		if (!amp_page(a, 0)) {
			return false;
		}
	}
	if (!register_write(a->addr, TAS_PAGE, 2) || amp_get(a, TAS_PAGE) != 2) {
		say("vayu-audio: 4: %s: page 2 not selected\n", amp_tag(a));
		register_write(a->addr, TAS_PAGE, 0);
		return false;
	}
	{
		uint8_t before[4], after[4];
		bool same = true;

		for (unsigned i = 0; i < 4; i++) {
			before[i] = amp_get(a, (uint8_t)(TAS_DVC + i));
		}
		if (!register_write_burst(a->addr, TAS_DVC, dvc_table[index], 4)) {
			register_write(a->addr, TAS_PAGE, 0);
			return false;
		}
		for (unsigned i = 0; i < 4; i++) {
			after[i] = amp_get(a, (uint8_t)(TAS_DVC + i));
			same = same && after[i] == dvc_table[index][i];
		}
		say("vayu-audio: 4: %s: digital volume (page 2, 0x0c-0x0f, one burst): %02x%02x%02x%02x -> %02x%02x%02x%02x, reads "
		    "%02x%02x%02x%02x%s\n", amp_tag(a), before[0], before[1], before[2], before[3], dvc_table[index][0],
		    dvc_table[index][1], dvc_table[index][2], dvc_table[index][3], after[0], after[1], after[2], after[3], same ? "" :
		    ": DOES NOT READ BACK");
		if (!same) {
			register_write(a->addr, TAS_PAGE, 0);
			return false;
		}
		if (amp_vendor) {
			/* The ICN threshold and hysteresis for -80 dB (tas256x.c:857-871, values at 12-13; tas256x.h:315-316). */
			if (!amp_burst4(a, "ICN threshold, -80 dB", TAS_ICN_THRESHOLD, icn_threshold) ||
			    !amp_burst4(a, "ICN hysteresis, -80 dB", TAS_ICN_HYSTERESIS, icn_hysteresis)) {
				amp_page(a, 0);
				return false;
			}
		}
		if (!a->tas2564 && amp_limiter) {
			static const char *const names[5] = { "limiter max attenuation -9 dB", "limiter threshold max 9 V",
				                              "limiter threshold min 4 V", "limiter inflection 3.3 V",
				                              "limiter tracking slope 1 V/V" };

			lim_ready = true;
			for (unsigned i = 0; i < 5 && lim_ready; i++) {
				lim_ready = amp_burst4(a, names[i], (uint8_t)(0x14 + 4 * i), lim_params[i]);
			}
			if (!lim_ready) {
				say("vayu-audio: 4: %s: the limiter's parameters did not take: it stays off\n", amp_tag(a));
			}
		}
	}
	if (!register_write(a->addr, TAS_PAGE, 0) || amp_get(a, TAS_PAGE) != 0) {
		say("vayu-audio: 4: %s: not back on page 0\n", amp_tag(a));
		return false;
	}
	if (!a->tas2564) {
		say("vayu-audio: 4: %s: as found: playback 0x03 %#x, boost 0x34 %#x, boost current 0x40 %#x, VBAT filter 0x3b %#x, "
		    "limiter 0x12 %#x 0x13 %#x\n", amp_tag(a), amp_get(a, 0x03), amp_get(a, 0x34), amp_get(a, 0x40), amp_get(a, 0x3b),
		    amp_get(a, 0x12), amp_get(a, 0x13));
		if (amp_boost && (!amp_patch(a, "boost max voltage (the vendor's 0xa + 1)", 0x34, 0x0f, 0x0b) ||
		    !amp_patch(a, "boost current limit (the vendor's 0x36)", 0x40, 0x3f, 0x36))) {
			say("vayu-audio: 4: %s: the boost settings did not take (played as the chip has them)\n", amp_tag(a));
		}
		if (amp_vendor) {
			amp_patch(a, "VBAT filter (the vendor's 2)", 0x3b, 0x60, 0x40);
		}
		if (amp_limiter && lim_ready) {
			if (!amp_patch(a, "limiter release rate 6, step 1", 0x13, 0xf8, 0x30 | 0x40) ||
			    !amp_patch(a, "limiter attack rate 1, step 1, ON", TAS_LIMITER, 0x3f, 0x02 | 0x10 | 0x01)) {
				amp_patch(a, "limiter off again", TAS_LIMITER, 0x01, 0);
			}
		}
	}
	if (a->tas2564) {
		/*
		 * The TAS2564's receiver mode, after the common set-up, as tas2564_rx_mode_update(p, 1, ch)
		 * does it (tas256x.c:1098-1157): PLAYBACKCONFIGURATIONREG0 bit 7 = 1 (RX mode,
		 * tas2564.h:46-48), then the test page unlocked and the five writes of that function's
		 * rx_mode branch (registers at tas256x.h:314-324, 383-387): DAC modulator 0xc0, ICN
		 * improvement 0x1f, class-D configuration 2 0x08, misc configuration 0xca, ICN switch 0.
		 * Then the amplifier level, 16 dBV = PLAYBACKCONFIGURATIONREG0 bits [5:1] = 0x0d
		 * (tas2564.h:42-43; tas256x.c:906-911).
		 *
		 * The boost voltage is NOT written: the vendor's TAS2564 write (tas256x.c:1295-1303) is
		 * left out and the chip's default kept. No other write in the common set-up is marked
		 * TAS2562-only in the vendor source; the one that is, the boost voltage
		 * (tas256x.c:1289-1294, TAS2562 branch), is not made for either chip.
		 */
		if (!amp_patch(a, "receiver (RX) mode", TAS_PLAYBACK0, 0, 0x80)) {
			return false;
		}
		if (!amp_page(a, TAS_ICN_PAGE)) {
			return false;
		}
		if (!amp_test_write(a, "test page unlocked", TAS_TEST_PAGE_LOCK, 0x0d) ||
		    !amp_test_write(a, "DAC modulator dither minimum", TAS_DAC_MODULATOR, 0xc0) ||
		    !amp_test_write(a, "ICN improvement", TAS_ICN_IMPROVE, 0x1f) ||
		    !amp_test_write(a, "class-D configuration 2", TAS_CLASSD_CONFIG2, 0x08)) {
			amp_page(a, 0);
			return false;
		}
		if (!amp_page(a, 0) ||
		    !amp_set(a, "misc configuration (0xca, RX mode)", TAS_MISC, 0xca) ||
		    !amp_set(a, "ICN switch off", TAS_ICN_SW, 0x00)) {
			return false;
		}
		if (!amp_patch(a, "amplifier level 16 dBV", TAS_PLAYBACK0, 0x3e, 0x1a)) {
			return false;
		}
	}
	register_write(a->addr, TAS_INT_CONFIG, (uint8_t)(amp_get(a, TAS_INT_CONFIG) | 0x04));     /* the latched faults cleared */
	say("vayu-audio: 4: %s: set up, shut down; latched %#x %#x\n", amp_tag(a), amp_get(a, TAS_LATCHED0), amp_get(a, TAS_LATCHED1));
	a->prepared = true;
	return true;
}

/* A fault latched, or no answer, in one chip: true, and said with the chip's name. */
static bool
amp_fault(struct amp *a)
{
	uint8_t latched0 = amp_get(a, TAS_LATCHED0), latched1 = amp_get(a, TAS_LATCHED1);

	if (latched0 == 0xff || latched1 == 0xff || (latched0 & TAS_FAULTS0) || (latched1 & TAS_FAULTS1)) {
		if (a == &amp_bottom && !(amp_ear_enabled && amp_ear.prepared && amp_ear.live)) {
			say("vayu-audio: 4: amp: A FAULT (latched %#x %#x: over-temperature %u, over-current %u, clock error %u, brownout %u, "
			    "UVLO %u, OVLO %u) or no answer: shut down at once\n", latched0, latched1, latched0 & 1, latched0 >> 1 & 1,
			    latched0 >> 2 & 1, latched1 >> 1 & 1, latched1 >> 2 & 1, latched1 >> 3 & 1);
		} else {
			say("vayu-audio: 4: %s: A FAULT in %s at %#x (latched %#x %#x: over-temperature %u, over-current %u, clock error %u, "
			    "brownout %u, UVLO %u, OVLO %u) or no answer: shut down at once\n", amp_tag(a), a->name, a->addr, latched0,
			    latched1, latched0 & 1, latched0 >> 1 & 1, latched0 >> 2 & 1, latched1 >> 1 & 1, latched1 >> 2 & 1,
			    latched1 >> 3 & 1);
		}
		return true;
	}
	return false;
}

/* No fault latched in either chip that is on; on one, shut down both at once (software, then SDZ). */
static bool
amp_healthy(void)
{
	bool bottom = amp_bottom.live, ear = amp_ear_enabled && amp_ear.prepared && amp_ear.live;
	bool fault = false;

	if (bottom && amp_fault(&amp_bottom)) {
		fault = true;
	}
	if (ear && amp_fault(&amp_ear)) {
		fault = true;
	}
	if (!fault) {
		return true;
	}
	if (bottom) {
		register_write(amp_bottom.addr, TAS_POWER, TAS_POWER_OFF);
		amp_sdz(&amp_bottom, false);
		amp_bottom.live = false;
		amp_bottom.prepared = false;
	}
	if (ear) {
		register_write(amp_ear.addr, TAS_POWER, TAS_POWER_OFF);
		amp_sdz(&amp_ear, false);
		amp_ear.live = false;
		amp_ear.prepared = false;
	}
	if (bottom && ear) {
		say("vayu-audio: 4: amp: both shut down at once (TAS2562 0x4c, TAS2564 0x4d)\n");
	}
	return false;
}

static bool
amp_start(struct amp *a)
{
	if (!amp_set(a, amp_vendor ? "power: active (I/V sense on)" : "power: active (I/V sense off)", TAS_POWER,
	    amp_vendor ? TAS_POWER_ON_IV : TAS_POWER_ON)) {
		return false;
	}
	spin_us(20000);
	if (amp_vendor) {
		uint8_t value;

		/* The 20 ms are spent; comparator hysteresis on before the output plays (tas256x.c:314-325: tas256x_set_power_up();
		 * tas256x.h:389-391 MISC_CLASSD, CMP_HYST bit 3). */
		if (!amp_page(a, 1) ||
		    (value = amp_get(a, TAS_MISC_CLASSD), !amp_set(a, "comparator hysteresis on", TAS_MISC_CLASSD,
		    (uint8_t)(value | TAS_CMP_HYST))) || !amp_page(a, 0)) {
			say("vayu-audio: 4: %s: comparator hysteresis not set: shut down at once\n", amp_tag(a));
			amp_page(a, 0);
			register_write(a->addr, TAS_POWER, TAS_POWER_OFF);
			amp_sdz(a, false);
			a->live = false;
			a->prepared = false;
			return false;
		}
	}
	return true;
}

static void
amp_stop(struct amp *a)
{
	if (!a->live) {
		return;
	}
	if (amp_vendor) {
		uint8_t value;

		/* Comparator hysteresis off before the shutdown write, as the vendor does in
		 * tas256x_set_power_shutdown() (tas256x.c:350-362); best effort -- whatever happens here,
		 * the shutdown below is made. */
		if (amp_page(a, 1)) {
			value = amp_get(a, TAS_MISC_CLASSD);
			amp_set(a, "comparator hysteresis off", TAS_MISC_CLASSD, (uint8_t)(value & ~TAS_CMP_HYST));
		}
		amp_page(a, 0);
	}
	register_write(a->addr, TAS_POWER, TAS_POWER_OFF);
	spin_us(20000);
	say("vayu-audio: 4: %s: shut down (power %#x, latched %#x %#x)\n", amp_tag(a), amp_get(a, TAS_POWER),
	    amp_get(a, TAS_LATCHED0), amp_get(a, TAS_LATCHED1));
	amp_sdz(a, false);
	a->live = false;
	a->prepared = false;
}

/* Either amplifier still prepared or powered: for the play loop and its final stop. */
static bool
amp_any_live(void)
{
	return amp_bottom.live || (amp_ear_enabled && amp_ear.live);
}

/* ---- the test tone ---- */

/* 1 kHz at 48 kHz, -30 dBFS (a peak of 1036): one cycle */
static const int16_t tone[48] = {
	0, 135, 268, 396, 518, 631, 733, 822, 897, 957, 1001, 1027,
	1036, 1027, 1001, 957, 897, 822, 733, 631, 518, 396, 268, 135,
	0, -135, -268, -396, -518, -631, -733, -822, -897, -957, -1001, -1027,
	-1036, -1027, -1001, -957, -897, -822, -733, -631, -518, -396, -268, -135,
};
static uint32_t tone_at;

static void
period_fill(unsigned period)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);

	for (unsigned frame = 0; frame < PERIOD_FRAMES; frame++) {
		int16_t sample = tone[tone_at++ % 48];

		samples[2 * frame] = sample;
		samples[2 * frame + 1] = sample;
	}
	for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + PERIOD_BYTES; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
}

static bool
period_write(unsigned period)
{
	uint32_t write[8] = { (uint32_t)(buffer_address + 4096 * period), (uint32_t)((buffer_address + 4096 * period) >> 32),
		              map_handle, audio_period_bytes, period, 0, 0, 0 };

	return apr_post(APR_SVC_ASM, STREAM_PORT, WRITE_TOKEN | period, ASM_DATA_CMD_WRITE_V2, write, sizeof(write));
}

/* The tone for `ms', period after period as the DSP gives them back; the amplifier started after the first ones come back. */
static bool
play(uint32_t ms, bool amplifier)
{
	uint64_t began, last_look, now;
	uint32_t sent = 0, done_before = written_done, looks = 0;
	bool ok = true, tone_over = false, amp_on = false;

	returned = 0;
	tone_at = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill(p);
	}
	began = last_look = mach_absolute_time();
	for (unsigned p = 0; p < PERIODS; p++) {
		if (!period_write(p)) {
			say("vayu-audio: 4: the write of period %u could not be sent\n", p);
			return false;
		}
		sent++;
	}
	i2c_quiet = true;
	for (;;) {
		uint32_t back = returned;
		uint64_t elapsed_ns;

		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now - began, &elapsed_ns);
		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
			for (unsigned p = 0; p < PERIODS && !tone_over; p++) {
				if (!(back & 1u << p)) {
					continue;
				}
				period_fill(p);
				if (!period_write(p)) {
					say("vayu-audio: 4: the write of period %u could not be sent\n", p);
					ok = false;
					tone_over = true;
					break;
				}
				sent++;
			}
		}
		if (amplifier && !amp_on && !tone_over && written_done - done_before >= 3) {
			crumb("4: the DSP takes the tone (%u periods back): the amplifier, powered up", written_done - done_before);
			amp_on = true;
			if (!amp_start(&amp_bottom) || (amp_ear_enabled && amp_ear.prepared && !amp_start(&amp_ear)) || !amp_healthy()) {
				ok = false;
				tone_over = true;
			}
		}
		if (!tone_over && (elapsed_ns >= ms * NSEC_PER_MSEC)) {
			tone_over = true;
			if (amp_on) {
				amp_stop(&amp_bottom);
				amp_stop(&amp_ear);
			}
		}
		if (tone_over && written_done - done_before >= sent) {
			break;
		}
		if (elapsed_ns > ms * NSEC_PER_MSEC + 2 * NSEC_PER_SEC) {
			say("vayu-audio: 4: THE DSP HAS NOT GIVEN EVERY PERIOD BACK 2 s after the end (%u of %u)\n",
			    written_done - done_before, sent);
			ok = false;
			break;
		}
		if (written_done == done_before && elapsed_ns > NSEC_PER_SEC) {
			say("vayu-audio: 4: THE DSP HAS GIVEN NO PERIOD BACK IN A SECOND\n");
			ok = false;
			break;
		}
		if (amp_on && amp_any_live()) {
			uint64_t since_ns;

			absolutetime_to_nanoseconds(now - last_look, &since_ns);
			if (since_ns >= 100 * NSEC_PER_MSEC) {
				last_look = now;
				looks++;
				if (!amp_healthy()) {
					ok = false;
					tone_over = true;
				}
			}
		}
		delay_for_interval(2, NSEC_PER_MSEC);
	}
	i2c_quiet = false;
	if (amp_any_live()) {
		amp_stop(&amp_bottom);
		amp_stop(&amp_ear);
	}
	{
		uint32_t done = written_done - done_before;
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		say("vayu-audio: 4: %u periods written, %u given back (%u with an error), %u underflows, in %llu ms: the DSP took %llu "
		    "frames a second%s\n", sent, done, write_errors, underflows, ns / NSEC_PER_MSEC,
		    ns ? (uint64_t)done * PERIOD_FRAMES * NSEC_PER_SEC / ns : 0,
		    amplifier ? "" : " (the amplifier off: nothing to hear)");
		if (amplifier) {
			say("vayu-audio: 4: the amplifier's faults looked at %u times while it played\n", looks);
		}
	}
	return ok;
}

/* ---- vayu_sound=4: what iOS plays (hakios.sound.c's sound=4 feeder, the amplifiers off) ---- */

/*
 * /dev/hakios-audio's writer (the audio server's real-time thread, or sound_test raw; hakios.audio.c)
 * puts frames into a ring through ios_sink() and never waits; the feeder (this step's thread) fills
 * each period the DSP gives back from the ring, and with silence when it is empty, so the stream never
 * stops while it runs. With rec_sound=N rec_sound_fed=1 the recording ("xl sound") has what was fed.
 * The amplifiers are not touched at this level: it shows that iOS's samples reach the DSP whole.
 */
#define RING_FRAMES             32768           /* 0.68 s; a power of two, the indices run on and wrap */

static int16_t ring[RING_FRAMES * 2];
static volatile uint32_t ring_head, ring_tail;
static uint64_t ios_frames, fed_frames, silent_frames;
static volatile uint32_t ios_peak, fed_peak;
/* The levels of the last second, for the feeder's per-second line (tester, 2026-10-25: music distorted when loud): what iOS
 * wrote, and what goes to the DSP after the guard; "full" counts samples at full scale (+-32767 or -32768). */
static volatile uint32_t sec_ios_peak, sec_ios_full, sec_out_peak, sec_out_full;
static volatile uint64_t last_sound;            /* mach_absolute_time() of the latest write that was not silence */
static bool guarded;                            /* vayu_sound=5: every period goes through hakios.guard.c */
#define SILENCE                 8               /* samples no larger than this are silence (as hakios.audio.c's) */

/*
 * vayu_sound_diag=1: the feeder's own numbers (tester, 2026-10-26: the speaker crackles while music plays).
 * Nothing here changes what is played; it answers the questions that "0 underflows" cannot: did the feeder
 * ever have less than a period in the ring (zeros written where sound should be), was the ring ever full
 * (frames dropped by the sink), and how long did a pass of the loop or a call into watch() take (the
 * amplifier's I2C runs on the feeder's thread). Default 0: the log lines stay as they were.
 */
static uint32_t diag;
static uint64_t sink_lost;                      /* frames ios_sink was given and the ring had no room for */
static uint64_t starved_periods, starved_frames;/* periods the ring could not fill, and the zeros written for them */
static uint32_t ring_low = ~0u, ring_high;      /* the ring's fill when a period came back: the least and the most */
static uint64_t feed_gap_max, watch_max;        /* ns: the longest pass of the feeder, and the longest watch() in it */
static uint32_t fade_steps = 1;                 /* vayu_audio_fade=0: the digital volume in one write, not 2 dB steps */

/* From the writer's thread, under hakios.audio.c's lock: never waits. */
static uint32_t
ios_sink(const int16_t *frames, uint32_t count)
{
	uint32_t head = ring_head, room = RING_FRAMES - (head - ring_tail), taken = count < room ? count : room;
	bool sound = false;

	for (uint32_t i = 0; i < taken; i++) {
		int16_t left = frames[2 * i], right = frames[2 * i + 1];
		uint32_t l = left < 0 ? (uint32_t)-(int32_t)left : (uint32_t)left, r = right < 0 ? (uint32_t)-(int32_t)right : (uint32_t)right;

		ring[2 * ((head + i) % RING_FRAMES)] = left;
		ring[2 * ((head + i) % RING_FRAMES) + 1] = right;
		sound |= l > SILENCE || r > SILENCE;
		if (l > ios_peak || r > ios_peak) {
			ios_peak = l > r ? l : r;
		}
		if (l > sec_ios_peak || r > sec_ios_peak) {
			sec_ios_peak = l > r ? l : r;
		}
		sec_ios_full += (l >= 32767) + (r >= 32767);
	}
	OSMemoryBarrier();
	ring_head = head + taken;
	ios_frames += taken;
	sink_lost += count - taken;
	if (sound) {
		last_sound = mach_absolute_time();
	}
	return taken;
}

/* dB under full scale of a peak, rounded down to 1 dB (96 for silence): integer only, as the kernel has no floating point */
static unsigned
under_full_scale(uint32_t peak)
{
	unsigned db = 0;
	uint64_t v = peak;

	if (peak == 0) {
		return 96;
	}
	while (v < 32767 && db < 96) {
		v = v * 1122 / 1000;                    /* (1 dB) */
		db++;
	}
	return db;
}

static void
period_fill_ios(unsigned period)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);
	uint32_t tail = ring_tail, waiting = ring_head - tail, n = waiting < PERIOD_FRAMES ? waiting : PERIOD_FRAMES;
	uint32_t out;

	if (waiting < PERIOD_FRAMES) {                  /* (the DSP gets zeros where iOS's sound should be) */
		starved_periods++;
		starved_frames += PERIOD_FRAMES - waiting;
	}
	if (waiting < ring_low) {
		ring_low = waiting;
	}
	if (waiting > ring_high) {
		ring_high = waiting;
	}
	if (audio_channels == 1) {
		/*
		 * vayu_bt_sco: the headset's call is one channel at the link's rate, so a period of iOS's own
		 * 48 kHz stereo is folded into it -- RATE/audio_rate frames averaged into each output sample,
		 * which is a box filter over exactly one output sample and loses nothing of the voice band. The
		 * guard is the speaker's (hakios.guard.c) and is not put in the headset's way.
		 */
		uint32_t decim = audio_rate != 0 ? RATE / audio_rate : 0;

		out = decim != 0 ? audio_period_frames : 0;
		for (uint32_t f = 0; f < out; f++) {
			int32_t sum = 0;
			uint32_t v;

			for (uint32_t k = 0; k < decim; k++) {
				uint32_t at = f * decim + k;

				if (at >= n) {
					continue;       /* (nothing written yet: silence, not the ring's old content) */
				}
				sum += (int32_t)ring[2 * ((tail + at) % RING_FRAMES)] + (int32_t)ring[2 * ((tail + at) % RING_FRAMES) + 1];
			}
			sum /= (int32_t)(2 * decim);
			samples[f] = (int16_t)(sum > 32767 ? 32767 : sum < -32768 ? -32768 : sum);
			v = samples[f] < 0 ? (uint32_t)-(int32_t)samples[f] : (uint32_t)samples[f];
			if (v > fed_peak) {
				fed_peak = v;
			}
			sec_out_peak = v > sec_out_peak ? v : sec_out_peak;
			sec_out_full += v >= 32767;
		}
	} else {
		for (uint32_t i = 0; i < n; i++) {
			int16_t left = ring[2 * ((tail + i) % RING_FRAMES)], right = ring[2 * ((tail + i) % RING_FRAMES) + 1];
			uint32_t l = left < 0 ? (uint32_t)-(int32_t)left : (uint32_t)left, r = right < 0 ? (uint32_t)-(int32_t)right : (uint32_t)right;

			samples[2 * i] = left;
			samples[2 * i + 1] = right;
			if (l > fed_peak || r > fed_peak) {
				fed_peak = l > r ? l : r;
			}
		}
		out = n;
	}
	for (uint32_t i = out; i < audio_period_frames; i++) {
		samples[audio_channels * i] = 0;
		if (audio_channels > 1) {
			samples[audio_channels * i + 1] = 0;
		}
	}
	OSMemoryBarrier();
	ring_tail = tail + n;
	fed_frames += n;
	silent_frames += PERIOD_FRAMES - n;
	if (guarded && audio_channels == 2) {
		hakios_guard_process(samples, PERIOD_FRAMES);  /* (silence too: its filter and averages go on) */
	}
	if (audio_channels == 2) {
		for (uint32_t i = 0; i < 2 * n; i++) {  /* (after the guard: what the DSP and the amplifier get) */
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			sec_out_peak = v > sec_out_peak ? v : sec_out_peak;
			sec_out_full += v >= 32767;
		}
	}
	if (out != 0 && hakios_audio_recording_fed()) {
		hakios_audio_record_fed(samples, out);
	}
	for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + audio_period_bytes; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
}

/*
 * vayu_sound=5: the watcher (hakios.sound.c's watch(), in the feeder's loop). The amplifier on while
 * there is sound -- started 100 ms after a write that is not silence comes, faded in through its digital
 * volume from -110 dB to the level, stopped (faded out, software shutdown) after three seconds of
 * silence -- at the level vayu_audio_dvc less iOS's volume (hakios_audio_volume(), in 2 dB steps), off
 * while iOS's volume is 0; its faults read every 100 ms (any: off for the rest of the run, SDZ low). The
 * guard (hakios.guard.c) reckons with the amplifier's level under Android's (DVC 0 dB): (55 - index) x 16
 * eighths of a dB. Unless vayu_audio_amp=1 (with vayu_audio_xnu_tlmm=1) the amplifier itself is never
 * spoken to: the watcher only says what it would do -- a run that needs nobody next to the phone.
 */
#define QUIET_BEFORE_OFF_NS     (3ull * NSEC_PER_SEC)

static uint64_t quiet_before_off = QUIET_BEFORE_OFF_NS; /* vayu_sound_quiet_ms; 0: the amplifier is never stopped */

static struct {
	bool amp;                       /* vayu_audio_amp=1: the amplifier is really driven */
	bool on, prepared, given_up, muted;
	uint32_t index, target, starts, changes, generation, below;
	uint64_t last_look;
} watcher;

/* The digital volume, one burst (page 2 and back), no readback: for the fade. */
static bool
amp_dvc(struct amp *a, uint32_t index)
{
	bool ok = register_write(a->addr, TAS_PAGE, 2) && register_write_burst(a->addr, TAS_DVC, dvc_table[index], 4);

	register_write(a->addr, TAS_PAGE, 0);
	return ok;
}

static uint32_t
watch_target(void)
{
	uint32_t steps = (watcher.below + 15) / 16;     /* iOS's attenuation, eighths of a dB, as 2 dB steps (rounded down in level) */

	return steps >= dvc_index ? 0 : dvc_index - steps;
}

static void
watch_level(uint32_t index)
{
	hakios_guard_attenuation((55 - index) * 16);
}

static void
watch_fade(uint32_t to)
{
	if (audio_route_jack && vayu_jack_keep()) {
		return;                         /* the dynamic route is on the headphones: the speaker amplifier is not ours to touch */
	}
	/*
	 * vayu_audio_fade=0: the same end state in one write of each chip instead of 2 dB steps. The steps cost
	 * about 2.5 ms each (three I2C transactions and 1 ms of sleep), so a fade from -110 dB to index 52 holds
	 * the feeder for ~130 ms -- most of the DSP's 8 x 20 ms queue. Default 1: unchanged.
	 */
	if (!fade_steps) {
		watcher.index = to;
		if (watcher.amp && amp_ear_enabled && amp_ear.live && amp_ear.prepared &&
		    !amp_dvc(&amp_ear, to < ear_dvc_index ? to : ear_dvc_index)) {
			say("vayu-audio: 5: the earpiece's volume write failed at index %u: the earpiece is shut down\n", to);
			amp_stop(&amp_ear);
		}
		if (watcher.amp && !amp_dvc(&amp_bottom, to)) {
			say("vayu-audio: 5: the volume write failed at index %u: the amplifier is given up on\n", to);
			watcher.given_up = true;
		}
		return;
	}
	while (watcher.index != to) {
		watcher.index += watcher.index < to ? 1 : -1;
		if (watcher.amp && amp_ear_enabled && amp_ear.live && amp_ear.prepared) {
			/* the earpiece follows the fade, never above its own index (a failed write: it is shut down) */
			if (!amp_dvc(&amp_ear, watcher.index < ear_dvc_index ? watcher.index : ear_dvc_index)) {
				say("vayu-audio: 5: the earpiece's fade write failed at index %u: the earpiece is shut down\n", watcher.index);
				amp_stop(&amp_ear);
			}
		}
		if (watcher.amp && !amp_dvc(&amp_bottom, watcher.index)) {
			say("vayu-audio: 5: the fade's volume write failed at index %u: the amplifier is given up on\n", watcher.index);
			watcher.given_up = true;
			return;
		}
		spin_us(1000);
	}
}

static void
watch_stop(const char *why, bool give_up)
{
	crumb("5: %s: the amplifier %s", why, watcher.amp ? "is faded out and shut down" : "WOULD be faded out and shut down");
	if (!(audio_route_jack && vayu_jack_keep()) && watcher.amp && watcher.prepared && !watcher.given_up) {
		watch_fade(0);
		register_write(amp_bottom.addr, TAS_POWER, TAS_POWER_OFF);
		if (amp_ear_enabled && amp_ear.live) {
			register_write(amp_ear.addr, TAS_POWER, TAS_POWER_OFF);
		}
	}
	if (give_up && watcher.amp) {
		if (!(audio_route_jack && vayu_jack_keep())) {
			amp_stop(&amp_bottom);
			amp_stop(&amp_ear);
		}
		watcher.given_up = true;
	}
	watcher.on = false;
}

/* The amplifier up, as a stream start (and the way back from the jack) brings it: prepared if needed, started, faded in. */
static bool
watch_amp_up(const char *why)
{
	if (audio_route_jack && vayu_jack_keep()) {
		return false;                   /* (the dynamic route is on the headphones: never touch the speaker amplifier) */
	}
	watcher.starts++;
	crumb("5: %s: the amplifier %s, faded in to index %u (%d dB)", why, watcher.amp ? "is started" : "WOULD be started",
	    watcher.target, 2 * (int)watcher.target - 110);
	if (watcher.amp) {
		if (!watcher.prepared) {
			uint32_t keep = dvc_index;

			dvc_index = 0;                  /* (set up at -110 dB, then faded in) */
			watcher.prepared = amp_prepare(&amp_bottom);
			dvc_index = keep;
			watcher.index = 0;
			if (watcher.prepared && amp_ear_enabled) {
				uint32_t ear_keep = ear_dvc_index;

				ear_dvc_index = 0;      /* (set up at -110 dB too, then faded in with the bottom speaker) */
				amp_prepare(&amp_ear);    /* a failure leaves the bottom speaker alone */
				ear_dvc_index = ear_keep;
			}
		}
		if (!watcher.prepared || !amp_start(&amp_bottom) || (amp_ear_enabled && amp_ear.prepared && !amp_start(&amp_ear)) ||
		    !amp_healthy()) {
			say("vayu-audio: 5: THE AMPLIFIER DID NOT START; iOS's sound goes on to the DSP, unheard\n");
			amp_stop(&amp_bottom);
			amp_stop(&amp_ear);
			watcher.given_up = true;
			return false;
		}
	}
	watcher.on = true;
	watch_fade(watcher.target);
	watch_level(watcher.target);
	watcher.last_look = mach_absolute_time();
	return true;
}

/* The watcher's "there is sound now" test (its stream-start condition), for the way back from the jack. */
static bool
watch_amp_may_start(void)
{
	uint64_t since_sound = 0;

	if (watcher.given_up || watcher.muted || last_sound == 0) {
		return false;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - last_sound, &since_sound);
	return since_sound < 100 * NSEC_PER_MSEC;
}

/*
 * vayu_audio2=1: iOS's own device sets its level on the volume control of its rings, and the watcher is to take it from
 * there instead of the plug-in's ioctl (/dev/hakios-audio, hakios.audio.c, which only the plug-in writes). The
 * generation counter is what the watcher compares, exactly as it compares the plug-in's, so a level set before the
 * stream began is taken when the stream begins. Written from the device's clock, read from the feeder's thread: the
 * words are atomic and a level taken one pass late is a level one pass late.
 */
static bool audio2_volume_asked;
static uint32_t audio2_volume_below, audio2_volume_muted, audio2_volume_generation;

static bool
audio2_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	if (!audio2_volume_asked) {
		return false;
	}
	*below = __atomic_load_n(&audio2_volume_below, __ATOMIC_RELAXED);
	*muted = __atomic_load_n(&audio2_volume_muted, __ATOMIC_RELAXED) != 0;
	*generation = __atomic_load_n(&audio2_volume_generation, __ATOMIC_ACQUIRE);
	return true;
}

void
vayu_audio2_volume(uint32_t below, bool muted)
{
	__atomic_store_n(&audio2_volume_below, below, __ATOMIC_RELAXED);
	__atomic_store_n(&audio2_volume_muted, muted ? 1u : 0u, __ATOMIC_RELAXED);
	__atomic_add_fetch(&audio2_volume_generation, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&audio2_volume_asked, true, __ATOMIC_RELEASE);
}

static void
watch(void)
{
	uint64_t now = mach_absolute_time(), since_sound = 0, since_look;
	uint32_t below = 0, generation = 0;
	bool muted = false;

	if (last_sound != 0) {
		absolutetime_to_nanoseconds(now - last_sound, &since_sound);
	}
	if (!audio2_volume(&below, &muted, &generation) && !hakios_audio_volume(&below, &muted, &generation)) {
		generation = watcher.generation;        /* (nobody has set a level: nothing to follow) */
	}
	if (generation != watcher.generation) {
		watcher.generation = generation;
		watcher.below = below;
		watcher.muted = muted;
		watcher.changes++;
		watcher.target = watch_target();
		say("vayu-audio: 5: iOS sets the volume: %s%u.%03u dB under the loudest: DVC index %u (%d dB)\n", muted ? "muted, " : "",
		    below / 8, below % 8 * 125, watcher.target, 2 * (int)watcher.target - 110);
		if (muted && watcher.on) {
			watch_stop("iOS's volume is 0", false);
		} else if (watcher.on && !watcher.given_up) {
			watch_fade(watcher.target);
			watch_level(watcher.target);
		}
	}
	if (!(audio_route_jack && vayu_jack_keep()) && !watcher.on && !watcher.given_up && !watcher.muted &&
	    last_sound != 0 && since_sound < 100 * NSEC_PER_MSEC) {
		ios_peak = 0;
		if (!watch_amp_up("iOS plays")) {
			return;
		}
	} else if (watcher.on && quiet_before_off != 0 && since_sound > quiet_before_off) {
		say("vayu-audio: 5: what iOS wrote while it was on peaked at %u%% of full scale (%u)\n", ios_peak * 100 / 32768, ios_peak);
		watch_stop("three seconds of silence", false);
	} else if (watcher.on && watcher.amp) {
		absolutetime_to_nanoseconds(now - watcher.last_look, &since_look);
		if (since_look >= 100 * NSEC_PER_MSEC) {
			watcher.last_look = now;
			if (!amp_healthy()) {
				watcher.on = false;
				watcher.given_up = true;
			}
		}
	}
}

/*
 * The route, make before break: the new port and path opened while the old one still plays, the session moved to the
 * new COPP, then only the old COPP and port taken down. A failure before the move goes back to the port still running;
 * after it, the new port is the one that runs and the old one is only a leak. `amp_was_on' is what the watcher had up
 * when the route left the speaker; the way back starts it exactly as a stream start would.
 */
static bool amp_was_on;

static bool
route_back_to_speaker(const char *why, uint32_t opened)
{
	if (opened != 0) {
		if (!adm_close(opened)) {
			say("vayu-audio: 5: route: (fallback) the new COPP %u did not close\n", opened);
		}
	}
	afe_port_stop(JACK_AFE_PORT);
	audio_route_jack = false;
	if (guarded) {
		hakios_guard_configure(true, speaker_gain);
	}
	say("vayu-audio: 5: route: guard gain %u/8 dB (speaker)\n", speaker_gain);
	if (amp_was_on) {
		bool up = false;

		if (watch_amp_may_start()) {
			up = watch_amp_up("the route falls back to the speaker");
		}
		amp_was_on = false;
		say("vayu-audio: 5: route: (fallback) the speaker amplifier %s\n", up ? "started again" :
		    watcher.given_up ? "did not come back; the watcher has given up on it" : "stays off (muted or no sound now)");
	}
	vayu_jack_set_route(0);
	port_id = PORT;
	if (mi2s_port_on) {
		say("vayu-audio: 5: route: (fallback) back to the speaker (%s); the headphones' port is down\n", why);
		return true;
	}
	say("vayu-audio: 5: route: (fallback) no port left (%s)\n", why);
	return false;
}

static bool
route_back_to_jack(const char *why, uint32_t opened)
{
	if (opened != 0) {
		if (!adm_close(opened)) {
			say("vayu-audio: 5: route: (fallback) the new COPP %u did not close\n", opened);
		}
	}
	afe_port_stop(PORT);
	audio_route_jack = true;
	vayu_jack_set_route(1);
	port_id = JACK_AFE_PORT;
	if (jack_port_on) {
		say("vayu-audio: 5: route: (fallback) back to the headphones (%s); the speaker's port is down\n", why);
		return true;
	}
	say("vayu-audio: 5: route: (fallback) no port left (%s)\n", why);
	return false;
}

static bool
route_switch(bool to_jack)
{
	uint32_t old_copp = copp, copp2 = 0;

	if (to_jack == audio_route_jack) {
		return to_jack ? jack_port_on : mi2s_port_on;
	}
	say("vayu-audio: 5: route: %s -> %s\n", audio_route_jack ? "headphones" : "speaker", to_jack ? "headphones" : "speaker");
	if (to_jack) {
		amp_was_on = watcher.on;
		if (amp_was_on) {
			watch_stop("the route goes to the headphones", false);
		}
		say("vayu-audio: 5: route: (a) the speaker amplifier %s\n", amp_was_on ? (watcher.amp ? "faded out and shut down" :
		    "would be faded out and shut down (not driven)") : "was not on");
		if (!afe_port_start_slimbus_rx()) {
			say("vayu-audio: 5: route: (b) the port 0x400c did not start\n");
			return route_back_to_speaker("the port 0x400c did not start", copp2);
		}
		say("vayu-audio: 5: route: (b) the port 0x400c: started (SLIMbus, the codec)\n");
		if (!adm_open(JACK_AFE_PORT, &copp2)) {
			say("vayu-audio: 5: route: (c) no device path to 0x400c\n");
			return route_back_to_speaker("no device path to 0x400c", copp2);
		}
		say("vayu-audio: 5: route: (c) a device path to 0x400c: COPP %u\n", copp2);
		if (!matrix_route(copp2)) {
			say("vayu-audio: 5: route: (d) session 1 did not take COPP %u\n", copp2);
			return route_back_to_speaker("the session did not take the new COPP", copp2);
		}
		say("vayu-audio: 5: route: (d) session 1 routed to COPP %u (headphones)\n", copp2);
		if (!adm_close(old_copp)) {
			say("vayu-audio: 5: route: (e) the old COPP %u did not close; it stays open, unused\n", old_copp);
		} else {
			say("vayu-audio: 5: route: (e) the old COPP %u closed\n", old_copp);
		}
		copp = copp2;
		copp_open = true;
		if (!afe_port_stop(PORT)) {
			say("vayu-audio: 5: route: (f) the port 0x1006 did not stop; it stays on, unrouted\n");
		} else {
			say("vayu-audio: 5: route: (f) the port 0x1006: stopped (MI2S)\n");
		}
		audio_route_jack = true;
		if (guarded) {
			hakios_guard_configure(true, jack_gain);
		}
		say("vayu-audio: 5: route: guard gain %u/8 dB (headphones)\n", jack_gain);
		vayu_jack_set_route(1);
		port_id = JACK_AFE_PORT;
		route_switches++;
		say("vayu-audio: 5: route: the headphones (AFE 0x400c), %u switches\n", route_switches);
		return true;
	}

	if (!afe_port_start_mi2s()) {
		say("vayu-audio: 5: route: (a) the port 0x1006 did not start\n");
		return route_back_to_jack("the port 0x1006 did not start", copp2);
	}
	say("vayu-audio: 5: route: (a) the port 0x1006: started (MI2S, the speaker)\n");
	if (!adm_open(PORT, &copp2)) {
		say("vayu-audio: 5: route: (b) no device path to 0x1006\n");
		return route_back_to_jack("no device path to 0x1006", copp2);
	}
	say("vayu-audio: 5: route: (b) a device path to 0x1006: COPP %u\n", copp2);
	if (!matrix_route(copp2)) {
		say("vayu-audio: 5: route: (c) session 1 did not take COPP %u\n", copp2);
		return route_back_to_jack("the session did not take the new COPP", copp2);
	}
	say("vayu-audio: 5: route: (c) session 1 routed to COPP %u (speaker)\n", copp2);
	if (!adm_close(old_copp)) {
		say("vayu-audio: 5: route: (d) the old COPP %u did not close; it stays open, unused\n", old_copp);
	} else {
		say("vayu-audio: 5: route: (d) the old COPP %u closed\n", old_copp);
	}
	copp = copp2;
	copp_open = true;
	if (!afe_port_stop(JACK_AFE_PORT)) {
		say("vayu-audio: 5: route: (e) the port 0x400c did not stop; it stays on, unrouted\n");
	} else {
		say("vayu-audio: 5: route: (e) the port 0x400c: stopped (the codec)\n");
	}
	audio_route_jack = false;
	if (guarded) {
		hakios_guard_configure(true, speaker_gain);
	}
	say("vayu-audio: 5: route: guard gain %u/8 dB (speaker)\n", speaker_gain);
	if (amp_was_on) {
		bool up = false;

		if (watch_amp_may_start()) {
			up = watch_amp_up("the route comes back to the speaker");
		}
		amp_was_on = false;
		say("vayu-audio: 5: route: (g) the speaker amplifier %s\n", up ? (watcher.amp ? "started again" :
		    "would be started again (not driven)") : watcher.given_up ? "did not come back; the watcher has given up on it" :
		    "stays off (muted or no sound now)");
	} else {
		say("vayu-audio: 5: route: (g) the speaker amplifier stays off (it was not on)\n");
	}
	vayu_jack_set_route(0);
	port_id = PORT;
	route_switches++;
	say("vayu-audio: 5: route: the speaker (AFE 0x1006), %u switches\n", route_switches);
	return true;
}

/* ---- vayu_bt_sco: the headset's call, its two AFE SLIMbus ports, and the capture's own wire ------- */

/*
 * reports/P/BT-SCO-AND-SMB5-SPEC.md, "BT SCO": on vayu the WCN's SCO audio is not carried over HCI but over
 * the codec's BT-FM SLIMbus channels -- the AFE's SLIMBUS_MULTI_CHAN_7 pair, 0x400e for what the controller
 * plays (SLIMbus channel 157 into its SCO RX, its PGD port 16) and 0x400f for what it captures (channel 161
 * out of its SCO TX, port 0), mono S16_LE at 8 kHz for CVSD and the companded links and at 16 kHz for mSBC.
 * bsd/dev/vayu_bt.c publishes which of the two a link asks for (sys/vayu_bt_audio.h: rate) once
 * vayu_bt_sco=1; nothing here parses a boot argument of its own.
 *
 * The playback keeps its ASM session (1), its mapped periods and its 20 ms cadence and changes two things:
 * the device path (a COPP to 0x400e instead of 0x1006 or 0x400c, make before break, as the jack's route does)
 * and the stream's format (mono at the link's rate), so one period is 320 bytes at 8 kHz and 640 at 16 kHz
 * instead of the 3840 of two 48 kHz channels. The feeder's ring stays iOS's: the 48 kHz stereo frames of a
 * period are folded into the link's mono ones by averaging 48000/rate of them -- one box filter per output
 * sample, no floating point, no state carried between periods.
 */
#define BT_SCO_RX_PORT          0x400Eu         /* AFE_PORT_ID_SLIMBUS_MULTI_CHAN_7_RX */
#define BT_SCO_TX_PORT          0x400Fu         /* AFE_PORT_ID_SLIMBUS_MULTI_CHAN_7_TX */
#define BT_SCO_RX_CHANNEL       157             /* the WCN's SCO RX (its PGD port 16) */
#define BT_SCO_TX_CHANNEL       161             /* the WCN's SCO TX (its PGD port 0) */
#define BT_SCO_SLIM_DEV         0               /* AFE_SLIMBUS_DEVICE_1: the codec's BT-FM side, as 0x400c's */

/* The stream's format: the channels and the rate that the AFE port it is routed to runs at. */
static bool
stream_format(uint32_t channels, uint32_t rate)
{
	struct {
		uint32_t size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) format = { 20, 0, 16, 0, 1, 0, { PCM_CHANNEL_FL, 0 } };
	char what[96];

	format.channels = (uint16_t)channels;
	format.rate = rate;
	if (channels > 1) {
		format.map[1] = PCM_CHANNEL_FR;
	}
	snprintf(what, sizeof(what), "the stream's format: %u channel(s) of 16 bits at %u Hz", (unsigned)channels,
	    (unsigned)rate);
	return command(what, APR_SVC_ASM, STREAM_PORT, ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &format, sizeof(format), 0);
}

/* The headset's playback port: SLIMbus, channel 157, mono, 16 bits at the link's rate. */
static bool
bt_sco_port_start(uint32_t rate)
{
	char what[112];
	struct afe_slimbus slim = { .minor = 1, .dev_id = BT_SCO_SLIM_DEV, .bit_width = 16, .data_format = 0,
		               .num_channels = 1, .shared_ch = { BT_SCO_RX_CHANNEL, 0 }, .sample_rate = 0 };
	uint16_t start[2] = { BT_SCO_RX_PORT, 0 };

	slim.sample_rate = rate;
	if (bt_sco_port_on) {
		return true;
	}
	snprintf(what, sizeof(what), "the port %#x: SLIMbus, channel %u, mono, 16 bits, %u Hz (the headset's "
	    "call)", BT_SCO_RX_PORT, (unsigned)BT_SCO_RX_CHANNEL, (unsigned)rate);
	if (!afe_port_param(what, BT_SCO_RX_PORT, AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_SLIMBUS_CONFIG,
	    &slim, sizeof(slim))) {
		return false;
	}
	snprintf(what, sizeof(what), "the port %#x, started (the headset's call)", BT_SCO_RX_PORT);
	bt_sco_port_on = command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0);
	return bt_sco_port_on;
}

static bool
bt_sco_port_stop(void)
{
	uint16_t stop[2] = { BT_SCO_RX_PORT, 0 };
	bool ok;

	if (!bt_sco_port_on) {
		return true;
	}
	ok = command("the port 0x400e, stopped (the headset's call is over)", APR_SVC_AFE, 0,
	    AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0);
	if (ok) {
		bt_sco_port_on = false;
	}
	return ok;
}

/* The stream's one period at `rate': 20 ms of one 16-bit channel. */
static void
bt_sco_period(uint32_t rate)
{
	audio_rate = rate;
	audio_channels = 1;
	audio_period_frames = rate / 50;
	audio_period_bytes = 2 * audio_period_frames;
}

/*
 * On, make before break, as the jack's route: the port, a device path to it, the stream's own format, the
 * session moved to that COPP, and only then the port that played before taken down. A failure before the
 * move leaves the stream where it was -- on the port that is still running.
 */
static void
bt_sco_route_on(uint32_t rate)
{
	uint32_t old_copp = copp, copp2 = 0;
	bool jack_was = audio_route_jack;

	if (bt_sco_given_up) {
		return;                         /* (the link stays on the phone's path until it ends) */
	}
	if (audio_route_bt) {
		if (bt_sco_rate == rate) {
			return;
		}
		/* the same link at another rate: the format follows, the route stays */
		if (stream_format(1, rate)) {
			bt_sco_period(rate);
			bt_sco_rate = rate;
			say("vayu-audio: sco: the link now asks for %u Hz\n", rate);
		}
		return;
	}
	say("vayu-audio: sco: the headset's call: %u Hz, mono, the port %#x\n", rate, BT_SCO_RX_PORT);
	if (!bt_sco_port_start(rate)) {
		say("vayu-audio: sco: the port 0x400e did not start: the call stays on the phone's path\n");
		bt_sco_given_up = true;
		return;
	}
	if (!adm_open(BT_SCO_RX_PORT, &copp2)) {
		say("vayu-audio: sco: no device path to 0x400e\n");
		bt_sco_port_stop();
		bt_sco_given_up = true;
		return;
	}
	if (!stream_format(1, rate)) {
		say("vayu-audio: sco: the stream did not take the call's format\n");
		adm_close_sure(copp2);
		bt_sco_port_stop();
		bt_sco_given_up = true;
		return;
	}
	if (!matrix_route(copp2)) {
		say("vayu-audio: sco: session 1 did not take COPP %u\n", copp2);
		adm_close_sure(copp2);
		bt_sco_port_stop();
		bt_sco_given_up = true;
		return;
	}
	copp = copp2;
	copp_open = true;
	bt_sco_period(rate);
	bt_sco_rate = rate;
	audio_route_bt = true;
	if (!adm_close_sure(old_copp)) {
		say("vayu-audio: sco: the old COPP %u did not close; it stays open, unused\n", old_copp);
	}
	if (!afe_port_stop(jack_was ? JACK_AFE_PORT : PORT)) {
		say("vayu-audio: sco: the port %#x did not stop; it stays on, unrouted\n",
		    jack_was ? JACK_AFE_PORT : PORT);
	}
	port_id = BT_SCO_RX_PORT;
	audio_route_jack = false;
	route_switches++;
	say("vayu-audio: sco: the call is the route (AFE 0x400e, %u Hz mono); %u switches\n", rate,
	    route_switches);
}

/* Off: the stream's format and then the port, the COPP and the route the jack and the watcher want. */
static void
bt_sco_route_off(void)
{
	bool jack_wanted;

	if (!audio_route_bt) {
		return;
	}
	jack_wanted = vayu_jack_keep() && vayu_jack_state() == 1;
	say("vayu-audio: sco: the headset's link is gone: the stream goes back to the %s\n",
	    jack_wanted ? "headphones" : "speaker");
	if (!stream_format(2, RATE)) {
		say("vayu-audio: sco: the stream did not take 48 kHz stereo again\n");
	}
	audio_rate = RATE;
	audio_channels = 2;
	audio_period_frames = PERIOD_FRAMES;
	audio_period_bytes = PERIOD_BYTES;
	audio_route_bt = false;
	bt_sco_rate = 0;
	port_id = PORT;
	/*
	 * route_switch() does the work either way: the state it starts from is the one it is not going to, so
	 * its early return cannot hide the move, and the port it stops on the way is one the call's route left
	 * down already.
	 */
	audio_route_jack = !jack_wanted;
	if (!route_switch(jack_wanted)) {
		say("vayu-audio: sco: no port took the stream back\n");
	}
	bt_sco_port_stop();
}

/* Once per 100 ms of the feeder: the link's state, and the route follows it. */
static void
bt_sco_follow(void)
{
	uint64_t since;
	struct vayu_bt_audio_state state;
	bool live;

	if (last_bt_look == 0) {
		last_bt_look = mach_absolute_time();
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - last_bt_look, &since);
	if (since < 100 * NSEC_PER_MSEC) {
		return;
	}
	last_bt_look = mach_absolute_time();
	live = vayu_bt_audio_state(&state) && state.route == VAYU_BT_AUDIO_SCO && state.rate != 0;
	if (!live) {
		bt_sco_given_up = false;        /* (a new link is tried again) */
		bt_sco_route_off();
		return;
	}
	bt_sco_route_on(state.rate);
}

/* The longer of a duration and *most, in nanoseconds: the feeder's own timings (vayu_sound_diag). */
static void
longest(uint64_t duration, uint64_t *most)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(duration, &ns);
	if (ns > *most) {
		*most = ns;
	}
}

/*
 * vayu_sound_keep=1 (sound_on_demand(), by the audio thread): the feeder as one session of many. While no session
 * runs, the ring takes what iOS writes from its first sound on (listen_sink()), so that the first sound of a
 * session is not lost while the port and the stream come up; the session ends after feed_idle_ns with nothing
 * but silence from iOS, or when the call's path wants the ports (sound_yield()). Off (all zero), feed() is as it was.
 */
static bool feed_keep_ring;                     /* the ring is not emptied at the start: listen_sink() filled it */
static uint64_t feed_idle_ns;                   /* non-zero: the session ends after this long without sound */
static bool sound_amp_banned;                   /* a session's watcher gave up on the amplifier: no later one drives it */
static bool sound_yield(void);                  /* the call's path (vayu_call_audio=1) is up or asked for */

static bool
feed(uint32_t secs)
{
	uint64_t began = mach_absolute_time(), last_report = began, last_level = began, last_route = began, last_switch = began, last_pass = began, ns;
	uint32_t sent = 0, done_before = written_done, said = feed_quiet ? 120 : 0, levels_said = feed_quiet ? 600 : 0;
	uint32_t limited_before = hakios_guard_limited();
	bool ok = true;

	if (!feed_keep_ring) {
		ring_head = ring_tail = 0;
	}
	ios_frames = fed_frames = silent_frames = 0;
	ios_peak = fed_peak = 0;
	sec_ios_peak = sec_ios_full = sec_out_peak = sec_out_full = 0;
	sink_lost = starved_periods = starved_frames = 0;
	ring_low = ~0u;
	ring_high = 0;
	feed_gap_max = watch_max = 0;
	returned = 0;
	hakios_audio_set_sink("the bottom speaker's stream (the audio DSP, vayu_audio.c; amplifiers off)", ios_sink);
	crumb("4: the feeder runs for %u s: /dev/hakios-audio -> ring -> ASM periods (amplifiers off)", secs);
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill_ios(p);
		if (!period_write(p)) {
			ok = false;
			break;
		}
		sent++;
	}
	starved_periods = starved_frames = 0;           /* (the ring starts empty: those first periods are silence on purpose) */
	ring_low = ~0u;
	ring_high = 0;
	while (ok) {
		uint32_t back = returned;

		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
			for (unsigned p = 0; p < PERIODS; p++) {
				if (!(back & 1u << p)) {
					continue;
				}
				period_fill_ios(p);
				if (!period_write(p)) {
					say("vayu-audio: 4: the write of period %u could not be sent\n", p);
					ok = false;
					break;
				}
				sent++;
			}
		}
		if (guarded) {
			uint64_t began_watch = mach_absolute_time();

			watch();
			if (diag) {
				longest(mach_absolute_time() - began_watch, &watch_max);
			}
		}
		bt_sco_follow();                /* (vayu_bt_sco=0: one false query every 100 ms, nothing else) */
		if (!audio_route_bt && guarded && vayu_jack_keep()) {
			uint64_t since_route;

			absolutetime_to_nanoseconds(mach_absolute_time() - last_route, &since_route);
			if (since_route >= 100 * NSEC_PER_MSEC) {
				bool wanted = vayu_jack_plugged();

				last_route = mach_absolute_time();
				if (wanted != audio_route_jack) {
					uint64_t since_switch;

					absolutetime_to_nanoseconds(last_route - last_switch, &since_switch);
					if (since_switch >= 500 * NSEC_PER_MSEC) {        /* (on top of the MBHC's 100 ms) */
						last_switch = last_route;
						if (!route_switch(wanted)) {
							say("vayu-audio: 5: route: no port is left to feed; the feeder stops\n");
							ok = false;
							break;
						}
					}
				}
			}
		}
		if (ns >= (uint64_t)secs * NSEC_PER_SEC) {
			break;
		}
		if (feed_idle_ns != 0) {
			uint64_t sound_at = last_sound > began ? last_sound : began, quiet;

			absolutetime_to_nanoseconds(mach_absolute_time() - sound_at, &quiet);
			if (quiet >= feed_idle_ns) {
				say("vayu-audio: keep: the session ends after %llu ms without sound\n", quiet / NSEC_PER_MSEC);
				break;
			}
			if (sound_yield()) {
				say("vayu-audio: keep: the session ends: the call's path wants the ports\n");
				break;
			}
		}
		if (written_done == done_before && ns > NSEC_PER_SEC) {
			say("vayu-audio: 4: THE DSP HAS GIVEN NO PERIOD BACK IN A SECOND\n");
			ok = false;
			break;
		}
		{
			uint64_t since_level;

			absolutetime_to_nanoseconds(mach_absolute_time() - last_level, &since_level);
			if (since_level >= NSEC_PER_SEC) {
				uint32_t ip = sec_ios_peak, iff = sec_ios_full, op = sec_out_peak, of = sec_out_full;
				uint32_t limited = guarded ? hakios_guard_limited() : 0, lim_sec = limited - limited_before;

				limited_before = limited;

				last_level = mach_absolute_time();
				sec_ios_peak = sec_ios_full = sec_out_peak = sec_out_full = 0;
				/* every second with sound for the first 10 minutes of sound, then every 10th; silence is not said */
				if (ip > SILENCE && (levels_said < 600 || levels_said % 10 == 0) && ++levels_said) {
					say("vayu-audio: 4: level +%llu s: iOS peak %u (-%u dBFS), %u at full scale; to the DSP peak %u (-%u dBFS), "
					    "%u at full scale; the guard's peak limiter in %u frames (%u%%); amplifier DVC index %u\n", ns / NSEC_PER_SEC, ip,
					    under_full_scale(ip), iff, op, under_full_scale(op), of, lim_sec, lim_sec / 480, watcher.index);
				} else if (ip > SILENCE) {
					levels_said++;
				}
			}
		}
		{
			uint64_t since;

			absolutetime_to_nanoseconds(mach_absolute_time() - last_report, &since);
			if (since >= (said < 120 ? 5 : 60) * NSEC_PER_SEC && ++said) {        /* (every 5 s for 10 min, then every minute: the whole run) */
				last_report = mach_absolute_time();
				say("vayu-audio: 4: feeder +%llu s: iOS wrote %llu frames (peak %u), fed %llu, silence %llu frames; DSP gave back %u of "
				    "%u periods, %u underflows, %u errors, route %s, %u switches\n", ns / NSEC_PER_SEC, ios_frames, ios_peak,
				    fed_frames, silent_frames, written_done - done_before, sent, underflows, write_errors,
				    audio_route_bt ? "a headset's call (AFE 0x400e)" : audio_route_jack ? "headphones" : "speaker",
				    route_switches);
				if (diag) {
					say("vayu-audio: 4: diag +%llu s: the ring %u..%u frames at a refill; %llu periods short (%llu frames of zeros); %llu "
					    "frames dropped (the ring full); the feeder's longest pass %llu ms, watch() %llu ms\n", ns / NSEC_PER_SEC,
					    ring_low == ~0u ? 0 : ring_low, ring_high, starved_periods, starved_frames, sink_lost,
					    feed_gap_max / NSEC_PER_MSEC, watch_max / NSEC_PER_MSEC);
				}
			}
		}
		if (diag) {
			uint64_t now = mach_absolute_time();

			longest(now - last_pass, &feed_gap_max);        /* (a pass ends here: a stall shows up in this, not in watch()) */
			last_pass = now;
		}
		delay_for_interval(2, NSEC_PER_MSEC);
	}
	if (guarded) {
		struct hakios_guard_report report;

		if (watcher.on) {
			watch_stop("the feeder ends", false);
		}
		hakios_guard_take_report(&report);
		hakios_guard_attenuation(HAKIOS_GUARD_SILENT);
		say("vayu-audio: 5: the watcher: the amplifier %s %u times, iOS set the volume %u times%s; the guard: %u blocks, held down "
		    "%u/%u/%u (0.2 s/3 s/60 s averages), peak limiter in %u frames, peak in %u out %u\n", watcher.amp ? "started" :
		    "would have started", watcher.starts, watcher.changes, watcher.given_up ? ", then given up on" : "", report.blocks,
		    report.rms_blocks, report.fast_blocks, report.slow_blocks, report.limited_frames, report.peak_in, report.peak_out);
	}
	hakios_audio_set_sink("nothing", NULL);
	for (unsigned ms = 0; ms < 2000 && written_done - done_before < sent; ms += 2) {
		delay_for_interval(2, NSEC_PER_MSEC);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
	say("vayu-audio: 4: feeder over after %llu ms: iOS wrote %llu frames (peak %u), fed %llu (peak %u), silence %llu; %u periods written, "
	    "%u given back (%u with an error), %u underflows: the DSP took %llu frames a second\n", ns / NSEC_PER_MSEC, ios_frames,
	    ios_peak, fed_frames, fed_peak, silent_frames, sent, written_done - done_before, write_errors, underflows,
	    ns ? (uint64_t)(written_done - done_before) * PERIOD_FRAMES * NSEC_PER_SEC / ns : 0);
	if (diag) {
		say("vayu-audio: 4: diag: the ring %u..%u frames at a refill; %llu periods short (%llu frames of zeros); %llu frames dropped (the "
		    "ring full); the feeder's longest pass %llu ms, watch() %llu ms\n", ring_low == ~0u ? 0 : ring_low, ring_high,
		    starved_periods, starved_frames, sink_lost, feed_gap_max / NSEC_PER_MSEC, watch_max / NSEC_PER_MSEC);
	}
	return ok;
}

/* ---- vayu_sound=6: the handset microphones, 3 s, levels per channel (MIC_TX.md 4 and 5) --------------- */

static uint32_t
isqrt64(uint64_t value)                 /* no floating point: integer square root, one bit at a time */
{
	uint64_t root = 0, bit = 1ull << 62;

	while (bit > value) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (value >= root + bit) {
			value -= root + bit;
			root = (root >> 1) + bit;
		} else {
			root >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)root;
}

/* The memory the capture's periods live in: its own when vayu_mic has one, the playback's for the boot test. */
static vm_offset_t
mic_memory(void)
{
	return mic_buf != 0 ? mic_buf : buffer;
}

static uint64_t
mic_address(void)
{
	return mic_buf != 0 ? mic_buf_address : buffer_address;
}

/*
 * The buffer and the DSP's view of it, as the playback path sets them up (space_find, buffer, space_on). The
 * capture's own 32 KB (mic_buf) is mapped in the second region of the playback's mapping (AUDIO_ADDRESSES +
 * BUFFER_BYTES) so that both can run at once; without vayu_mic the boot test uses the playback's buffer, as it
 * always has.
 */
static bool
mic_buffer(void)
{
	bool ok;

	if ((mic_ios || audio2) && mic_buf == 0) {
		say("vayu-audio: mic: there is no capture buffer: vayu_mic=1 and vayu_audio2=1 cannot run\n");
		return false;
	}
	if (buffer == 0 && kmem_alloc(kernel_map, &buffer, BUFFER_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		buffer = 0;
		say("vayu-audio: mic: no memory for the playback's 32 KB\n");
		return false;
	}
	hakios_smmu_lock();
	ok = space_ensure();
	hakios_smmu_unlock();
	if (!ok) {
		return false;
	}
	buffer_address = space.passed ? (kvtophys(buffer) | AUDIO_STREAM_BITS) : (AUDIO_ADDRESSES | AUDIO_STREAM_BITS);
	if (mic_buf != 0) {
		mic_buf_address = space.passed ? (kvtophys(mic_buf) | AUDIO_STREAM_BITS) :
		    ((AUDIO_ADDRESSES + BUFFER_BYTES) | AUDIO_STREAM_BITS);
	}
	if (mic_ios || audio2) {
		mic_space_held = true;
	}
	return true;
}

/* AFE SLIMBUS_0_TX: 0x4001, the codec's TX7 and TX8 as channels 135 and 136 (msm-dai-q6-v2.c:2606-2641). */
static bool
mic_afe_on(void)
{
	char what[112];
	struct afe_slimbus slim = { .minor = 1, .dev_id = 0 /* AFE_SLIMBUS_DEVICE_1 */, .bit_width = 16,
		               .data_format = 0, .num_channels = 0, .shared_ch = { 0, 0 }, .sample_rate = 0 };
	uint16_t start[2] = { mic_port_id, 0 };

	slim.num_channels = (uint16_t)mic_wire_channels;
	slim.shared_ch[0] = mic_channels[0];
	slim.shared_ch[1] = mic_channels[1];
	slim.sample_rate = mic_wire_rate;

	/*
	 * R18: the re-initialised capture starts the port from nothing. mic_off() has already stopped it,
	 * so this only fires when one is still on (a bring-up that failed half way, or a caller that did
	 * not take the path down): stop it, give the DSP a moment, and let the configure/start below make a
	 * fresh instance. The stop is one command with apr_ask's 1000 ms bound; nothing here waits on a
	 * loop. vayu_mic_cold=0 restores the TEST12 behaviour (no stop before the start) for an A/B.
	 */
	if (mic_cold_start && mic_port_on) {
		mic_say("the port %#x is still on: stopped, waited for, configured and started again\n", mic_port_id);
		if (!mic_step_command("the port, stopped before it is started again", APR_SVC_AFE, 0,
		    AFE_PORT_CMD_DEVICE_STOP, start, sizeof(start), 0)) {
			mic_say("the stop before the restart did not take: the start is tried anyway\n");
		}
		mic_port_on = false;
		delay_for_interval(5, NSEC_PER_MSEC);
	}
	snprintf(what, sizeof(what), "the port %#x: SLIMbus, %u channel(s) %u/%u, 16 bits, %u Hz", mic_port_id,
	    (unsigned)mic_wire_channels, (unsigned)mic_channels[0], (unsigned)mic_channels[1],
	    (unsigned)mic_wire_rate);
	if (!mic_step_afe_port_param(what, mic_port_id, AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_SLIMBUS_CONFIG,
	    &slim, sizeof(slim))) {
		return false;
	}
	snprintf(what, sizeof(what), "the port %#x, started", mic_port_id);
	mic_port_on = mic_step_command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0);
	if (!mic_port_on) {
		return false;
	}
	/*
	 * The command answers when the port's own DMA/FIFO is up; the SLIMbus RX block behind it joins the
	 * frame a moment later. Nothing consumes the port before the ASM stream is opened below, but a fixed
	 * wait makes the join certain even if that order ever changes.
	 */
	delay_for_interval(10, NSEC_PER_MSEC);
	return true;
}

/* ASM: our periods mapped, session 2 opened for reading as 2 channels of 16-bit PCM at 48 kHz. */
static bool
mic_asm_on(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property, low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, (uint32_t)mic_address(), (uint32_t)(mic_address() >> 32),
		                          BUFFER_BYTES };
	struct {
		uint32_t mode, endpoint, topology, format;
		uint16_t bits, reserved;
	} __attribute__((packed)) reading = { 0, 0 /* ASM_END_POINT_DEVICE_MATRIX */, ASM_TOPOLOGY_NONE,
		                                ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2, 16, 0 };
	struct {
		uint32_t param, size, frames_per_buffer, block_size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) encoder = { ASM_PARAM_ID_ENCDEC_ENC_CFG_BLK_V2, 28, 0, 20, 0, 16, 0, 1, 0,
		                               { PCM_CHANNEL_FL, 0 } };
	uint32_t found_handle = 0;

	encoder.channels = (uint16_t)mic_wire_channels;
	encoder.rate = mic_wire_rate;
	if (mic_wire_channels > 1) {
		encoder.map[1] = PCM_CHANNEL_FR;
	}

	if (!mic_step_command_words("our periods, mapped for the DSP (the microphones)", APR_SVC_ASM, 0,
	    ASM_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map), ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &found_handle, NULL)) {
		return false;
	}
	mic_mapped = true;
	mic_map_handle = found_handle;
	say("vayu-audio: %s: our %u KB at %#llx are the DSP's handle %#x (the microphones)\n", mic_tag(), BUFFER_BYTES / 1024,
	    mic_address(), mic_map_handle);
	if (!mic_step_command("the stream (session 2), opened for reading: the capture's channels, no processing",
	    APR_SVC_ASM, MIC_STREAM_PORT, ASM_STREAM_CMD_OPEN_READ_V3, &reading, sizeof(reading), 0)) {
		return false;
	}
	mic_stream_open = true;
	return mic_step_command("the stream's format: the capture's channels and rate", APR_SVC_ASM, MIC_STREAM_PORT,
	           ASM_STREAM_CMD_SET_ENCDEC_PARAM, &encoder, sizeof(encoder), 0);
}

/*
 * Session 2 to the capture's device path on the AUDIO_TX matrix. Its own step because the re-arm says it
 * again: a capture that reads exact zeros can be the route as much as the port (the DSP fills the read
 * buffer with silence and reports a full period either way), and this is the cheapest of the three to
 * rebuild (the codec's SLIMbus part, the AFE port, the route).
 */
static bool
mic_route(void)
{
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_TX, 1, MIC_SESSION, 1, { 0, 0 } };

	route.copp[0] = (uint16_t)mic_copp;
	return mic_step_command("session 2 routed to the device path (the microphones)", APR_SVC_ADM, 0,
	           ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route), 0);
}

/* ADM: a live-recording device path from the capture's port, routed to session 2 on the AUDIO_TX matrix. */
static bool
mic_adm_on(void)
{
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_LIVE_RECORDING, mic_port_id, 0xffff, ADM_TOPOLOGY_NONE, 0, 16, 0,
		                           { PCM_CHANNEL_FL, 0 } };
	uint32_t status = 0, copp = 0;

	open.channels = (uint16_t)mic_wire_channels;
	open.rate = mic_wire_rate;
	if (mic_wire_channels > 1) {
		open.map[1] = PCM_CHANNEL_FR;
	}

	/*
	 * (R18: the APR port of the open is the capture's port as well; R17 changed the endpoint in the
	 * payload but left the header at 0x4001, which would confound a vayu_mic_port=0x4002 run.)
	 */
	if (!mic_step_command_words("a device path from the port: live recording, no processing, the capture's channels",
	    APR_SVC_ADM, mic_port_id, ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), ADM_CMDRSP_DEVICE_OPEN_V5, &status, &copp)) {
		return false;
	}
	if (status != 0) {
		say("vayu-audio: %s: the device path: REFUSED: %s\n", mic_tag(), dsp_error(status));
		return false;
	}
	mic_copp_open = true;
	mic_copp = copp & 0xffff;
	say("vayu-audio: %s: the device path is open: COPP %u\n", mic_tag(), mic_copp);
	return mic_route();
}

static bool
mic_run(void)
{
	uint32_t run[3] = { 0, 0, 0 };

	return mic_step_command("the session (session 2), run", APR_SVC_ASM, MIC_STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run,
	    sizeof(run), 0);
}

/* One 20 ms period: its own 4096-byte page, the DSP address mapped above, not waited for. */
static bool
mic_read(uint32_t period)
{
	uint64_t address = mic_address() + (uint64_t)4096 * period;
	uint32_t read[5] = { (uint32_t)address, (uint32_t)(address >> 32), mic_map_handle, MIC_PERIOD_BYTES, period };
	uint32_t token = MIC_READ_TOKEN | ((mic_generation & MIC_READ_GEN_MASK) << MIC_READ_GEN_SHIFT) |
	    (period & MIC_READ_PERIOD_MASK);

	if (!mic_words_once) {
		/* (the words as the DSP gets them: the next run must prove address, handle and size, not assume them) */
		mic_words_once = 1;
		mic_say("the read command's words (opcode %#x): address %#x %#x, map handle %#x, size %u, seq %u; the "
		    "capture's base %#llx, the buffer %#lx\n", ASM_DATA_CMD_READ_V2, read[0], read[1], read[2], read[3],
		    read[4], mic_address(), (unsigned long)mic_memory());
	}
	return apr_post(APR_SVC_ASM, MIC_STREAM_PORT, token, ASM_DATA_CMD_READ_V2, read, sizeof(read));
}

/* The reads, the levels of each second, and the overall peaks. */
static bool
mic_listen(uint32_t secs)
{
	uint64_t began = mach_absolute_time(), last_event = began, last_data = began, squares[2] = { 0, 0 };
	uint32_t seconds = 0, periods = 0, frames = 0, peaks[2] = { 0, 0 }, all_peaks[2] = { 0, 0 }, seen = 0;
	bool samples_said = false, ok = true;

	mic_read_ready = 0;
	mic_reads_done = 0;
	mic_read_errors = 0;
	mic_seconds = 0;
	mic_peaks[0] = mic_peaks[1] = 0;
	for (unsigned p = 0; p < MIC_PERIODS; p++) {
		mic_read_sizes[p] = 0;
	}
	for (unsigned p = 0; p < MIC_PERIODS; p++) {
		if (!mic_read(p)) {
			mic_say("a read of 20 ms could not be given to the DSP (period %u)\n", p);
			return false;
		}
	}
	mic_say("reading: %u reads of 20 ms (3840 bytes, one page each), for %u s\n", MIC_PERIODS, secs);
	for (;;) {
		uint64_t now = mach_absolute_time(), since_event, since_data, elapsed;
		uint32_t done = mic_reads_done;

		if (done != seen) {
			seen = done;
			last_event = now;
		}
		absolutetime_to_nanoseconds(now - last_event, &since_event);
		absolutetime_to_nanoseconds(now - last_data, &since_data);
		if (since_event >= 500 * NSEC_PER_MSEC || since_data >= 500 * NSEC_PER_MSEC) {
			mic_say("NO DATA FROM THE DSP (%llu ms without a read done, %llu ms without samples)\n",
			    since_event / NSEC_PER_MSEC, since_data / NSEC_PER_MSEC);
			ok = false;
			break;
		}
		absolutetime_to_nanoseconds(now - began, &elapsed);
		if (elapsed >= ((uint64_t)secs + 2) * NSEC_PER_SEC) {       /* (one period lost must not hang the thread) */
			mic_say("the reading stops: %u s of data in %llu ms (wanted %u s)\n", seconds,
			    elapsed / NSEC_PER_MSEC, secs);
			ok = false;
			break;
		}
		for (unsigned p = 0; p < MIC_PERIODS && ok; p++) {
			uint32_t size, got;

			if (!(mic_read_ready & (1u << p))) {
				continue;
			}
			OSBitAndAtomic(~(1u << p), &mic_read_ready);
			size = mic_read_sizes[p];
			{
				int16_t *samples = (int16_t *)(mic_memory() + 4096 * p);

				/*
				 * The bytes the DSP wrote, not the whole page: a short period's tail is not ours to
				 * throw away or to read (test10's READ_DONE carries the size in word 4; see
				 * MIC_READDONE_SIZE).
				 */
				__asm__ volatile ("dsb sy");
				for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + ((size + 63) & ~63u);
				    line += 64) {
					__asm__ volatile ("dc ivac, %0" : : "r" (line));
				}
				__asm__ volatile ("dsb sy");
				got = size / 4;                  /* 2 channels of 16 bits a frame */
				got = got > MIC_PERIOD_FRAMES ? MIC_PERIOD_FRAMES : got;
				if (got != 0) {
					if (!samples_said) {
						char line[80];
						int at = 0;
						uint32_t n = got * 2 < 8 ? got * 2 : 8;

						for (uint32_t i = 0; i < n && at < (int)sizeof(line) - 6; i++) {
							at += snprintf(line + at, sizeof(line) - (size_t)at, "%s%04x", i ? " " : "",
							    (unsigned)(uint16_t)samples[i]);
						}
						samples_said = true;
						mic_say("the first period's first %u samples: %s\n", n, line);
					}
					for (uint32_t i = 0; i < got; i++) {
						int32_t l = samples[2 * i], r = samples[2 * i + 1];
						uint32_t al = l < 0 ? (uint32_t)-l : (uint32_t)l;
						uint32_t ar = r < 0 ? (uint32_t)-r : (uint32_t)r;

						squares[0] += (uint64_t)((int64_t)l * l);
						squares[1] += (uint64_t)((int64_t)r * r);
						peaks[0] = al > peaks[0] ? al : peaks[0];
						peaks[1] = ar > peaks[1] ? ar : peaks[1];
						all_peaks[0] = al > all_peaks[0] ? al : all_peaks[0];
						all_peaks[1] = ar > all_peaks[1] ? ar : all_peaks[1];
					}
					frames += got;
					last_data = now;
				}
			}
			periods++;
			if (!mic_read(p)) {
				mic_say("the read of period %u could not be given back to the DSP\n", p);
				ok = false;
			}
		}
		if (!ok) {
			break;
		}
		if (frames >= RATE) {
			uint32_t rms[2];

			rms[0] = isqrt64(squares[0] / frames);
			rms[1] = isqrt64(squares[1] / frames);
			seconds++;
			mic_say("+%us mic L(ch135, AMIC3/DEC7) peak %d rms %d, R(ch136, AMIC1/DEC8) peak %d rms %d, "
			    "%u periods, %u errors\n", seconds, (int)peaks[0], (int)rms[0], (int)peaks[1], (int)rms[1], periods,
			    mic_read_errors);
			frames = 0;
			periods = 0;
			peaks[0] = peaks[1] = 0;
			squares[0] = squares[1] = 0;
			if (seconds >= secs) {
				break;
			}
		}
		delay_for_interval(2, NSEC_PER_MSEC);
	}
	mic_seconds = seconds;
	mic_peaks[0] = all_peaks[0];
	mic_peaks[1] = all_peaks[1];
	return ok && seconds >= secs;
}

/* Everything the microphones' path took down, in reverse; idempotent. */
static void
mic_off(void)
{
	uint32_t handle = mic_map_handle;
	uint16_t stop[2] = { mic_port_id, 0 };
	/*
	 * R18: the DSP's part of the teardown stops as soon as one of ITS commands goes unanswered (a
	 * timeout sets mic_dsp_gone, any answer clears it): the session, the device path and the port die
	 * with the DSP, and the loader resets it a few lines after this. The codec's own part below is
	 * always done. This keeps the teardown bounded: without it, four commands that will never be
	 * answered cost four apr_ask timeouts (4 x 1000 ms) in the very thread that is taking the path down
	 * -- the thread the quiesce path waits for.
	 */
	bool dsp_gone = false;

	if (mic_stream_open) {
		if (!dsp_gone && !mic_step_command("the stream (session 2), closed", APR_SVC_ASM, MIC_STREAM_PORT,
		    ASM_STREAM_CMD_CLOSE, NULL, 0, 0)) {
			dsp_gone = mic_dsp_gone;
		}
		mic_stream_open = false;
		/* (the DSP lets session 2 go before it is opened again: a re-open right after a close) */
		delay_for_interval(2, NSEC_PER_MSEC);
	}
	if (mic_copp_open) {
		if (!dsp_gone && !mic_step_command("the device path, closed", APR_SVC_ADM, (uint16_t)mic_copp,
		    ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0)) {
			dsp_gone = mic_dsp_gone;
		}
		mic_copp_open = false;
	}
	vayu_jack_mic_off();
	if (mic_port_on) {
		char what[64];

		snprintf(what, sizeof(what), "the port %#x, stopped", mic_port_id);
		if (!dsp_gone && !mic_step_command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0)) {
			dsp_gone = mic_dsp_gone;
		}
		mic_port_on = false;
	}
	if (mic_mapped) {
		if (!dsp_gone && !mic_step_command("our periods, unmapped (the microphones)", APR_SVC_ASM, 0,
		    ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &handle, sizeof(handle), 0)) {
			dsp_gone = mic_dsp_gone;
		}
		mic_mapped = false;
	}
	if (dsp_gone) {
		mic_say("the DSP has not answered: what was left of the stream, the device path, the port and the "
		    "mapping is not asked for (they die with it); the codec's path is down\n");
	}
	if (!mic_space_held) {
		hakios_smmu_lock();
		space_off();
		hakios_smmu_unlock();
	}
}

static bool
step_mic(void)
{
	uint32_t secs = 3;
	const char *failed = NULL;
	bool ok;

	if (mic_ios) {
		say("vayu-audio: mic: vayu_sound=6 is not run: vayu_mic=1 owns session 2 and the codec's microphones\n");
		return false;
	}
	PE_parse_boot_argn("vayu_mic_secs", &secs, sizeof(secs));
	secs = secs < 1 ? 1 : secs;
	secs = secs > 30 ? 30 : secs;
	command_step = 6;
	crumb("6: port 0x4001, the microphones and a %u s recording", secs);
	if (!vayu_jack_ready()) {
		mic_say("needs vayu_jack=2 (the codec): not done\n");
		command_step = 4;
		return false;
	}
	if (!mic_buffer()) {
		mic_say("1/8 the buffer and the SMMU: FAILED\n");
		failed = "the buffer and the SMMU";
	} else {
		mic_say("1/8 the buffer and the SMMU: %u KB at %#llx%s\n", BUFFER_BYTES / 1024, mic_address(),
		    space.passed ? " (the DSP's stream 0x1b21 already matches)" : " (a context of ours)");
	}
	/*
	 * Android's order (MIC_TX.md 2.1 and 4): the codec's TX path up first (DAPM powers the widgets at
	 * hw_params), the AFE port after it (the trigger). The other way round the SLIMbus master starts
	 * listening to channels 135/136 before the codec has joined them; that is the only structural
	 * difference left between this path and the vendor's, and the one that fits a capture that reads
	 * full-size zeros with every register correct (test8, test10).
	 */
	if (failed == NULL) {
		if (!vayu_jack_mic_on()) {
			mic_say("2/8 the codec's microphone path: FAILED\n");
			failed = "the codec's microphone path";
		} else {
			mic_say("2/8 the codec's microphone path: TX7/TX8 on channels 135/136, on\n");
		}
	}
	if (failed == NULL) {
		if (!mic_afe_on()) {
			mic_say("3/8 the AFE port 0x4001: FAILED\n");
			failed = "the AFE port 0x4001";
		} else {
			mic_say("3/8 the AFE port 0x4001: SLIMbus, 2 channels 135/136, 16 bits, 48 kHz, started\n");
		}
	}
	if (failed == NULL) {
		if (!mic_asm_on()) {
			mic_say("4/8 the ASM stream (session 2): FAILED\n");
			failed = "the ASM stream";
		} else {
			mic_say("4/8 the ASM stream (session 2): mapped, opened for reading, 2 channels of 16 bits at 48 kHz\n");
		}
	}
	if (failed == NULL) {
		if (!mic_adm_on()) {
			mic_say("5/8 the ADM path: FAILED\n");
			failed = "the ADM path";
		} else {
			mic_say("5/8 the ADM path: live recording from 0x4001, COPP %u, routed to session 2\n", mic_copp);
		}
	}
	if (failed == NULL) {
		if (!mic_run()) {
			mic_say("6/8 the session, run: FAILED\n");
			failed = "the run";
		} else {
			mic_say("6/8 the session (session 2), run\n");
			(void)vayu_jack_mic_kick("the session is running");
		}
	}
	if (failed == NULL) {
		if (!mic_listen(secs)) {
			mic_say("7/8 the reading: FAILED after %u s\n", mic_seconds);
			failed = "the reading";
		} else {
			mic_say("7/8 the reading: %u s of data, %u errors\n", mic_seconds, mic_read_errors);
		}
	}
	mic_say("8/8 taking it down, in reverse\n");
	mic_off();
	command_step = 4;
	ok = failed == NULL && mic_seconds >= secs;
	if (ok) {
		mic_say("DONE: %u s, peaks L %d R %d\n", mic_seconds, (int)mic_peaks[0], (int)mic_peaks[1]);
	} else {
		mic_say("FAILED at %s\n", failed != NULL ? failed : "the reading");
	}
	return ok;
}

/* ---- vayu_mic=1: /dev/hakios-mic, the microphone iOS records from ---------------------------------- */

/*
 * The node and the ring are hakios.mic.c's mic=4 (that file is the other phone's: bsd/dev/hakios.mic.c),
 * fed by vayu's own capture: AFE port 0x4001 (SLIMbus TX, the codec's TX7/AMIC3 on channel 135 and
 * TX8/AMIC1 on 136), ASM session 2 and an ADM live-recording path -- the code vayu_sound=6 uses. What the
 * plug-in reads is one channel of 16-bit samples at 48 kHz -- TX7/AMIC3, the capture's channel 0 -- exactly
 * the format it declares to CoreAudio. A read never waits and gives only what has come; the plug-in fills the
 * rest with silence. The path is up only while the node is open.
 */
#define IOS_RING_FRAMES         16384           /* 341 ms; a power of two */
#define IOS_RING_KEEP           1920            /* 40 ms: how far behind the DSP a reader is kept */
#define IOS_RING_MOST           4800            /* 100 ms: more than this waiting, and the oldest is skipped */
#define MIC_REARMS              2               /* how often one capture may re-arm the codec's side before it is left as it is */
#define MIC_REBUILDS            2               /* how often one capture may be taken down and built again */

static int16_t *ios_ring;
static vm_offset_t ios_ring_mem;
static volatile uint64_t ios_ring_written;      /* frames put into the ring since the node was made */
static volatile uint64_t ios_ring_read;         /* frames taken from it (one reader: the audio server) */
static volatile bool ios_ring_primed;           /* the reader is IOS_RING_KEEP behind; false after it ran dry */
static volatile uint64_t ios_ring_skipped, ios_ring_dry; /* frames skipped, reads that found too little: said when iOS stops */
static volatile uint32_t ios_wants;             /* /dev/hakios-mic is open */
static uint32_t mic_empty_periods;              /* reads the DSP answered with no bytes at all (this capture) */
static volatile bool mic_stopping;              /* the run ends (vayu_audio_quiesce()) */
static volatile bool mic_thread_started;
static bool mic_node_made;
static volatile bool mic_thread_done;
static volatile bool mic_active;
static bool mic_path_live;                      /* under mic_lock: between mic_path_up's first step and mic_path_down's end */
static unsigned mic_failures, mic_recordings;

static void
ios_ring_put(const int16_t *samples, uint32_t count)
{
	uint64_t at = ios_ring_written;

	for (uint32_t i = 0; i < count; i++) {
		ios_ring[(at + i) % IOS_RING_FRAMES] = samples[i];
	}
	__atomic_store_n(&ios_ring_written, at + count, __ATOMIC_RELEASE);
}

/*
 * The ring, to one reader: at most `want' mono frames, moved into a read()'s uio or copied into `out' (one of the two,
 * never both). The plug-in's /dev/hakios-mic and iOS's own input stream (vayu_audio2_record(), below) come through
 * here, so both are kept the same distance behind the DSP and a reader that fell further behind skips ahead the same
 * way.
 */
static uint32_t
ios_ring_read_frames(int16_t *out, struct uio *uio, uint32_t want, int *error)
{
	uint64_t written = __atomic_load_n(&ios_ring_written, __ATOMIC_ACQUIRE), avail, done = 0;

	*error = 0;
	if (ios_ring == NULL || want == 0) {
		return 0;
	}
	avail = written - ios_ring_read;
	if (avail > IOS_RING_MOST) {
		__atomic_fetch_add(&ios_ring_skipped, avail - IOS_RING_KEEP, __ATOMIC_RELAXED);
		ios_ring_read = written - IOS_RING_KEEP;
		avail = IOS_RING_KEEP;
	}
	if (!ios_ring_primed) {
		if (avail < IOS_RING_KEEP) {
			return 0;
		}
		ios_ring_primed = true;
	}
	if (avail < want) {
		/*
		 * A short read is the ordinary case when the reader takes more than one period (an I/O cycle of
		 * 23 ms is 1114 frames at 48 kHz); a reader that cannot be given all it asked for keeps what it
		 * got. Only a read that found nothing at all puts it back behind the DSP: un-priming on every
		 * short read would make it wait 40 ms again for each period it fell behind.
		 */
		__atomic_fetch_add(&ios_ring_dry, 1, __ATOMIC_RELAXED);
		if (avail == 0) {
			ios_ring_primed = false;
		}
	}
	while (done < want && avail > 0) {
		uint64_t at = ios_ring_read % IOS_RING_FRAMES, n = want - done < avail ? want - done : avail;

		n = n < IOS_RING_FRAMES - at ? n : IOS_RING_FRAMES - at;
		if (uio != NULL) {
			*error = uiomove((caddr_t)&ios_ring[at], (int)(n * 2), uio);
		} else {
			memcpy(out + done, &ios_ring[at], (size_t)(n * 2));
		}
		ios_ring_read += n;
		done += n;
		avail -= n;
		if (*error != 0) {
			break;
		}
	}
	return (uint32_t)done;
}

static int
ios_mic_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t want;
	int error = 0;

	if (ios_ring == NULL || uio_resid(uio) < 2) {
		return 0;
	}
	want = (uint32_t)(uio_resid(uio) / 2);
	if (want > IOS_RING_FRAMES) {
		want = IOS_RING_FRAMES;                 /* (a read larger than the ring could never be satisfied) */
	}
	(void)ios_ring_read_frames(NULL, uio, want, &error);
	return error;
}

/* A reader begins (the node's open, or iOS's own input stream): from where the DSP is now, nothing from before. */
static void
ios_mic_reader_start(void)
{
	__atomic_store_n(&ios_ring_read, __atomic_load_n(&ios_ring_written, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
	ios_ring_primed = false;
	ios_wants = 1;
}

static int
ios_mic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	/* No stale samples from the recording before: the reader starts where the DSP last stopped. */
	ios_mic_reader_start();
	return 0;
}

/* (on the last close) */
static int
ios_mic_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	ios_wants = 0;
	return 0;
}

static const struct cdevsw ios_mic_cdevsw = {
	.d_open = ios_mic_open, .d_close = ios_mic_close, .d_read = ios_mic_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/*
 * On the loader's way out the other processors are stopped, and with them the GLINK edge's thread: the DSP
 * answers no ASM/ADM/AFE command any more (each would wait its second and fail), and it is reset a few lines
 * after this by vayu_pas_quiesce(). What must not outlive this kernel is the codec's own path: its registers
 * are written directly (I2C and the SLIMbus NGD's hardware), and it is taken down. The DSP's session, device
 * path and port die with the DSP.
 */
static void
mic_path_down_quiet(void)
{
	if (!mic_path_live) {
		return;
	}
	mic_ios_mode = true;
	mic_say("the capture's path down for the loader (the DSP is reset next; its session, path and port are not asked)\n");
	vayu_jack_mic_off();
	mic_stream_open = false;
	mic_copp_open = false;
	mic_port_on = false;
	mic_mapped = false;
	mic_ios_mode = false;
	mic_path_live = false;
}

/* The capture's path down; the SMMU mapping (shared with the playback) is kept. Under mic_lock; one way. */
static void
mic_path_down(void)
{
	if (!mic_path_live) {
		return;
	}
	if (mic_stopping) {
		/* The loader is going out: no DSP command would be answered (see mic_path_down_quiet()). */
		mic_path_down_quiet();
		return;
	}
	mic_ios_mode = true;
	mic_say("taking the capture's path down\n");
	/*
	 * The reads in flight are this capture's no more: a READ_DONE that arrives while the stream is being
	 * closed (or after the next capture has started) must not be taken for data of the capture that
	 * replaced it.
	 */
	mic_generation = (mic_generation + 1) & MIC_READ_GEN_MASK;
	if (mic_space_held) {
		/* The evidence a capture that read zeros needs: did the DSP's writes get refused by the SMMU? */
		hakios_smmu_lock();
		space_faults();
		hakios_smmu_unlock();
	}
	mic_off();
	mic_ios_mode = false;
	mic_path_live = false;
}

/* One line of the codec's capture state in this capture's own log ("mic: ..."), or one saying it cannot be read. */
static void
mic_state_say(const char *what)
{
	char line[400];

	if (vayu_jack_mic_state(line, sizeof(line))) {
		mic_say("%s: %s\n", what, line);
	} else {
		mic_say("%s: the codec's registers cannot be read now\n", what);
	}
}

/*
 * The codec's side of a capture whose periods are exactly zero, said again while the DSP keeps reading.
 *
 * What is NOT done any more (R12 did it): stopping the AFE port 0x4001 and routing session 2 again. In
 * test10 that produced "the port 0x4001, started again (the re-arm) ... REFUSED: already" and from then
 * on the DSP answered no READ at all ("NO DATA FROM THE DSP FOR 1.5 s (period 6, 14 reads posted)"), i.e.
 * the re-arm turned 9 s of zeros into 0.12 s of data and a dead feed. A port stop while reads are in
 * flight takes the session's read queue with it, and Android never stops the AFE port inside a stream
 * (trigger STOP and hw_free come after ASM/ADM are closed).
 *
 * What is done: the codec's SLIMbus part only (the port enables, both CONNECT_SRC, DEF_ACT_CHAN and
 * RECONFIG_NOW) -- the one layer that is cheap enough to say again while a capture runs -- and the TX
 * port interrupt latches are read and cleared first, so that the next look at them belongs to this
 * capture. If that does not bring samples back, the feed asks the thread to take the whole capture down
 * and build it again (MIC_FEED_REBUILD), which is the only way to drop reads that are in flight.
 */
static void
mic_rearm(const char *why)
{
	if (!mic_wire_codec) {
		return;                 /* (the headset's wire has no codec port to say anything to) */
	}
	mic_say("re-arming the codec's side (%s): TX7/TX8 and channels 135/136 once more; the AFE port and "
	    "the ADM route are left alone (a port stop with reads in flight kills the read queue)\n", why);
	vayu_jack_mic_clear_status("before the re-arm");
	if (!vayu_jack_mic_kick("the samples are exactly zero")) {
		mic_say("the codec's SLIMbus part did not take the re-arm\n");
	}
	mic_state_say("after the re-arm");
}

/*
 * vayu_bt_sco (sys/vayu_bt_audio.h): true while a headset's synchronous link is up at a known rate -- and
 * then the link's rate is what its microphone's wire runs at. The capture's wire is fixed when iOS opens the
 * node, so a route that changes during a capture is a new open, which the audio server makes itself.
 */
static bool
mic_wire_headset(void)
{
	struct vayu_bt_audio_state state;

	if (!vayu_bt_audio_state(&state) || state.route != VAYU_BT_AUDIO_SCO || state.rate == 0) {
		return false;
	}
	mic_wire_codec = false;
	mic_wire_channels = 1;
	mic_wire_rate = state.rate;
	mic_channels[0] = BT_SCO_TX_CHANNEL;
	mic_channels[1] = 0;
	mic_port_id = BT_SCO_TX_PORT;
	return true;
}

/* Everything the capture needs; false (path already down) on a failure. */
static bool
mic_path_up(void)
{
	unsigned previous;                      /* captures that came up before this one (0: the first) */

	mic_ios_mode = true;
	mic_path_live = false;
	/*
	 * vayu_bt_sco: whose microphone this capture reads. A headset's call brings its own: the AFE's
	 * SLIMBUS_MULTI_CHAN_7_TX (port 0x400f, channel 161, one channel at the link's rate) and none of the
	 * codec's widgets -- the phone's microphones are not part of that audio. Every other capture is the
	 * codec's, exactly as before.
	 */
	if (!mic_wire_headset()) {
		mic_wire_codec = true;
		mic_wire_channels = 2;
		mic_wire_rate = RATE;
		mic_channels[0] = 135;
		mic_channels[1] = 136;
		mic_port_id = mic_codec_port;
	}
	/*
	 * A new capture's reads are not the previous capture's: from here on a READ_DONE whose token still
	 * carries the old generation is ignored (see MIC_READ_TOKEN).
	 */
	mic_generation = (mic_generation + 1) & MIC_READ_GEN_MASK;
	mic_dsp_gone = false;                   /* (a new capture: the DSP's answers are looked for again) */
	/*
	 * R18: `previous' is the number of captures that CAME UP before this one. A bring-up that fails half
	 * way does not count (its port is taken down again by fail:), so the count and the
	 * "a re-initialisation" label always describe what really happened.
	 */
	previous = mic_captures;
	__atomic_store_n(&ios_ring_read, __atomic_load_n(&ios_ring_written, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
	ios_ring_primed = false;
	ios_ring_skipped = ios_ring_dry = 0;
	mic_say("the path up: %s, AFE %#x, ASM session 2, ADM live recording (capture %u%s)\n",
	    mic_wire_codec ? "codec TX7/TX8" : "the headset's own microphone (SLIMbus channel 161)", mic_port_id,
	    previous + 1, previous != 0 ? ", a re-initialisation" : "");
	if (mic_wire_codec && !vayu_jack_ready()) {
		mic_say("not vayu_jack>=2 (the codec): the path cannot come up\n");
		mic_ios_mode = false;
		return false;
	}
	mic_path_live = true;                   /* from here, mic_path_down() has something to take down */
	if (!mic_buffer()) {
		mic_say("the capture's memory and SMMU mapping did not come up\n");
		goto fail;
	}
	mic_say("the capture's 32 KB is at %#llx%s; one 4096-byte page per 20 ms period\n", mic_address(),
	    space.passed ? " (the stream 0x1b21 is bypassed)" : " (the second region of the stream 0x1b21 mapping)");
	if (mic_stopping) {
		goto fail;                      /* (no DSP command after the way out has begun: see mic_path_down()) */
	}
	/*
	 * R18: a capture that is not the boot's first one is re-initialised, and the re-initialisation starts
	 * here -- with nothing running at all. The channels 135/136 are taken off the framer (one SLIMbus
	 * message, 1000 ms at most) so that M7's CONNECT_SRC/DEF_ACT_CHAN below are a definition and not a
	 * re-activation of what the framer kept (or dropped) when the previous port was stopped. This is the
	 * one place the remove is safe: in both vayu_mic_order settings it is before mic_afe_on(), i.e.
	 * before any port exists; R17 did it in the kick, with the port running and reads in flight.
	 * vayu_mic_cold=0 leaves the channels alone, for an A/B against the old behaviour.
	 */
	if (previous != 0 && mic_cold_start && mic_wire_codec) {
		mic_say("the capture is re-initialised: the channels 135/136 off the framer first (nothing is "
		    "running), so the codec's M7 defines them again\n");
		if (!vayu_jack_mic_chan_clear("the capture is re-initialised")) {
			mic_say("the channels could not be taken off the framer (the codec's state is what it is); "
			    "the bring-up goes on and M7 defines them anyway\n");
		}
	}
	/*
	 * Android's order (MIC_TX.md 2.1, 4): the codec's TX path first -- its widgets are powered at
	 * hw_params, the channels 135/136 are activated then -- and the AFE port after it (trigger). The
	 * other way round the SLIMbus master is told to listen to channels the codec has not joined yet;
	 * that is the one structural difference left from the vendor's sequence, and it fits the captures
	 * that read full-size zeros with every register correct (test8, test10).
	 *
	 * vayu_mic_order=0 is the other order, the one test9's working iOS capture used (AFE port, then
	 * the codec). It is kept because test11's captures read zeros with every register and every
	 * command identical to the boot test's, which leaves the order and the port's join state as the
	 * only variables a boot can A/B without a code change.
	 */
	if (!mic_wire_codec) {
		mic_say("the headset's own microphone: AFE %#x, channel %u, one channel at %u Hz; the codec's widgets "
		    "stay out of this capture\n", mic_port_id, (unsigned)mic_channels[0], (unsigned)mic_wire_rate);
		if (!mic_afe_on()) {
			mic_say("the AFE port %#x did not start\n", mic_port_id);
			goto fail;
		}
		goto wire_running;
	}
	mic_say("the order: %s first, then %s (vayu_mic_order=%u)\n", mic_order != 0 ? "the codec's TX" : "the AFE port",
	    mic_order != 0 ? "AFE 0x4001" : "the codec's TX", mic_order);
	if (mic_order != 0) {
		if (!vayu_jack_mic_on()) {
			mic_say("the codec's microphone path did not come up\n");
			goto fail;
		}
		mic_say("the codec's microphone path is up: AMIC3 -> DEC7 -> SLIM TX7 (channel 135), AMIC1 -> DEC8 -> "
		    "SLIM TX8 (channel 136)\n");
		if (mic_stopping) {
			goto fail;
		}
		if (!mic_afe_on()) {
			mic_say("the AFE port 0x4001 did not start\n");
			goto fail;
		}
	} else {
		if (!mic_afe_on()) {
			mic_say("the AFE port 0x4001 did not start\n");
			goto fail;
		}
		if (mic_stopping) {
			goto fail;
		}
		if (!vayu_jack_mic_on()) {
			mic_say("the codec's microphone path did not come up\n");
			goto fail;
		}
		mic_say("the codec's microphone path is up: AMIC3 -> DEC7 -> SLIM TX7 (channel 135), AMIC1 -> DEC8 -> "
		    "SLIM TX8 (channel 136)\n");
	}
wire_running:
	if (!mic_asm_on()) {
		mic_say("the ASM stream (session 2) did not open\n");
		goto fail;
	}
	if (!mic_adm_on()) {
		mic_say("the ADM live-recording path did not open\n");
		goto fail;
	}
	if (mic_stopping) {
		goto fail;
	}
	if (!mic_run()) {
		mic_say("session 2 did not run\n");
		goto fail;
	}
	/*
	 * R17: the port is running, so its SLIMbus frame exists now; the codec's ports are joined to it a
	 * moment later (the kick below). A few milliseconds is a SLIMbus superframe and more: enough for the
	 * DSP's port to have pulled its first frames before the codec is told to join them.
	 */
	delay_for_interval(5, NSEC_PER_MSEC);
	mic_say("the PATH IS UP: TX7/AMIC3 (channel 0) is what /dev/hakios-mic gives iOS, 16-bit signed, 1 channel, "
	    "48 kHz\n");
	/*
	 * The DSP's port is running now, so this is the last moment the codec's SLIMbus port/channel part can
	 * be said to a master that has channels 135/136 in its frame. Until R12 it was said only during the
	 * bring-up, before the port existed: that path's own waits are 342 ms (M3 1.1 ms, M6 1.0 ms, M8's
	 * 40 + 300 ms) plus the ~20 SLIMbus messages around them.
	 */
	vayu_jack_mic_kick("the session is running");
	mic_captures = previous + 1;
	return true;

fail:
	mic_path_down();
	return false;
}

/* What one pass of the feed ended with: a clean stop (iOS closed the node), a capture to rebuild, or a failure. */
enum mic_feed_result {
	MIC_FEED_OK,
	MIC_FEED_REBUILD,
	MIC_FEED_FAILED
};

/*
 * The reads, the ring, and one level line every 10 s while the node is open.
 *
 * The reads are the "read with buffer" commands of the stream: one per period, each naming its own 4096-byte
 * page (the DSP's address of it) and our map handle, and one re-posted for every READ_DONE that comes back
 * (asm_data_cmd_read_v2: address lsw/msw, map handle, size, seq id -- the vendor's q6asm.c:9142-9225). The
 * "data available" event is READ_DONE, whose size word is handled by mic_read_done_size(); a period the DSP
 * fills with fewer bytes is counted, not padded from the stale tail of the page.
 *
 * Nothing here stops the AFE port or routes ADM again: a capture whose reads stop being answered is taken
 * down and built again by the caller (MIC_FEED_REBUILD), which is the only safe way to drop the reads that
 * are in flight (test10: a port stop made the DSP answer no READ at all).
 *
 * R18: the feed ends when iOS closes the node, as it did before R17. There is no keep window: the two runs
 * that had one (test13) hung the kernel 13 and 37 s in, with the ASM session and the AFE port live next to
 * a playback path, and no panic or log to say why (R18-report.md). The capture that follows is built again
 * from scratch by the thread (mic_path_down() then mic_path_up(), which re-initialises it), and that path
 * has bounds everywhere: a READ_DONE that does not come in MIC_READ_TIMEOUT_MS, the re-arm and rebuild
 * limits, and MIC_EMPTY_PERIODS_MAX periods the DSP answers with no bytes at all.
 */
static enum mic_feed_result
mic_feed(void)
{
	uint64_t began = mach_absolute_time(), last_level = began, last_next = began, ns;
	uint64_t frames = 0, posted = 0, window_frames = 0, sums[2] = { 0, 0 };
	uint32_t next = 0, seconds = 0, periods = 0, peaks[2] = { 0, 0 }, all_peaks[2] = { 0, 0 };
	uint32_t zero_periods = 0, zero_runs = 0, rearms = 0, short_before = 0;
	bool ok = true, rebuild = false, short_said = false;
	bool microphone_zeros = mic_wire_codec;         /* (a headset's own microphone is silent between words) */
	int16_t mono[MIC_PERIOD_FRAMES];

	if (!ios_wants || mic_stopping) {
		return MIC_FEED_OK;
	}
	mic_read_ready = 0;
	mic_reads_done = 0;
	mic_read_errors = 0;
	mic_empty_periods = 0;
	short_before = mic_read_short;
	for (unsigned p = 0; p < MIC_PERIODS; p++) {
		mic_read_sizes[p] = 0;
	}
	for (unsigned p = 0; p < MIC_PERIODS; p++) {
		if (!mic_read(p)) {
			mic_say("ASM read period %u (opcode %#x) could not be posted\n", p, ASM_DATA_CMD_READ_V2);
			return MIC_FEED_FAILED;
		}
		posted++;
		mic_say("ASM read period %u (opcode %#x, 20 ms, 3840 bytes): posted\n", p, ASM_DATA_CMD_READ_V2);
	}
	mic_say("%u reads in flight; iOS reads the ring, the DSP fills it\n", MIC_PERIODS);
	/* (after the reads are posted: the codec is asked about itself while the DSP has work in hand) */
	if (mic_wire_codec) {
		mic_state_say("the capture's state at its start");
	}
	mic_say("later 20 ms ASM_DATA_CMD_READ_V2 re-posts are not said one by one (50 a second); the 10 s level lines "
	    "count them\n");
	while (ok) {
		uint64_t now;
		uint32_t size, got;

		/*
		 * R18/f43: iOS closing the node or a q6voice call pausing /dev/hakios-mic ends the feed here.
		 */
		if (!ios_wants || mic_stopping || mic_paused_for_call) {
			break;
		}
		if (!(mic_read_ready & (1u << next))) {
			now = mach_absolute_time();
			absolutetime_to_nanoseconds(now - last_next, &ns);
			if (ns >= MIC_READ_TIMEOUT_MS * NSEC_PER_MSEC) {
				/*
				 * Not "no data so far": a whole period late, with seven more reads posted behind it.
				 * The DSP's read queue for session 2 is gone (a stopped AFE port, a closed path), and
				 * no amount of re-posting brings a READ_DONE back. Take the capture down and build it
				 * again; the token's generation makes the old capture's late READ_DONEs ignorable.
				 */
				mic_say("the DSP has not answered the read of period %u for %llu ms (%llu posted, %u done): "
				    "its read queue is gone; the capture is rebuilt\n", next, ns / NSEC_PER_MSEC, posted,
				    mic_reads_done);
				ok = false;
				rebuild = true;
				break;
			}
			delay_for_interval(2, NSEC_PER_MSEC);
			continue;
		}
		OSBitAndAtomic(~(1u << next), &mic_read_ready);
		size = mic_read_sizes[next];
		size = size > MIC_PERIOD_BYTES ? MIC_PERIOD_BYTES : size;
		got = size / (2 * mic_wire_channels);    /* the wire's channels of 16 bits a frame */
		got = got > MIC_PERIOD_FRAMES ? MIC_PERIOD_FRAMES : got;
		if (got == 0) {
			/* The DSP answered with a period it filled with nothing: not silence, a read that carried no data. */
			OSIncrementAtomic((volatile SInt32 *)&mic_read_errors);
			if (mic_empty_periods++ == 0) {
				mic_say("the DSP's read of period %u came back with %u bytes: nothing to copy (%llu reads "
				    "posted)\n", next, size, posted);
			}
			/*
			 * R18: a bound on a DSP that answers but carries nothing. A capture that is merely silent
			 * returns a full period of zeros (test13b: 49 periods of 3840 bytes, peak 0); a period with
			 * no bytes at all is the read queue answering without the port. If that goes on for
			 * MIC_EMPTY_PERIODS_MAX periods (5 s), the capture is over instead of the feed posting
			 * reads at 50 Hz for as long as iOS keeps the node open.
			 */
			if (mic_empty_periods > MIC_EMPTY_PERIODS_MAX) {
				mic_say("the DSP has answered %u periods in a row with no bytes at all: the capture is over\n",
				    mic_empty_periods);
				ok = false;
				break;
			}
		} else {
			int16_t *samples = (int16_t *)(mic_memory() + 4096 * next);
			bool silent = true;

			/*
			 * The whole lines the DSP wrote, not the whole page: a 3840-byte period is 60 lines, and
			 * invalidating lines nothing wrote would throw away anything the CPU had in them.
			 */
			__asm__ volatile ("dsb sy");
			for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + ((size + 63) & ~63u);
			    line += 64) {
				__asm__ volatile ("dc ivac, %0" : : "r" (line));
			}
			__asm__ volatile ("dsb sy");
			for (uint32_t i = 0; i < got; i++) {
				int32_t l = samples[mic_wire_channels * i];
				int32_t r = mic_wire_channels > 1 ? samples[mic_wire_channels * i + 1] : 0;
				uint32_t al = l < 0 ? (uint32_t)-l : (uint32_t)l;
				uint32_t ar = r < 0 ? (uint32_t)-r : (uint32_t)r;

				silent = silent && l == 0 && r == 0;
				mono[i] = (int16_t)l;            /* TX7/AMIC3: what the plug-in's one channel gets */
				sums[0] += (uint64_t)((int64_t)l * l);
				sums[1] += (uint64_t)((int64_t)r * r);
				peaks[0] = al > peaks[0] ? al : peaks[0];
				peaks[1] = ar > peaks[1] ? ar : peaks[1];
				all_peaks[0] = al > all_peaks[0] ? al : all_peaks[0];
				all_peaks[1] = ar > all_peaks[1] ? ar : all_peaks[1];
			}
			if (!short_said && size < MIC_PERIOD_BYTES) {
				short_said = true;
				mic_say("the DSP filled a period with %u of %u bytes (a short period: only those are copied)\n",
				    size, MIC_PERIOD_BYTES);
			}
			/*
			 * A room's microphone never reads exact zeros in every sample of a 20 ms period: the analog
			 * path's own noise is at least a few LSB (the working captures of test8 read peaks 56..262).
			 * Exact zeros therefore mean the codec's TX port is not in the DSP's frame, not that it is
			 * quiet. The codec's side is said again (cheap, no port stop); if the zeros stay for a
			 * second, the whole capture is rebuilt.
			 */
			zero_periods = silent ? zero_periods + 1 : 0;
			if (microphone_zeros && silent && zero_periods == 3 && rearms < MIC_REARMS) {
				mic_say("the DSP's periods are exactly zero (%u in a row, %u frames, peak ch0 %u): the "
				    "codec's TX ports are not reaching the port 0x4001\n", zero_periods, frames,
				    all_peaks[0]);
				rearms++;
				zero_runs++;
				mic_rearm("the samples are exactly zero");
			}
			if (microphone_zeros && silent && zero_periods >= MIC_ZERO_REBUILD_PERIODS && rearms <= MIC_REARMS) {
				/*
				 * Before the capture is thrown away: the SMMU's own answer to "did the DSP write
				 * anything at all, or were its writes refused". Until R15 this was only read at
				 * space_off, i.e. never during a capture.
				 */
				space_faults();
				mic_say("the samples are still exactly zero (%u periods, %llu frames): the codec's side "
				    "said again did not bring them back; the capture is rebuilt\n", zero_periods, frames);
				ok = false;
				rebuild = true;
			}
			ios_ring_put(mono, got);
			frames += got;
			window_frames += got;
		}
		if (!ok) {
			break;
		}
		if (!mic_read(next)) {
			mic_say("ASM read period %u could not be posted back (opcode %#x)\n", next, ASM_DATA_CMD_READ_V2);
			ok = false;
			break;
		}
		posted++;
		next = (next + 1) % MIC_PERIODS;
		periods++;
		last_next = mach_absolute_time();
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now - last_level, &ns);
		if (ns >= 10 * NSEC_PER_SEC) {
			uint32_t rms0 = window_frames != 0 ? isqrt64(sums[0] / window_frames) : 0;
			uint32_t rms1 = window_frames != 0 ? isqrt64(sums[1] / window_frames) : 0;

			seconds += 10;
			mic_say("+%u s open: ch0 TX7/AMIC3 peak %d rms %d (-%u dBFS); ch1 TX8/AMIC1 peak %d rms %d; %llu "
			    "frames, %llu reads, %u errors, %u short; ring %llu skipped, %llu dry\n", seconds, (int)peaks[0],
			    (int)rms0, under_full_scale(peaks[0]), (int)peaks[1], (int)rms1, window_frames, posted,
			    mic_read_errors, mic_read_short - short_before,
			    (unsigned long long)__atomic_load_n(&ios_ring_skipped, __ATOMIC_RELAXED),
			    (unsigned long long)__atomic_load_n(&ios_ring_dry, __ATOMIC_RELAXED));
			/* (the codec's own state while the capture runs: the same registers M9 read during the bring-up) */
			if (mic_wire_codec && all_peaks[0] == 0 && all_peaks[1] == 0) {
				mic_state_say("the capture is exactly zero, the codec now");
			} else if (mic_wire_codec && seconds == 10) {
				mic_state_say("the codec now");
			}
			sums[0] = sums[1] = 0;
			peaks[0] = peaks[1] = 0;
			window_frames = 0;
			last_level = now;
		}
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
	mic_say("the feed stopped after %llu.%02llu s: %llu frames from the DSP (peak ch0 %u, ch1 %u), %llu ASM reads "
	    "posted, %u errors (%u periods with no bytes at all, %u short), %u periods, %u re-arms (%u zero runs); "
	    "ring %llu skipped, %llu dry%s\n", ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / (NSEC_PER_SEC / 100), frames,
	    all_peaks[0], all_peaks[1], posted, mic_read_errors, mic_empty_periods, mic_read_short - short_before, periods,
	    rearms, zero_runs, (unsigned long long)__atomic_load_n(&ios_ring_skipped, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&ios_ring_dry, __ATOMIC_RELAXED), ok ? "" : rebuild ? " (the capture is rebuilt)" :
	    " (the capture failed)");
	if (mic_wire_codec && all_peaks[0] == 0 && all_peaks[1] == 0) {
		mic_state_say("the whole capture was exactly zero, the codec at its end");
	}
	if (!ok && !rebuild) {
		return MIC_FEED_FAILED;
	}
	return rebuild ? MIC_FEED_REBUILD : MIC_FEED_OK;
}

/* The node's thread: the path up when iOS opens it, down when it closes it; after three failures, off. */
static void
ios_mic_thread(__unused void *parameter, __unused wait_result_t result)
{
	mic_say("/dev/hakios-mic is up; the capture's path comes up when iOS opens it\n");
	for (;;) {
		bool ok = true;
		unsigned rebuilds = 0;

		while ((!ios_wants || mic_paused_for_call) && !mic_stopping) {
			delay_for_interval(20, NSEC_PER_MSEC);
		}
		if (mic_stopping) {
			break;
		}
		lck_mtx_lock(&mic_lock);
		if (mic_stopping) {
			lck_mtx_unlock(&mic_lock);
			break;
		}
		if (mic_paused_for_call) {
			lck_mtx_unlock(&mic_lock);
			continue;
		}
		mic_recordings++;
		mic_say("iOS records (%u): the path up\n", mic_recordings);
		if (!mic_path_up()) {
			mic_failures++;
			lck_mtx_unlock(&mic_lock);
			mic_say("the path did not come up (%u of 3)\n", mic_failures);
			while (ios_wants && !mic_stopping) {
				delay_for_interval(20, NSEC_PER_MSEC);
			}
			if (mic_failures >= 3) {
				mic_say("three captures broke off: the microphone stays off until the run ends\n");
				break;
			}
			continue;
		}
		mic_active = true;
		lck_mtx_unlock(&mic_lock);
		/*
		 * The feed runs until a failure, a capture that has to be built again (its reads are not
		 * answered, or it stays exactly zero after the codec's side was said again), the end of the run,
		 * or iOS closing the node (R18: no keep window -- the path goes down there and then, and the next
		 * open is a re-initialisation; R17 kept the session, the port and 50 ASM reads a second alive
		 * between the node's opens and the two runs that had it hung, see R18-report.md).
		 * A rebuild is the only way to drop reads that are in flight; it is safe here because no read is
		 * in flight while the stream is closed.
		 */
		for (;;) {
			enum mic_feed_result result = mic_feed();

			if (result == MIC_FEED_OK) {
				ok = true;
				break;
			}
			if (result == MIC_FEED_FAILED || rebuilds >= MIC_REBUILDS || !ios_wants || mic_stopping || mic_paused_for_call) {
				ok = (result == MIC_FEED_OK) || mic_paused_for_call;
				break;
			}
			rebuilds++;
			mic_say("rebuilding the capture (%u of %u): the stream, the device path, the port and the codec's "
			    "path again, in Android's order\n", rebuilds, MIC_REBUILDS);
			lck_mtx_lock(&mic_lock);
			mic_path_down();
			if (mic_paused_for_call) {
				lck_mtx_unlock(&mic_lock);
				ok = true;
				break;
			}
			if (!ios_wants || mic_stopping || !mic_path_up()) {
				lck_mtx_unlock(&mic_lock);
				ok = false;
				break;
			}
			lck_mtx_unlock(&mic_lock);
		}
		lck_mtx_lock(&mic_lock);
		mic_active = false;
		mic_say("iOS's recording %u ended%s; the path down\n", mic_recordings, ok ? "" : " (the capture failed)");
		mic_path_down();
		lck_mtx_unlock(&mic_lock);
		if (!ok) {
			mic_failures++;
			if (mic_failures >= 3) {
				mic_say("three captures broke off: the microphone stays off until the run ends\n");
				break;
			}
			while (ios_wants && !mic_stopping) {
				delay_for_interval(20, NSEC_PER_MSEC);
			}
		}
	}
	lck_mtx_lock(&mic_lock);
	if (mic_active) {
		mic_active = false;
		mic_path_down();
	}
	lck_mtx_unlock(&mic_lock);
	mic_say("done\n");
	mic_thread_done = true;
	thread_terminate(current_thread());
}

/* vayu_mic_test=1: close the node the self-test opened, after three seconds. */
static void
ios_mic_test_stop(__unused void *parameter, __unused wait_result_t result)
{
	delay_for_interval(3, NSEC_PER_SEC);
	ios_wants = 0;
	thread_terminate(current_thread());
}

/*
 * The capture's thread and ring, once the codec is up: for /dev/hakios-mic when `make_node' is set (vayu_mic=1) and
 * for iOS's own input stream without it (vayu_audio2=1, whose reader is vayu_audio2_record()). The path itself comes up
 * whenever a reader asks for it (ios_wants), whichever of the two that reader is, and goes down when it stops asking.
 * The two are not exclusive at this level: whoever asks second gets the part that is still missing -- the node over a
 * thread that already runs, or the thread under a node that is already made -- so a boot that made the capture for
 * one of them (or for vayu_audio_selftest=1) can still be given the other.
 */
static void
vayu_mic_start(bool make_node)
{
	thread_t thread;
	int major;

	if (make_node ? mic_node_made : mic_thread_started) {
		return;
	}
	if (!vayu_jack_ready()) {
		say("vayu-audio: mic: the capture needs vayu_jack>=2 (the codec): not started\n");
		return;
	}
	if (mic_buf == 0) {
		say("vayu-audio: mic: the capture's own 32 KB is not there: the capture is not started\n");
		return;
	}
	if (ios_ring == NULL && kmem_alloc(kernel_map, &ios_ring_mem, IOS_RING_FRAMES * sizeof(int16_t),
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
		ios_ring = (int16_t *)ios_ring_mem;
	}
	if (ios_ring == NULL) {
		say("vayu-audio: mic: no memory for the 32 KB ring: the capture is not started\n");
		return;
	}
	if (make_node) {
		major = cdevsw_add(-1, &ios_mic_cdevsw);
		if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mic") ==
		    NULL) {
			say("vayu-audio: mic: /dev/hakios-mic cannot be made\n");
			return;
		}
		mic_node_made = true;
	}
	if (mic_thread_started) {
		/* (the node alone: the capture's thread was made for iOS's own input stream or by the selftest) */
		say("vayu-audio: mic: vayu_mic=1: /dev/hakios-mic is made over the capture that already runs\n");
		return;
	}
	mic_stopping = false;
	mic_thread_started = true;
	if (kernel_thread_start(ios_mic_thread, NULL, &thread) != KERN_SUCCESS) {
		mic_thread_started = false;
		say("vayu-audio: mic: no thread: the capture stays silent\n");
		return;
	}
	thread_deallocate(thread);
	if (!make_node) {
		say("vayu-audio: mic: the capture is made for iOS's own input stream: its samples go to the device that "
		    "asked for them (vayu_audio2=1), from AFE 0x4001 (session 2), one channel of TX7/AMIC3\n");
		return;
	}
	say("vayu-audio: mic: vayu_mic=1: /dev/hakios-mic is made; iOS's \"Codec\" input is fed from AFE 0x4001 "
	    "(session 2), one channel of TX7/AMIC3\n");
	{
		uint32_t test = 0;
		thread_t stopper;

		/*
		 * vayu_mic_test=1: open the node for three seconds at boot. The capture's path is lazy -- it comes
		 * up in ios_mic_thread() only when ios_wants is set -- so without an app that records, a whole log
		 * says nothing about AFE/codec/ASM/ADM (215010-run.log: the node is made at 7867 and never opened,
		 * and Voice Memos' silence cannot be attributed). This makes the kernel prove the path and print
		 * the peaks by itself; ios_wants = 0 afterwards takes it down the normal way.
		 */
		if (PE_parse_boot_argn("vayu_mic_test", &test, sizeof(test)) && test == 1) {
			say("vayu-audio: mic: vayu_mic_test=1: opening /dev/hakios-mic for 3 s\n");
			ios_wants = 1;
			if (kernel_thread_start(ios_mic_test_stop, NULL, &stopper) == KERN_SUCCESS) {
				thread_deallocate(stopper);
			}
		}
	}
}

/* On the way back to the loader: the path down before the DSP stops. */
static void
vayu_mic_quiesce(void)
{
	if (!mic_thread_started) {
		return;
	}
	mic_stopping = true;
	say("vayu-audio: mic: stopping the capture for the way back to the loader\n");
	/* The feed loop looks at this every 2 ms: let it leave the reads before the DSP is stopped. */
	for (unsigned ms = 0; ms < 100 && mic_active; ms++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	/*
	 * Then take the capture's own path down here, once. A try: the loader's way out has interrupts off and
	 * the other processors stopped, so a thread that holds the lock is not going to give it back;
	 * mic_path_live makes whichever of the two comes second do nothing.
	 */
	if (lck_mtx_try_lock(&mic_lock)) {
		if (mic_path_live) {
			mic_path_down_quiet();
		}
		mic_active = false;
		lck_mtx_unlock(&mic_lock);
	} else {
		say("vayu-audio: mic: the feed's thread has the capture's state; the DSP's reset follows\n");
	}
	mic_space_held = false;
	say("vayu-audio: mic: stopped%s\n", mic_thread_done ? "" : " (its thread is on its way out)");
}

/* vayu_sound=1|2|3|6 (see the top of this section); everything taken down again, in reverse. */
static bool
step_sound(uint32_t sound, uint32_t secs)
{
	bool ok;

	if (sound == 6) {
		return step_mic();
	}
	crumb("4: vayu_sound=%u: %s", sound, sound == 5 ? "port, stream, what iOS plays, the guard and the watcher" :
	    sound == 4 ? "port, stream and what iOS plays; the amplifiers off" :
	    sound == 3 ? (amp_ear_enabled ? "port, stream, tone and both amplifiers" : "port, stream, tone and the bottom speaker's amplifier") :
	    sound == 2 ? "port, stream and tone; the amplifiers off" : "the port only");
	if (sound == 3 && !xnu_tlmm) {
		say("vayu-audio: 4: vayu_sound=3 needs vayu_audio_xnu_tlmm=1 (the amplifier is spoken to over I2C by hand): not done\n");
		return false;
	}
	hakios_smmu_lock();
	ok = space_find();
	hakios_smmu_unlock();
	if (sound >= 2 && !ok) {
		return false;
	}
	if (sound == 3) {
		if (!amp_prepare(&amp_bottom)) {
			amp_stop(&amp_bottom);
			return false;
		}
		if (amp_ear_enabled) {
			amp_prepare(&amp_ear);           /* a failure leaves the bottom speaker alone */
		}
	}
	ok = afe_on();
	if (ok && sound == 1) {
		delay_for_interval(100, NSEC_PER_MSEC);
		pin_activity();
		delay_for_interval(secs, NSEC_PER_SEC);
	} else if (ok) {
		if (buffer == 0 && kmem_alloc(kernel_map, &buffer, BUFFER_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			buffer = 0;
			ok = false;
		}
		hakios_smmu_lock();
		/*
		 * The free match register and context found above are found again under this same hold of the lock: in a
		 * boot where vayu_camera's smmu_up runs too (a combined kernel), it may have taken them in between. A
		 * mapping of ours (the capture's, when iOS already records) is reused as it is.
		 */
		ok = ok && space_ensure();
		hakios_smmu_unlock();
		if (ok) {
			buffer_address = space.passed ? (kvtophys(buffer) | AUDIO_STREAM_BITS) : (AUDIO_ADDRESSES | AUDIO_STREAM_BITS);
			ok = stream_on();
		}
		if (ok) {
			pin_activity();
			if (sound == 5) {
				uint32_t gain = speaker_gain, amp = 0, release = 11, guard_gain, quiet_ms = 3000, fade = 1;

				PE_parse_boot_argn("vayu_sound_gain", &gain, sizeof(gain));
				speaker_gain = gain > HAKIOS_GUARD_MAX_GAIN ? HAKIOS_GUARD_MAX_GAIN : gain;
				PE_parse_boot_argn("vayu_guard_release", &release, sizeof(release));    /* 11 (43 ms) .. 14 (341 ms) */
				PE_parse_boot_argn("vayu_sound_quiet_ms", &quiet_ms, sizeof(quiet_ms)); /* 0: the amplifier is never stopped */
				PE_parse_boot_argn("vayu_audio_fade", &fade, sizeof(fade));             /* 0: the digital volume in one write */
				quiet_ms = quiet_ms > 86400000 ? 86400000 : quiet_ms;
				quiet_before_off = (uint64_t)quiet_ms * NSEC_PER_MSEC;
				fade_steps = fade != 0;
				hakios_guard_set_release(release);
				PE_parse_boot_argn("vayu_audio_amp", &amp, sizeof(amp));
				bzero(&watcher, sizeof(watcher));
				amp_was_on = false;
				route_switches = 0;
				watcher.amp = amp != 0 && xnu_tlmm != 0 && !sound_amp_banned;
				watcher.target = dvc_index;
				guard_gain = (audio_route_jack && vayu_jack_keep()) ? jack_gain : speaker_gain;
				hakios_guard_configure(true, guard_gain);
				watch_level(dvc_index);
				guarded = true;
				if (audio_route_jack && vayu_jack_keep()) {
					say("vayu-audio: 5: route: guard gain %u/8 dB (headphones)\n", jack_gain);
				}
				crumb("5: the watcher: the amplifier %s (vayu_audio_amp=%u, vayu_audio_xnu_tlmm=%u); level DVC index %u (%d dB), "
				    "guard gain %u/8 dB, peak release shift %u", watcher.amp ? "IS DRIVEN" : "is NOT driven, only what would be done is said", amp,
				    xnu_tlmm, dvc_index, 2 * (int)dvc_index - 110, guard_gain, release);
			}
			ok = sound >= 4 ? feed(secs) : play(secs * 1000, sound == 3);
			guarded = false;
		}
		stream_off();
		hakios_smmu_lock();
		space_off();
		hakios_smmu_unlock();
	}
	if (sound != 5 || !audio_route_jack || !vayu_jack_keep()) {      /* (on the dynamic jack route the watcher has already shut it down) */
		amp_stop(&amp_bottom);
		amp_stop(&amp_ear);
	}
	afe_off();
	crumb("4: vayu_sound=%u %s; everything taken down", sound, ok ? "DONE" : "FAILED");
	return ok;
}

/*
 * ---- vayu_audio_selftest=1: the paths a run depends on, checked once -------------------------------------
 *
 * Nothing new touches the hardware here. The playback's check is the session the sound steps already make:
 * step_sound(2, ...) writes the 1 kHz tone this file carries (tone[], -30 dBFS, one cycle of 48 frames) period after
 * period into the DMA buffer and counts what the DSP gives back (written_done, write_errors, underflows -- the ASM
 * session's completions), with the speaker amplifiers off (a plugged-in headphone hears that second, quietly). The
 * capture's check is the path iOS's input stream and the plug-in's node use (AFE 0x4001, ASM session 2, the ring the
 * reader takes): it is asked for the way a reader asks for it, and its own counters answer -- the ASM reads done and
 * their errors while the check ran, and the frames the ring received. The other two are reads: the chip IDs of both
 * amplifiers over the I2C that vayu_audio_xnu_tlmm=1 gives this kernel (0x4c the bottom speaker's TAS2562, the right
 * channel, and 0x4d the earpiece's TAS2564, the left), and the codec's MBHC state with the number of plug events it
 * has seen (`kern.vayu_jack_gen`, vayu_jack_generation()).
 *
 * Each of the four says PASS, FAIL or SKIP and why; the last line is the run's answer. It needs vayu_audio_selftest=1
 * and vayu_audio27=1 (the family: without it nothing of this file runs), and it runs in the vayu_audio=4 branch before
 * the keep mode takes the port, once per boot.
 */

/* The playback, as a session: 1 s of the tone, the amplifiers off. 1 PASS, 0 FAIL. */
static uint32_t
selftest_play(uint32_t *periods, uint32_t *errors, uint32_t *late)
{
	uint32_t done_before = written_done, errors_before = write_errors, late_before = underflows;
	bool ok = step_sound(2, 1);

	*periods = written_done - done_before;
	*errors = write_errors - errors_before;
	*late = underflows - late_before;
	return ok && *errors == 0 && *periods >= PERIODS;
}

/*
 * The capture, asked for the way a reader asks: 2 PASS, 0 FAIL, 1 SKIP (and `why' says which). ios_wants is what the
 * feed thread looks at every 2 ms, so clearing it here takes the path down again before this returns -- the device's
 * input stream and the plug-in's node bring it up for themselves later.
 */
static uint32_t
selftest_capture(uint32_t *reads, uint32_t *errors, uint64_t *frames, const char **why)
{
	uint64_t before = ios_ring_written;
	uint32_t reads_before = mic_reads_done, errors_before = mic_read_errors;

	if (!vayu_jack_ready()) {
		*why = "the codec is not up (vayu_jack>=2)";
		return 1;
	}
	if (mic_buf == 0) {
		*why = "the capture has no buffer of its own (vayu_mic=1 or vayu_audio2=1 allocates it)";
		return 1;
	}
	vayu_mic_start(false);
	if (!mic_thread_started) {
		*why = "the capture's thread could not be made";
		return 0;
	}
	ios_mic_reader_start();
	/*
	 * The path up is a dozen DSP commands before the first read: wait for the first frames rather than for a fixed
	 * time, so that a slow bring-up is not read as a failure, and one more feed cycle after it so that the counters
	 * are a whole one's.
	 */
	for (unsigned waited = 0; waited < 3000 && ios_ring_written == before; waited += 100) {
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	delay_for_interval(100, NSEC_PER_MSEC);
	*reads = mic_reads_done - reads_before;         /* (the ASM reads of this check, not the boot's) */
	*errors = mic_read_errors - errors_before;
	*frames = ios_ring_written - before;
	ios_wants = 0;
	delay_for_interval(100, NSEC_PER_MSEC);
	return *reads != 0 && *errors == 0 && *frames != 0 ? 2 : 0;
}

/*
 * Both amplifiers over the I2C: the chip IDs at 0x4c (the bottom speaker's TAS2562, the right channel) and 0x4d (the
 * earpiece's TAS2564, the left), the register amp_prepare() reads before it writes anything. TAS_CHIPID 0x7d answers
 * 0x10 or 0x20 from a TAS2562 and 0x00 from a TAS2564 (chip_name()), so a swapped or wrong chip is a FAIL and not a
 * silent one. A chip answers only with its SDZ pin high, and book 0 page 0 have to stand for the ID to be the ID: this
 * check powers nothing and writes no page, so a chip in shutdown -- or one a run before left on another page -- is a
 * SKIP for that chip, said with the pin or the page in the way. 2 PASS, 0 FAIL, 1 SKIP.
 */
static uint32_t
selftest_amp(const char **why)
{
	static struct amp *const chips[2] = { &amp_bottom, &amp_ear };
	unsigned answered = 0, failed = 0;

	if (!xnu_tlmm) {
		*why = "this kernel does not drive the amplifiers over I2C (vayu_audio_xnu_tlmm=0)";
		return 1;
	}
	for (unsigned i = 0; i < sizeof(chips) / sizeof(chips[0]); i++) {
		struct amp *a = chips[i];
		const char *wanted = a->tas2564 ? "TAS2564" : "TAS2562";
		uint8_t page = 0xff, book = 0xff, id = 0xff;

		if (!pin_high(a->sdz_pin)) {
			*why = a->tas2564 ? "the TAS2564 is in shutdown (its SDZ pin reads low; the watcher powers it with "
			    "vayu_audio_amp=1)" : "the TAS2562 is in shutdown (its SDZ pin reads low; the watcher powers it "
			    "with vayu_audio_amp=1)";
			say("vayu-audio: selftest: %s 0x%02x: SDZ gpio%u reads low, the chip is in shutdown: not asked\n",
			    wanted, a->addr, a->sdz_pin);
			continue;
		}
		if (!register_read(a->addr, TAS_PAGE, &page) || !register_read(a->addr, TAS_BOOK, &book) || page != 0 ||
		    book != 0) {
			*why = "an amplifier stands on another book or page (the ID would need a page write)";
			say("vayu-audio: selftest: %s 0x%02x: book %#x page %#x: the chip ID is not read\n", wanted, a->addr,
			    book, page);
			continue;
		}
		if (!register_read(a->addr, TAS_CHIPID, &id)) {
			failed++;
			*why = "an amplifier does not acknowledge the read of its chip ID";
			say("vayu-audio: selftest: %s 0x%02x: no answer for the chip ID\n", wanted, a->addr);
			continue;
		}
		if (a->tas2564 ? id != 0x00 : (id != 0x10 && id != 0x20)) {
			failed++;
			*why = "an amplifier answers with the other chip's ID";
			say("vayu-audio: selftest: %s 0x%02x: chip ID %#x (%s), not a %s\n", wanted, a->addr, id, chip_name(id),
			    wanted);
			continue;
		}
		answered++;
		say("vayu-audio: selftest: %s 0x%02x: chip ID %#x: %s\n", wanted, a->addr, id, chip_name(id));
	}
	if (failed != 0) {
		return 0;
	}
	return answered == sizeof(chips) / sizeof(chips[0]) ? 2 : 1;
}

/* The jack, as the codec's MBHC has it: -1 inactive, 0 none, 1 headphones; `generation' is its plug events so far. */
static uint32_t
selftest_jack(int *state, uint32_t *generation, const char **why)
{
	if (!vayu_jack_ready()) {
		*why = "the codec is not up (vayu_jack>=2)";
		return 1;
	}
	*state = vayu_jack_state();
	*generation = vayu_jack_generation();
	if (*state < 0) {
		*why = "the codec is up but its MBHC has not reported a state";
		return 0;
	}
	return 2;
}

static void
audio_selftest(void)
{
	uint32_t periods = 0, errors = 0, late = 0, reads = 0, mic_errors = 0, generation = 0;
	uint64_t frames = 0;
	const char *why = "not run";
	int jack = -1;
	uint32_t play, capture, amp, jack_check;
	unsigned skipped;
	bool ok;

	say("vayu-audio: selftest: the playback, the capture, both amplifiers' I2C and the jack, once; the speaker "
	    "amplifiers stay off (a plugged-in headphone still hears one second of it, quietly)\n");

	play = selftest_play(&periods, &errors, &late);
	if (play != 0) {
		say("vayu-audio: selftest: PASS playback: %u periods of the 1 kHz tone at -30 dBFS back from the DSP (%u "
		    "errors, %u underflows)\n", periods, errors, late);
	} else {
		say("vayu-audio: selftest: FAIL playback: %u periods back (%u is one ring's worth), %u errors, %u "
		    "underflows: the DSP's ASM session did not take the tone\n", periods, (uint32_t)PERIODS, errors,
		    late);
	}

	capture = selftest_capture(&reads, &mic_errors, &frames, &why);
	if (capture == 2) {
		say("vayu-audio: selftest: PASS capture: %u ASM reads, %u errors, %llu frames in the ring\n", reads,
		    mic_errors, frames);
	} else if (capture == 1) {
		say("vayu-audio: selftest: SKIP capture: %s\n", why);
	} else {
		say("vayu-audio: selftest: FAIL capture: %s%u ASM reads, %u errors, %llu frames in the ring\n", why,
		    reads, mic_errors, frames);
	}

	amp = selftest_amp(&why);
	if (amp == 2) {
		say("vayu-audio: selftest: PASS the amplifiers' I2C: the TAS2562 at 0x4c and the TAS2564 at 0x4d answered "
		    "with their own chip IDs\n");
	} else if (amp == 1) {
		say("vayu-audio: selftest: SKIP the amplifiers' I2C: %s\n", why);
	} else {
		say("vayu-audio: selftest: FAIL the amplifiers' I2C: %s\n", why);
	}

	jack_check = selftest_jack(&jack, &generation, &why);
	if (jack_check == 2) {
		say("vayu-audio: selftest: PASS the jack: the MBHC says %d (%s), %u plug event(s) since boot\n", jack,
		    jack != 0 ? "something is plugged in" : "nothing is plugged in", generation);
	} else if (jack_check == 1) {
		say("vayu-audio: selftest: SKIP the jack: %s\n", why);
	} else {
		say("vayu-audio: selftest: FAIL the jack: %s\n", why);
	}

	skipped = (capture == 1) + (amp == 1) + (jack_check == 1);
	ok = play != 0 && capture != 0 && amp != 0 && jack_check != 0;
	say("vayu-audio: selftest: %s: playback %s, capture %s, the amplifiers' I2C %s, the jack %s%s\n",
	    ok ? "PASS" : "FAIL", play != 0 ? "ok" : "failed", capture == 2 ? "ok" : capture == 1 ? "skipped" : "failed",
	    amp == 2 ? "ok" : amp == 1 ? "skipped" : "failed",
	    jack_check == 2 ? "ok" : jack_check == 1 ? "skipped" : "failed",
	    skipped != 0 ? " (each skipped one says why above)" : "");
}

/* ---- voice: the q6voice services (MVM, CVS, CVP) -- a call's audio path on the DSP ------------------- */

/*
 * The application processors' part of a voice call, as Android's q6voice does it (techpack/audio
 * dsp/q6voice.c: the MVM/CVS/CVP sessions, then the AFE's TX and RX ports), in the order the DSP
 * takes it:
 *
 *   1. MVM: a passive-control session for a call the modem controls ("default volte voice" for
 *      VoLTE, "default modem voice" for CS/CSFB), or a full-control one for the loopback.
 *   2. the CVD version (MVM, VSS_IVERSION_CMD_GET): it picks the CVP create opcode (V2 before CVD
 *      2.2, V3 from it) and whether the endpoint media format parameters are sent (CVD 2.3).
 *   3. CVS: the passive stream the modem's MVS attaches to, or (loopback) a full-control stream in
 *      direction 3 -- TX and RX loopback inside the DSP, no modem and no call.
 *   4. (loopback only) MVM: ATTACH_STREAM, the CVS handle.
 *   5. CVP: a full-control vocproc whose TX leg is the AFE port 0x4001 (the codec's microphones)
 *      and whose RX leg is 0x1006 (the quaternary MI2S to the amplifiers), with pass-through
 *      topologies unless vayu_voice_topo=1, then its channel info (API 2) or device channels (API 1),
 *      the topology commit and ENABLE.
 *   6. MVM: ATTACH_VOCPROC, the CVP handle.
 *   7. MVM: START VOICE. From here the DSP runs the path; a call's frames come from and go to the
 *      modem's voice service on the CVS stream (or, in the loopback, straight back).
 *
 * Boot args (one variable per run):
 *   vayu_voice=1  the loopback: full-control MVM/CVS/CVP, no modem, no call, no dialling -- what the
 *                 microphone hears comes back out of the speaker. The proof of the whole path.
 *   vayu_voice=2  a VoLTE call: the passive sessions named "default volte voice", CVP, START VOICE.
 *   vayu_voice=3  a CS (CSFB) call: the passive sessions named "default modem voice", the same.
 *   vayu_voice=4  the passive sessions and the vocproc, no START VOICE: what does the DSP accept?
 *   vayu_voice=5  the AFE's own loopback only (no voice services at all): the microphone straight
 *                 back to the speaker inside the AFE -- what the ports and the amplifiers do when the
 *                 DSP's voice path is in question
 *   vayu_voice_secs=S      how long the path stays up (default 5, at most 60)
 *   vayu_voice_dvc=N       the speaker's digital volume index while the voice path runs (default 40,
 *                          -30 dB: in the loopback the microphone hears the speaker)
 *   vayu_voice_topo=1      the stock EC/NS uplink and default downlink topologies instead of
 *                          pass-through (needs the ACDB calibration data, see below)
 *   vayu_voice_v3=1        force the CVP V3 create (default: V3 when the CVD version is 2.2+)
 *   vayu_voice_afe_loop=1  also set the AFE's own loopback (TX port -> RX port): a proof that needs
 *                          none of the voice services, useful when they refuse
 *   vayu_voice_dev_rate=R  the device rate put in the CVP media format (default 48000; the ports
 *                          themselves are 48 kHz I2S/SLIMbus, the CVS stream 16 kHz PCM)
 *   vayu_voice_cvp_version=N, vayu_voice_cvd=NN   override what the DSP says (API 1/2, CVD 0/21/22/23)
 *   vayu_voice_fix=1      with vayu_call_audio=1 (sys/vayu_audio.h): the client follows the whole
 *                         call -- a held or multiparty one keeps the path, a VoLTE/CS change restarts
 *                         it in the other mode, and the call's route waits for its CONVERSATION
 *   vayu_voice_real=1     with vayu_call_audio=1 and vayu_call_route=1: the call's level is applied to
 *                         the amplifier the call is on, instead of only logged -- the call's index
 *                         (vayu_voice_dvc) less iOS's volume in 2 dB steps, muffled at zero, never above
 *                         the earpiece's ceiling -- and the media path's two indices are put back when
 *                         the call's path goes down (voice_begin() takes dvc_index for the call).  The
 *                         level is written while the call's path is up, from the worker's thread only.
 *
 * What a call needs beyond this, and cannot come from here:
 *   - the modem's voice service (MVS) has to attach to the CVS stream: the modem's half of the call,
 *     driven by QMI VOICE (the VOICE client's call state ACTIVE) and by IMS or CSFB registration;
 *     without a call the DSP accepts the sessions and START VOICE, and nothing is heard;
 *   - for the stock EC/NS topologies, the ACDB calibration data of the stock vendor image (the
 *     vendor partition's etc/acdbdata: the voice calibration files, one per network and device),
 *     registered with VSS_ISTREAM_CMD_REGISTER_CALIBRATION_DATA_V2 (0x11369) and
 *     VSS_IVOCPROC_CMD_REGISTER_CALIBRATION_DATA_V2 (0x11373) through mapped memory; with the
 *     pass-through topologies neither the calibration nor a call is needed for the loopback.
 *
 * The AFE ports' own format: RX 0x1006 is the sound step's I2S port (48 kHz, 16 bits, 2 channels);
 * TX 0x4001 is the codec's SLIMbus TX (TX7/TX8, channels 135/136, 48 kHz, 16 bits, 2 channels).
 * The CVP is told exactly that (channel info and, on CVD 2.3+, the endpoint media format).
 */
#define AVCS_GET_VERSIONS_RSP   0x00012906u
#define VOICE_NAME_LOOPBACK     "vayu voice loopback"
#define VOICE_NAME_VOLTE        "default volte voice"
#define VOICE_NAME_CS           "default modem voice"

static struct {
	uint16_t mvm, cvs, cvp;
	bool mvm_created, cvs_created, cvp_created;
	bool stream_attached, vocproc_attached, enabled, started;
	bool tx_started, rx_started, amp_started, afe_loopback;
	bool dsp_gone;                  /* a voice command went unanswered: the teardown stops asking */
	uint32_t cvd;                   /* the CVD version x 10 (0, 21, 22, 23): 0, not known */
	uint32_t cvp_version;           /* the CVP service's API version: 0, not known */
} voice;

static int
voice_say(const char *format, ...)
{
	char line[320];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	return say("vayu-audio: voice: %s", line);
}

/* "2.2" -> 22, "0.0" -> 0, anything else -> 0. */
static uint32_t
voice_cvd_number(const char *text)
{
	uint32_t major = 0, minor;

	if (text[0] < '0' || text[0] > '9') {
		return 0;
	}
	while (*text >= '0' && *text <= '9') {
		major = major * 10 + (uint32_t)(*text++ - '0');
	}
	if (*text++ != '.' || *text < '0' || *text > '9') {
		return 0;
	}
	minor = (uint32_t)(*text - '0');
	return major * 10 + minor;
}

/*
 * One voice command and its basic answer: true when the DSP says 0. `created', when not NULL, takes
 * the answer's source port -- the handle the DSP gives a new session (q6voice.c's callbacks:
 * voice_set_mvm_handle(v, data->src_port) and the same for CVS and CVP).
 */
static bool
voice_command(const char *what, uint8_t service, void *packet, uint32_t length, uint16_t *created)
{
	struct vayu_apr_header *header = (struct vayu_apr_header *)packet;
	bool ok;
	uint32_t token;

	if (created != NULL) {
		*created = 0;
	}
	lck_mtx_lock(&apr_lock);
	token = apr_next_token++;
	header->token = token;
	if (!apr_ask_raw(packet, length, token, 1000)) {
		voice_say("%s (opcode %#x to service %u): NO ANSWER\n", what, header->opcode, service);
		voice.dsp_gone = true;
		lck_mtx_unlock(&apr_lock);
		return false;
	}
	voice.dsp_gone = false;
	if (apr_answer.opcode == APR_BASIC_RSP_RESULT && apr_answer.words[0] == header->opcode) {
		ok = apr_answer.words[1] == 0;
		voice_say("%s (opcode %#x): %s%s\n", what, header->opcode, ok ? "done" : "REFUSED: ",
		    ok ? "" : dsp_error(apr_answer.words[1]));
		if (ok && created != NULL) {
			*created = apr_answer.from_port;
		}
		lck_mtx_unlock(&apr_lock);
		return ok;
	}
	voice_say("%s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", what, apr_answer.opcode,
	    apr_answer.length, apr_answer.words[0], apr_answer.words[1]);
	lck_mtx_unlock(&apr_lock);
	return false;
}

/* The same for a command whose answer is a string (the CVD version), not a basic result. */
static bool
voice_command_text(const char *what, uint8_t service, void *packet, uint32_t length, uint32_t wanted, char *text,
    size_t text_size)
{
	struct vayu_apr_header *header = (struct vayu_apr_header *)packet;
	uint32_t copy, token;

	text[0] = '\0';
	lck_mtx_lock(&apr_lock);
	token = apr_next_token++;
	header->token = token;
	if (!apr_ask_raw(packet, length, token, 1000)) {
		voice_say("%s: NO ANSWER\n", what);
		lck_mtx_unlock(&apr_lock);
		return false;
	}
	if (apr_answer.opcode != wanted) {
		voice_say("%s: an answer not expected: opcode %#x (wanted %#x)\n", what, apr_answer.opcode, wanted);
		lck_mtx_unlock(&apr_lock);
		return false;
	}
	copy = apr_answer.length < text_size - 1 ? apr_answer.length : (uint32_t)text_size - 1;
	memcpy(text, apr_answer.words, copy);
	text[copy] = '\0';
	lck_mtx_unlock(&apr_lock);
	voice_say("%s: \"%s\"\n", what, text);
	return true;
}

/*
 * Which of the voice services the core says it has, and their API versions (AVCS_GET_VERSIONS; the
 * answer is struct avcs_fwk_ver_info: five words of build version and the service count, then three
 * words -- service id, API version, branch version -- each; apr_audio-v2.h:9975-10034).
 */
static bool
voice_services(uint32_t *mvm, uint32_t *cvs, uint32_t *cvp)
{
	bool have_mvm = false, have_cvs = false, have_cvp = false, answered;
	uint32_t count = 0;

	*mvm = *cvs = *cvp = 0;
	lck_mtx_lock(&apr_lock);
	answered = apr_ask(APR_SVC_ADSP_CORE, 0, AVCS_GET_VERSIONS, NULL, 0, 1000) &&
	    apr_answer.opcode == AVCS_GET_VERSIONS_RSP;
	if (answered && apr_answer.length >= 20) {
		count = apr_answer.words[4];
		if (count > (apr_answer.length / 4 - 5) / 3) {
			count = (apr_answer.length / 4 - 5) / 3;
		}
		for (uint32_t i = 0; i < count; i++) {
			uint32_t id = apr_answer.words[5 + i * 3];
			uint32_t version = apr_answer.words[6 + i * 3];

			if (id == VAPR_SVC_MVM) {
				*mvm = version;
				have_mvm = true;
			} else if (id == VAPR_SVC_CVS) {
				*cvs = version;
				have_cvs = true;
			} else if (id == VAPR_SVC_CVP) {
				*cvp = version;
				have_cvp = true;
			}
		}
	}
	lck_mtx_unlock(&apr_lock);
	if (!answered) {
		voice_say("the core did not answer AVCS_GET_VERSIONS: the voice services' versions are unknown\n");
		return false;
	}
	voice_say("the core's list: %u services; MVM %u%s, CVS %u%s, CVP %u%s\n", count, *mvm,
	    have_mvm ? "" : " (not listed)", *cvs, have_cvs ? "" : " (not listed)", *cvp,
	    have_cvp ? "" : " (not listed)");
	return have_mvm && have_cvs && have_cvp;
}

/*
 * The two AFE legs: RX 0x1006 (the I2S port and the speaker's amplifier; the earpiece's too with
 * vayu_audio_ear=1) and TX 0x4001 (the codec's microphones over SLIMbus). The ports are the sound
 * step's own functions; the amplifier follows only when this port is allowed to write TLMM.
 */
static bool
voice_ports_up(uint16_t rx_port, uint16_t tx_port)
{
	bool ok;

	if (rx_port != PORT) {
		voice_say("RX port %#x is not the one this port knows (%#x): not started\n", rx_port, PORT);
		return false;
	}
	ok = afe_port_start_mi2s();
	if (!ok) {
		voice_say("the RX port %#x did not start\n", PORT);
		return false;
	}
	voice.rx_started = true;
	if (xnu_tlmm) {
		if (!amp_prepare(&amp_bottom) || !amp_start(&amp_bottom)) {
			voice_say("the speaker's amplifier did not come up: the downlink runs, nothing is heard\n");
			amp_stop(&amp_bottom);
		} else {
			voice.amp_started = true;
		}
		if (amp_ear_enabled && (!amp_prepare(&amp_ear) || !amp_start(&amp_ear))) {
			voice_say("the earpiece's amplifier did not come up (the bottom speaker is unaffected)\n");
			amp_stop(&amp_ear);
		}
	} else {
		voice_say("vayu_audio_xnu_tlmm=0: the amplifier is not driven, nothing is heard\n");
	}
	if (tx_port != mic_port_id) {
		voice_say("TX port %#x is not the codec's microphone port (%#x)\n", tx_port, mic_port_id);
		return false;
	}
	if (!vayu_jack_ready() || !vayu_jack_mic_on()) {
		voice_say("the codec's microphone path did not come up (vayu_jack>=2 and the codec's J9?)\n");
		return false;
	}
	if (!mic_afe_on()) {
		voice_say("the microphone's AFE port %#x did not start\n", mic_port_id);
		vayu_jack_mic_off();
		return false;
	}
	voice.tx_started = true;
	voice_say("the AFE legs: RX %#x (I2S, 48 kHz, 2 x 16 bits) and TX %#x (SLIMbus TX7/TX8, 135/136, 48 kHz)\n",
	    PORT, mic_port_id);
	return true;
}

static void
voice_ports_down(uint16_t tx_port)
{
	uint16_t stop[2] = { tx_port, 0 };

	if (voice.tx_started) {
		if (!command("voice: the microphone's port, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop,
		    sizeof(stop), 0)) {
			voice_say("the microphone's port %#x did not stop\n", tx_port);
		}
		mic_port_on = false;
		voice.tx_started = false;
	}
	vayu_jack_mic_off();
	if (voice.amp_started) {
		amp_stop(&amp_bottom);
		amp_stop(&amp_ear);
		voice.amp_started = false;
	}
	if (voice.rx_started) {
		afe_port_stop(PORT);
		voice.rx_started = false;
	}
}

/* 7. START VOICE (also the retry of a passive session while the call comes up). */
static bool
voice_start(void)
{
	struct vapr_bare bare;
	uint32_t length = vapr_build_bare(&bare, VAPR_SVC_MVM, 0, voice.mvm, 0, VAPR_MVM_START_VOICE);

	if (!voice_command("START VOICE", VAPR_SVC_MVM, &bare, length, NULL)) {
		return false;
	}
	voice.started = true;
	return true;
}

/* 1-7 above: the sessions and the vocproc, up to START VOICE (not in mode 4). */
static bool
voice_create(uint32_t mode, uint16_t rx_port, uint16_t tx_port, uint32_t topo_tx, uint32_t topo_rx, uint32_t dev_rate,
    uint32_t force_v3)
{
	struct vapr_session_create session;
	struct vapr_cvs_create cvs;
	struct vapr_cvp_create cvp;
	struct vapr_handle handle;
	struct vapr_bare bare;
	const uint8_t map_rx[VAPR_CHANNELS_MAX] = { 1, 2, 0, 0, 0, 0, 0, 0 };
	const uint8_t map_tx[VAPR_CHANNELS_MAX] = { 1, 2, 0, 0, 0, 0, 0, 0 };
	const char *name = mode == 1 ? VOICE_NAME_LOOPBACK : (mode == 2 ? VOICE_NAME_VOLTE : VOICE_NAME_CS);
	char text[64];
	char what[192];
	uint32_t length, opcode;

	/* 1. MVM */
	opcode = mode == 1 ? VAPR_MVM_CREATE_FULL : VAPR_MVM_CREATE_PASSIVE;
	length = vapr_build_session_create(&session, VAPR_SVC_MVM, 0, 0, 0, opcode, name);
	if (!voice_command("the MVM session", VAPR_SVC_MVM, &session, length, &voice.mvm)) {
		return false;
	}
	voice.mvm_created = true;
	voice_say("the MVM handle is %u\n", voice.mvm);

	/* 2. the CVD version */
	length = vapr_build_bare(&bare, VAPR_SVC_MVM, 0, 0, 0, VAPR_VERSION_GET);
	if (voice_command_text("the CVD version", VAPR_SVC_MVM, &bare, length, VAPR_VERSION_RSP, text, sizeof(text))) {
		if (voice.cvd == 0) {                   /* (vayu_voice_cvd=NN keeps its value) */
			voice.cvd = voice_cvd_number(text);
		}
	} else {
		voice_say("the CVD version is not known: the CVP V2 create is used (CVD 0.0's), no media format\n");
	}

	/* 3. CVS */
	if (mode == 1) {
		length = vapr_build_cvs_create(&cvs, 0, 0, VAPR_DIRECTION_LOOPBACK, VAPR_MEDIA_PCM_16K, VAPR_MEDIA_PCM_16K,
		    VAPR_NETWORK_VOIP, name);
		if (!voice_command("the CVS stream (direction 3: TX and RX loopback)", VAPR_SVC_CVS, &cvs, length,
		    &voice.cvs)) {
			return false;
		}
	} else {
		length = vapr_build_session_create(&session, VAPR_SVC_CVS, 0, 0, 0, VAPR_CVS_CREATE_PASSIVE, name);
		if (!voice_command("the CVS stream (passive)", VAPR_SVC_CVS, &session, length, &voice.cvs)) {
			return false;
		}
	}
	voice.cvs_created = true;
	voice_say("the CVS handle is %u\n", voice.cvs);

	/* 3b. a passive session is the modem's: the MVM is told so (q6voice.c:846-864, only for non-VoIP) */
	if (mode != 1) {
		struct vapr_flag dual;

		length = vapr_build_flag(&dual, VAPR_SVC_MVM, 0, voice.mvm, 0, VAPR_MVM_SET_POLICY_DUAL_CONTROL, 1);
		if (!voice_command("the MVM, dual control (the modem is the controller)", VAPR_SVC_MVM, &dual, length,
		    NULL)) {
			voice_say("dual control was refused: continuing (the modem's call may still attach)\n");
		}
	}

	/* 4. the loopback's stream has no modem: the MVM is attached to it here */
	if (mode == 1) {
		length = vapr_build_handle(&handle, VAPR_SVC_MVM, 0, voice.mvm, 0, VAPR_MVM_ATTACH_STREAM, voice.cvs);
		if (!voice_command("the MVM, attached to the CVS stream", VAPR_SVC_MVM, &handle, length, NULL)) {
			return false;
		}
		voice.stream_attached = true;
	}

	/* 5. CVP */
	opcode = (force_v3 != 0 || voice.cvd >= 22) ? VAPR_CVP_CREATE_V3 : VAPR_CVP_CREATE_V2;
	length = vapr_build_cvp_create(&cvp, 0, 0, opcode, VAPR_DIRECTION_TX_RX, tx_port, topo_tx, rx_port, topo_rx,
	    VAPR_PROFILE_NONE, VAPR_VOCPROC_EC_INT, VAPR_PORT_NONE, name);
	snprintf(what, sizeof(what), "the CVP session (TX %#x topology %#x, RX %#x topology %#x, %s)", tx_port, topo_tx,
	    rx_port, topo_rx, opcode == VAPR_CVP_CREATE_V3 ? "V3" : "V2");
	if (!voice_command(what, VAPR_SVC_CVP, &cvp, length, &voice.cvp)) {
		return false;
	}
	voice.cvp_created = true;
	voice_say("the CVP handle is %u\n", voice.cvp);

	/*
	 * The vocproc's channel description: API 2 (channel info, 0x1328E/0x1328F) when the service says
	 * it has it, API 1 (TOPOLOGY_SET_DEV_CHANNELS) otherwise. Both are best effort: with pass-through
	 * topologies the CVP runs without them.
	 */
	if (voice.cvp_version >= 2) {
		struct vapr_channel_info info;

		length = vapr_build_channel_info(&info, 0, voice.cvp, 0, VAPR_PARAM_RX_CHANNEL_INFO, 2, 16, map_rx);
		if (!voice_command("the vocproc's RX channel info (2 channels, 16 bits)", VAPR_SVC_CVP, &info, length, NULL)) {
			voice_say("the RX channel info was refused: continuing (pass-through does not need it)\n");
		}
		length = vapr_build_channel_info(&info, 0, voice.cvp, 0, VAPR_PARAM_TX_CHANNEL_INFO, 2, 16, map_tx);
		if (!voice_command("the vocproc's TX channel info (2 channels, 16 bits)", VAPR_SVC_CVP, &info, length, NULL)) {
			voice_say("the TX channel info was refused: continuing (pass-through does not need it)\n");
		}
	} else {
		struct vapr_dev_channels channels;

		length = vapr_build_dev_channels(&channels, 0, voice.cvp, 0, 2, 2);
		if (!voice_command("the vocproc's device channels (2 TX, 2 RX)", VAPR_SVC_CVP, &channels, length, NULL)) {
			voice_say("the device channels were refused: continuing (pass-through does not need them)\n");
		}
	}
	if (voice.cvd >= 23) {
		struct vapr_media_format format;

		length = vapr_build_media_format(&format, 0, voice.cvp, 0, VAPR_PARAM_RX_PORT_MEDIA_INFO, rx_port, 2, 16,
		    dev_rate, map_rx);
		if (!voice_command("the RX endpoint media format (2 channels, 16 bits, the device rate)", VAPR_SVC_CVP, &format,
		    length, NULL)) {
			voice_say("the RX media format was refused: continuing\n");
		}
		length = vapr_build_media_format(&format, 0, voice.cvp, 0, VAPR_PARAM_TX_PORT_MEDIA_INFO, tx_port, 2, 16,
		    dev_rate, map_tx);
		if (!voice_command("the TX endpoint media format (2 channels, 16 bits, the device rate)", VAPR_SVC_CVP, &format,
		    length, NULL)) {
			voice_say("the TX media format was refused: continuing\n");
		}
	}

	length = vapr_build_bare(&bare, VAPR_SVC_CVP, 0, voice.cvp, 0, VAPR_CVP_TOPOLOGY_COMMIT);
	if (!voice_command("the CVP topology, committed", VAPR_SVC_CVP, &bare, length, NULL)) {
		return false;
	}
	length = vapr_build_bare(&bare, VAPR_SVC_CVP, 0, voice.cvp, 0, VAPR_CVP_ENABLE);
	if (!voice_command("the vocproc, enabled", VAPR_SVC_CVP, &bare, length, NULL)) {
		return false;
	}
	voice.enabled = true;

	/* 6. the vocproc in the MVM */
	length = vapr_build_handle(&handle, VAPR_SVC_MVM, 0, voice.mvm, 0, VAPR_MVM_ATTACH_VOCPROC, voice.cvp);
	if (!voice_command("the MVM, the vocproc attached", VAPR_SVC_MVM, &handle, length, NULL)) {
		return false;
	}
	voice.vocproc_attached = true;

	/* 7. START VOICE */
	if (mode != 4) {
		if (!voice_start()) {
			if (mode == 1) {
				return false;
			}
			voice_say("START VOICE was not taken yet: it is retried while the window is open "
			    "(the modem's call may not be up)\n");
		}
	}
	return true;
}

/* Everything voice_create took, in reverse; every step is tried, so a failure leaves nothing behind. */
static void
voice_destroy(void)
{
	struct vapr_handle handle;
	struct vapr_bare bare;
	uint32_t length;

	if (!voice.dsp_gone && voice.started) {
		length = vapr_build_bare(&bare, VAPR_SVC_MVM, 0, voice.mvm, 0, VAPR_MVM_STOP_VOICE);
		voice_command("STOP VOICE", VAPR_SVC_MVM, &bare, length, NULL);
		voice.started = false;
	}
	if (!voice.dsp_gone && voice.vocproc_attached) {
		length = vapr_build_handle(&handle, VAPR_SVC_MVM, 0, voice.mvm, 0, VAPR_MVM_DETACH_VOCPROC, voice.cvp);
		voice_command("the vocproc, detached", VAPR_SVC_MVM, &handle, length, NULL);
		voice.vocproc_attached = false;
	}
	if (!voice.dsp_gone && voice.enabled) {
		length = vapr_build_bare(&bare, VAPR_SVC_CVP, 0, voice.cvp, 0, VAPR_CVP_DISABLE);
		voice_command("the vocproc, disabled", VAPR_SVC_CVP, &bare, length, NULL);
		voice.enabled = false;
	}
	if (!voice.dsp_gone && voice.cvp_created) {
		length = vapr_build_bare(&bare, VAPR_SVC_CVP, 0, voice.cvp, 0, VAPR_DESTROY_SESSION);
		voice_command("the CVP session, destroyed", VAPR_SVC_CVP, &bare, length, NULL);
		voice.cvp_created = false;
	}
	if (!voice.dsp_gone && voice.stream_attached) {
		length = vapr_build_handle(&handle, VAPR_SVC_MVM, 0, voice.mvm, 0, VAPR_MVM_DETACH_STREAM, voice.cvs);
		voice_command("the stream, detached", VAPR_SVC_MVM, &handle, length, NULL);
		voice.stream_attached = false;
	}
	if (!voice.dsp_gone && voice.cvs_created) {
		length = vapr_build_bare(&bare, VAPR_SVC_CVS, 0, voice.cvs, 0, VAPR_DESTROY_SESSION);
		voice_command("the CVS session, destroyed", VAPR_SVC_CVS, &bare, length, NULL);
		voice.cvs_created = false;
	}
	if (!voice.dsp_gone && voice.mvm_created) {
		length = vapr_build_bare(&bare, VAPR_SVC_MVM, 0, voice.mvm, 0, VAPR_DESTROY_SESSION);
		voice_command("the MVM session, destroyed", VAPR_SVC_MVM, &bare, length, NULL);
		voice.mvm_created = false;
	}
	if (voice.dsp_gone) {
		voice_say("the DSP has not answered: what was left of the sessions is not asked for (they die with it); "
		    "the ports and the amplifiers are still taken down\n");
	}
}

/*
 * The AFE's own loopback (AFE_MODULE_LOOPBACK, AFE_PARAM_ID_LOOPBACK_CONFIG): TX port -> RX port
 * inside the AFE, no voice service involved (q6afe.c:4371-4428, apr_audio-v2.h:1661-1705). The
 * diagnostic of last resort: if this plays the microphone, the two ports and the amplifiers are
 * right and only the voice services are in question.
 */
static bool
voice_afe_loopback(bool on, uint16_t tx_port, uint16_t rx_port)
{
	struct vapr_afe_loopback loopback = { VAPR_AFE_LOOPBACK_MINOR, rx_port, VAPR_AFE_LOOPBACK_MODE_DEFAULT, on ? 1 : 0,
		                              0 };

	return afe_port_param(on ? "voice: the AFE's own loopback, TX -> RX" : "voice: the AFE's loopback, off", tx_port,
	    VAPR_AFE_MODULE_LOOPBACK, VAPR_AFE_PARAM_LOOPBACK_CONFIG, &loopback, sizeof(loopback));
}

/*
 * The voice path in two halves, "up" and "down".  step_voice() (boot-arg vayu_voice=N) does up,
 * waits its seconds, does down.  With vayu_call_audio=1 the QMI VOICE client's thread
 * (bsd/dev/vayu_voice.c) does up when a call goes into CONVERSATION and down when the call is over,
 * and the audio thread below holds the codec and the DSP for it instead of finishing them after the
 * sound step.  The two paths share the `voice' struct below, hence voice_busy.
 */
struct voice_parms {
	uint32_t secs;                  /* vayu_voice_secs: the step's window, and START VOICE's retry limit */
	uint32_t topo;
	uint32_t v3;
	uint32_t afe_loop;
	uint32_t dev_rate;
	uint32_t dvc;
	uint16_t rx_port;
	uint16_t tx_port;
	uint64_t began;
};

static bool voice_busy;                 /* the voice struct is in use: step_voice() or the call's worker */
static volatile bool steps_busy;        /* the audio thread's sound step is up: its AFE ports are not free */
static bool call_audio;                 /* vayu_call_audio=1: the path follows the QMI call state */
static uint32_t call_audio_secs = 3600; /* vayu_call_audio_secs: how long the codec and the DSP are held */
static uint32_t call_audio_forced;      /* vayu_call_audio_mode=2|3: the path, whatever the call reports */
static uint32_t call_audio_retry = 30;  /* vayu_call_audio_retry: START VOICE's retry window, seconds */
static volatile uint32_t call_audio_pending;    /* what the client asked: 0 none, 1 up, 2 down */
static volatile uint32_t call_audio_want;       /* the path mode asked for: 2 or 3 */
static volatile bool call_audio_up;             /* the worker's path is up */
/* vayu_voice_fix=1 (sys/vayu_voice.h): the mode the client asked for after the path went down. */
static volatile uint32_t call_audio_next;
static bool call_fix;                   /* vayu_voice_fix=1: the client follows the call's whole life */
/*
 * vayu_call_route=1: the call's downlink is a route, as on an iPhone, instead of always the bottom
 * speaker.  It starts on the earpiece (TAS2564 at 0x4d, the receiver) and follows CommCenter's
 * SetAudioPath on Apple's audio service 0xE1 (bsd/dev/vayu_voice.c, vayu_call_bb=1).  The QMI
 * downlink values are CommCenter's (getQmiDownLinkAudioPath, 20F66 0x1f0dd03ec: 1..10); which of
 * them is the receiver and which the speaker is not named anywhere this port could read, so the
 * two are boot-args learned from a run (the log prints every value CommCenter sends):
 *   vayu_call_dl_receiver=N   the downlink value that means the receiver (default: none)
 *   vayu_call_dl_speaker=N    the downlink value that means the loudspeaker (default: none)
 * A value that is neither keeps the route as it is.
 */
static uint32_t call_route_arg;                 /* vayu_call_route=1 */
static uint32_t call_dl_receiver = 0xffffffffu; /* vayu_call_dl_receiver */
static uint32_t call_dl_speaker = 0xffffffffu;  /* vayu_call_dl_speaker */
static volatile uint32_t call_route_want;       /* 0: as before (bottom speaker), 1 the earpiece, 2 the speaker */
static uint32_t call_route_have;                /* what the amplifiers are set for (the worker's) */
/*
 * vayu_voice_real=1 (sys/vayu_voice.h): the call's level is APPLIED, not only logged.  CommCenter's
 * SetVolume on Apple's audio service 0xE1 names a stream and a gain; nothing this port could read
 * gives that gain's scale, so the level a call runs at is the call's own index (vayu_voice_dvc, 40 =
 * -30 dB) less iOS's volume (hakios_audio_volume(), 2 dB a step, 16 eighths of a dB each) -- the level
 * the user set -- and muffled to silence at zero.  On the earpiece it never goes above that chip's own
 * ceiling (vayu_audio_ear_dvc).  CommCenter's gain only says WHEN to apply it again, because a
 * SetVolume is what the user's volume buttons reach.  The media path's two indices are saved before
 * the call's path comes up and put back when it goes down: voice_begin() takes dvc_index for the call.
 */
static bool call_real;                          /* vayu_voice_real=1 */
static volatile bool call_level_want;           /* a level is owed to the call's amplifier */
static uint32_t call_level_said = 0xffffffffu;  /* the index the amplifier was last told (0xffffffff: none) */
static uint32_t call_level_media, call_level_media_ear;  /* dvc_index and ear_dvc_index before the call */
static bool call_level_saved;
static uint8_t call_volume_source, call_volume_gain;     /* the last SetVolume, for the log */

static bool
voice_begin(uint32_t mode, struct voice_parms *p)
{
	uint32_t topo_tx = VAPR_TOPOLOGY_NONE, topo_rx = VAPR_TOPOLOGY_NONE;
	uint32_t forced_cvp = 0, forced_cvd = 0, mvm_version = 0, cvs_version = 0, cvp_version = 0;
	bool ok, listed;

	p->secs = 5;
	p->topo = 0;
	p->v3 = 0;
	p->afe_loop = 0;
	p->dev_rate = 48000;
	p->dvc = 40;
	p->rx_port = PORT;
	p->tx_port = MIC_AFE_PORT;
	PE_parse_boot_argn("vayu_voice_secs", &p->secs, sizeof(p->secs));
	PE_parse_boot_argn("vayu_voice_topo", &p->topo, sizeof(p->topo));
	PE_parse_boot_argn("vayu_voice_v3", &p->v3, sizeof(p->v3));
	PE_parse_boot_argn("vayu_voice_afe_loop", &p->afe_loop, sizeof(p->afe_loop));
	PE_parse_boot_argn("vayu_voice_dev_rate", &p->dev_rate, sizeof(p->dev_rate));
	PE_parse_boot_argn("vayu_voice_cvp_version", &forced_cvp, sizeof(forced_cvp));
	PE_parse_boot_argn("vayu_voice_cvd", &forced_cvd, sizeof(forced_cvd));
	if (p->dev_rate != 8000 && p->dev_rate != 16000 && p->dev_rate != 48000) {
		p->dev_rate = 48000;
	}
	/*
	 * The loopback is the microphone hearing the speaker: -30 dB (DVC index 40) unless asked
	 * otherwise, never above vayu_audio_dvc's cap. The earpiece keeps its own EAR_DVC_DEFAULT.
	 */
	PE_parse_boot_argn("vayu_voice_dvc", &p->dvc, sizeof(p->dvc));
	dvc_index = p->dvc > dvc_most ? dvc_most : p->dvc;
	if (p->secs == 0) {
		p->secs = 1;
	}
	p->secs = p->secs > 60 ? 60 : p->secs;
	if (p->topo != 0) {
		topo_tx = VAPR_TOPOLOGY_TX_SM_ECNS_V2;
		topo_rx = VAPR_TOPOLOGY_RX_DEFAULT;
	}

	voice.dsp_gone = false;
	voice_say("vayu_voice=%u: %s, %u s, topologies %s\n", mode,
	    mode == 1 ? "the loopback (MVM/CVS full control, direction 3): no modem, no call" :
	    mode == 2 ? "a VoLTE call (MVM/CVS passive, \"default volte voice\")" :
	    mode == 3 ? "a CS/CSFB call (MVM/CVS passive, \"default modem voice\")" :
	    mode == 4 ? "the passive sessions only, no START VOICE" :
	    "the AFE's own loopback only (no voice services)", p->secs, p->topo != 0 ? "EC/NS + default" : "pass-through");
	if (mic_ios) {
		if (call_mic_share == 0) {
			voice_say("vayu_mic=1 owns the microphone's port %#x: vayu_voice is not done (drop vayu_mic)\n", mic_port_id);
			return false;
		}
		mic_paused_for_call = true;
		for (unsigned ms = 0; ms < VAYU_CALL_MIC_PAUSE_TIMEOUT_MS && mic_active; ms += VAYU_CALL_MIC_PAUSE_POLL_MS) {
			delay_for_interval(VAYU_CALL_MIC_PAUSE_POLL_MS, NSEC_PER_MSEC);
		}
		voice_say("vayu_call_mic_share=1: paused /dev/hakios-mic (active=%u) so q6voice owns AFE %#x\n",
		    mic_active ? 1u : 0u, mic_port_id);
	}
	if (!vayu_jack_ready()) {
		mic_paused_for_call = false;
		voice_say("the codec is not up: vayu_voice needs vayu_jack>=2 (the microphones are its SLIMbus TX)\n");
		return false;
	}

	listed = voice_services(&mvm_version, &cvs_version, &cvp_version);
	if (!listed) {
		voice_say("the core does not list all three voice services: the commands are tried anyway\n");
	}
	voice.cvp_version = forced_cvp != 0 ? forced_cvp : cvp_version;
	voice.cvd = forced_cvd;
	voice_say("the services' versions: MVM %u, CVS %u, CVP %u (using CVP API %u); CVD %u\n", mvm_version,
	    cvs_version, cvp_version, voice.cvp_version, voice.cvd);

	ok = voice_ports_up(p->rx_port, p->tx_port);
	p->began = mach_absolute_time();
	if (ok && mode != 5) {
		ok = voice_create(mode, p->rx_port, p->tx_port, topo_tx, topo_rx, p->dev_rate, p->v3);
	}
	if (!ok) {
		voice_say("FAILED: the voice path is not up (see the line above)\n");
		voice_destroy();
		voice_ports_down(p->tx_port);
		mic_paused_for_call = false;
		return false;
	}
	if (p->afe_loop || mode == 5) {
		if (!voice_afe_loopback(true, p->tx_port, p->rx_port)) {
			voice_say("the AFE's own loopback was refused; the DSP's voice path is unaffected\n");
		} else {
			voice.afe_loopback = true;
		}
	}
	return true;
}

/* True once the START VOICE retries have had their window (from the moment the ports went up). */
static bool
voice_start_give_up(struct voice_parms *p, uint32_t window_s)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - p->began, &ns);
	return ns >= (uint64_t)window_s * NSEC_PER_SEC;
}

/* The READY line, once START VOICE has had its retries. */
static void
voice_ready(uint32_t mode, struct voice_parms *p)
{
	if (mode == 5) {
		voice_say("READY (AFE loopback only): TX %#x -> RX %#x; %s; %s\n", p->tx_port, p->rx_port,
		    voice.afe_loopback ? "the AFE's loopback is set" : "the AFE's loopback was REFUSED",
		    voice.amp_started ? "the amplifiers are on" : "the amplifiers are off");
	} else {
		voice_say("READY: MVM %u, CVS %u, CVP %u; TX %#x -> RX %#x; %s; %s; %s\n", voice.mvm, voice.cvs,
		    voice.cvp, p->tx_port, p->rx_port, voice.started ? "START VOICE accepted" : "START VOICE not sent",
		    voice.stream_attached ? "the MVM is attached to the loopback stream" : "the stream is the modem's",
		    voice.amp_started ? "the amplifiers are on" : "the amplifiers are off");
	}
	if (voice.started && mode == 1) {
		voice_say("the loopback runs: what the microphone hears comes back out of the speaker for %u s\n", p->secs);
	}
}

static void
voice_end(struct voice_parms *p)
{
	if (voice.afe_loopback) {
		voice_afe_loopback(false, p->tx_port, p->rx_port);
		voice.afe_loopback = false;
	}
	voice_destroy();
	voice_ports_down(p->tx_port);
	voice_say("DONE: the voice path is down; APR sent %u packets, received %u\n", apr_out, apr_in);
}

static bool
step_voice(uint32_t mode)
{
	struct voice_parms p;

	voice_busy = true;
	if (!voice_begin(mode, &p)) {
		voice_busy = false;
		return false;
	}
	/*
	 * A passive session's START VOICE may be too early while the modem is still bringing the call
	 * up: it is asked again every two seconds until the window closes (mode 2/3 only; the loopback
	 * has no call to wait for, and mode 4 never starts the voice).
	 */
	if (!voice.started && (mode == 2 || mode == 3)) {
		for (;;) {
			uint64_t ns;

			if (voice_start_give_up(&p, p.secs)) {
				break;
			}
			delay_for_interval(2, NSEC_PER_SEC);
			if (voice_start()) {
				uint64_t at = 0;

				absolutetime_to_nanoseconds(mach_absolute_time() - p.began, &ns);
				at = ns / NSEC_PER_MSEC;
				voice_say("START VOICE taken on the retry, %llu ms into the window\n", at);
				break;
			}
		}
	}
	voice_ready(mode, &p);
	for (;;) {
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - p.began, &ns);
		if (ns >= (uint64_t)p.secs * NSEC_PER_SEC) {
			break;
		}
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	voice_end(&p);
	voice_busy = false;
	mic_paused_for_call = false;
	return true;
}

/* ---- the call client's side (vayu_call_audio=1) ------------------------------------------------- */

void
vayu_audio_call_audio_start(uint32_t path_mode)
{
	if (!call_audio) {
		return;
	}
	if (call_audio_forced != 0) {
		path_mode = call_audio_forced;
	}
	if (path_mode != 2 && path_mode != 3) {
		path_mode = 2;
	}
	if (call_audio_up || call_audio_pending == 1) {
		return;                         /* (the path is up, or already asked for) */
	}
	call_audio_want = path_mode;
	/*
	 * vayu_voice_fix=1 and vayu_voice_real=1: the client asks for the path before the call is
	 * answered too (a held call and a second call keep it; with vayu_voice_real=1 it is asked for at
	 * the call's first report), so the call's route is not taken here -- the ringtone owns the
	 * amplifiers until vayu_audio_call_audio_conversation(1) says the call is up.
	 */
	if (!call_fix && !call_real && call_route_arg != 0 && call_route_want == 0) {
		call_route_want = 1;            /* a call starts on the receiver, as an iPhone's does */
	}
	call_audio_pending = 1;
}

/*
 * vayu_voice_fix=1 or vayu_voice_real=1: the modem's call moved between VoLTE and CS while the path
 * is up (the client reads the call's mode and type).  The passive sessions' names are the modem's half's, so the path
 * is taken down and asked for again in the new mode -- through the worker, which is the only one
 * that touches the DSP; a mode that is already in use is not restarted.
 */
void
vayu_audio_call_audio_restart(uint32_t path_mode)
{
	if (!call_audio || (!call_fix && !call_real)) {
		return;
	}
	if (call_audio_forced != 0) {
		path_mode = call_audio_forced;
	}
	if (path_mode != 2 && path_mode != 3) {
		path_mode = 2;
	}
	if (!call_audio_up) {
		if (call_audio_pending != 1) {
			call_audio_want = path_mode;
			call_audio_pending = 1;
		}
		return;
	}
	if (path_mode == call_audio_want && call_audio_next == 0) {
		return;                         /* (already the path in use) */
	}
	call_audio_next = path_mode;
	call_audio_pending = 2;                 /* (down now, up again in `call_audio_next' by the worker) */
	voice_say("vayu_voice_fix=1: the call's mode changed: the path goes down and comes back as "
	    "vayu_voice=%u\n", path_mode);
}

/*
 * vayu_voice_fix=1 and vayu_voice_real=1: the call is (on 1) or is no longer (0) in CONVERSATION.
 * With vayu_call_route=1 the earpiece becomes the call's route here and the loudspeaker is what the
 * ringtone used before.
 */
void
vayu_audio_call_audio_conversation(int on)
{
	if (!call_audio || (!call_fix && !call_real) || call_route_arg == 0) {
		return;
	}
	if (on != 0) {
		if (call_mic_share != 0) {
			call_conv_rearm = true;
		}
		if (call_route_want == 0) {
			call_route_want = 1;
		}
	} else if (call_route_want == 1) {
		call_route_want = 0;            /* (the ringtone, or nothing, has the amplifiers back) */
	}
}

/*
 * vayu_call_route=1: CommCenter's SetAudioPath (Apple's audio service 0xE1, answered by
 * bsd/dev/vayu_voice.c).  Only a word for the worker: the amplifiers are switched in its thread.
 */
void
vayu_audio_call_audio_path(uint16_t downlink, uint16_t uplink)
{
	uint32_t want = 0;

	if (!call_audio || call_route_arg == 0) {
		return;
	}
	if (downlink == call_dl_receiver) {
		want = 1;
	} else if (downlink == call_dl_speaker) {
		want = 2;
	}
	voice_say("vayu_call_route=1: CommCenter's audio path: downlink %u, uplink %u -> %s\n", downlink, uplink,
	    want == 1 ? "the earpiece" : want == 2 ? "the loudspeaker" :
	    "not mapped (vayu_call_dl_receiver/vayu_call_dl_speaker): the route is kept");
	if (want != 0) {
		call_route_want = want;
	}
}

/* CommCenter's SetVolume: with vayu_voice_real=1 it is a level the worker applies; without it, a line. */
void
vayu_audio_call_audio_volume(uint8_t source, uint8_t gain)
{
	if (!call_audio || call_route_arg == 0) {
		return;
	}
	if (!call_real) {
		voice_say("vayu_call_route=1: CommCenter's call volume: source %u, gain %u (not applied)\n", source, gain);
		return;
	}
	call_volume_source = source;
	call_volume_gain = gain;
	call_level_want = true;                 /* (the worker applies it: the amplifiers are its own) */
	voice_say("vayu_voice_real=1: CommCenter's call volume: source %u, gain %u -> the call's level is "
	    "applied from iOS's volume\n", source, gain);
}

/*
 * vayu_voice_real=1: the level of the amplifier the call is on.  `base' is the call's index
 * (vayu_voice_dvc), iOS's attenuation comes off it in 2 dB steps, and the earpiece's own ceiling caps
 * it.  Called from the worker only, which is the thread that owns the amplifiers.  A level it already
 * set is not written again; a failed write is said once and retried on the next SetVolume.
 */
static void
call_level_apply(uint32_t base)
{
	struct amp *target;
	uint32_t below = 0, generation = 0, steps, index;
	bool muted = false;

	if (!call_real || !call_level_want || !xnu_tlmm) {
		return;
	}
	if (call_route_have == 1) {
		target = &amp_ear;
	} else {
		target = &amp_bottom;
	}
	if (!target->live || !target->prepared) {
		return;                         /* (the route is still coming up: the next pass asks again) */
	}
	(void)hakios_audio_volume(&below, &muted, &generation);
	steps = (below + 15) / 16;              /* eighths of a dB as 2 dB steps (rounded up in attenuation) */
	if (muted) {
		index = 0;
	} else if (steps >= base) {
		index = 0;
	} else {
		index = base - steps;
	}
	if (call_route_have == 1 && index > ear_dvc_index) {
		index = ear_dvc_index;
	}
	if (index == call_level_said) {
		return;                         /* (what the amplifier already runs at) */
	}
	call_level_want = false;
	if (!amp_dvc(target, index)) {
		voice_say("vayu_voice_real=1: the call's level write failed at index %u: the amplifier keeps "
		    "what it had\n", index);
		return;
	}
	call_level_said = index;
	voice_say("vayu_voice_real=1: the call's level is index %u (%d dB) on the %s, iOS's volume %u "
	    "eighths of a dB%s; CommCenter asked source %u gain %u\n", index, 2 * (int)index - 110,
	    call_route_have == 1 ? "earpiece" : "loudspeaker", below, muted ? " (muffled)" : "",
	    (unsigned int)call_volume_source, (unsigned int)call_volume_gain);
}

/* The worker's: put the amplifiers where call_route_want says, while the path is up. */
static void
call_route_apply(void)
{
	uint32_t want = call_route_want;

	if (call_route_arg == 0 || want == 0 || want == call_route_have || !voice.rx_started || !xnu_tlmm) {
		return;
	}
	if (want == 1) {
		if (!amp_prepare(&amp_ear) || !amp_start(&amp_ear)) {
			voice_say("vayu_call_route=1: the earpiece's amplifier did not come up: the route stays\n");
			amp_stop(&amp_ear);
			call_route_have = want;         /* (not retried for ever: the next SetAudioPath asks again) */
			return;
		}
		amp_stop(&amp_bottom);
		voice.amp_started = true;
		voice_say("vayu_call_route=1: the call is on the earpiece (TAS2564 at 0x4d)\n");
	} else {
		if (!amp_prepare(&amp_bottom) || !amp_start(&amp_bottom)) {
			voice_say("vayu_call_route=1: the speaker's amplifier did not come up: the route stays\n");
			amp_stop(&amp_bottom);
			call_route_have = want;
			return;
		}
		if (!amp_ear_enabled) {
			amp_stop(&amp_ear);
		}
		voice.amp_started = true;
		voice_say("vayu_call_route=1: the call is on the loudspeaker (TAS2562 at 0x4c)\n");
	}
	call_route_have = want;
	if (call_real) {
		call_level_want = true;         /* (the other chip runs at its own level, not the one just set) */
	}
}

void
vayu_audio_call_audio_stop(void)
{
	if (!call_audio) {
		return;
	}
	call_audio_pending = 2;                 /* (also when the bring-up is still running: it then goes down) */
}

bool
vayu_audio_call_audio_up(void)
{
	return call_audio_up;
}

/*
 * vayu_call_audio=1: the QMI client's requests are served here, in this module's thread: the path's
 * bring-up takes seconds and the client's indication path must not wait for it (the END indication
 * is the one that has to take the path down).  The thread never exits; the audio thread's hold
 * window (call_audio_hold) bounds how long the codec and the DSP are there to be used.
 */
static void
call_audio_thread(void *arg __unused, wait_result_t wr __unused)
{
	struct voice_parms p;
	uint32_t mode = 0;
	bool gave_up_said = false, ready_said = false;

	for (;;) {
		if (!call_audio_up) {
			if (call_audio_pending == 1) {
				if (voice_busy || steps_busy) {
					delay_for_interval(50, NSEC_PER_MSEC);
					continue;       /* (vayu_voice=N's step or the sound step has the ports/struct) */
				}
				mode = call_audio_want;
				call_audio_pending = 0;
				gave_up_said = false;
				ready_said = false;
				voice_busy = true;
				if (call_real) {
					/* vayu_voice_real=1: voice_begin() takes dvc_index for the call; the media
					 * path's own two are put back when this path goes down */
					call_level_media = dvc_index;
					call_level_media_ear = ear_dvc_index;
					call_level_saved = true;
					call_level_said = 0xffffffffu;
					call_level_want = true;
				}
				if (!voice_begin(mode, &p)) {
					voice_busy = false;
					voice_say("vayu_call_audio=1: the path for the call (vayu_voice=%u) is NOT up\n", mode);
				} else {
					call_audio_up = true;
					voice_say("vayu_call_audio=1: the call's path is up (vayu_voice=%u); "
					    "START VOICE is asked while the call is set up\n", mode);
				}
			} else {
				call_audio_pending = call_audio_pending == 2 ? 0 : call_audio_pending;
				delay_for_interval(100, NSEC_PER_MSEC);
			}
			continue;
		}
		/* the path is up: the route (vayu_call_route=1), its level (vayu_voice_real=1), START VOICE's
		 * retries, and then the call's end */
		call_route_apply();
		call_level_apply(p.dvc);
		if (call_conv_rearm) {
			call_conv_rearm = false;
			if (!voice.started && gave_up_said) {
				gave_up_said = false;
				p.began = mach_absolute_time();
				voice_say("vayu_call_mic_share=1: CONVERSATION arrived after ring timeout -> re-arming START VOICE\n");
			}
		}
		if (!voice.started && (mode == 2 || mode == 3) && !gave_up_said) {
			if (voice_start_give_up(&p, call_audio_retry)) {
				voice_say("vayu_call_audio=1: START VOICE was not taken in %u s: the path stays up "
				    "without it (the call's state is the modem's)\n", call_audio_retry);
				gave_up_said = true;
			} else {
				delay_for_interval(2, NSEC_PER_SEC);
				if (voice_start()) {
					uint64_t ns;
					absolutetime_to_nanoseconds(mach_absolute_time() - p.began, &ns);
					voice_say("vayu_call_audio=1: START VOICE taken on the retry, %llu ms into the call's path\n",
					    ns / NSEC_PER_MSEC);
				}
				continue;
			}
		}
		if (!ready_said && (voice.started || gave_up_said)) {
			voice_ready(mode, &p);  /* (the same READY line the vayu_voice=N step prints) */
			ready_said = true;
		}
		if (call_audio_pending == 2) {
			uint32_t next = call_audio_next;

			call_audio_pending = 0;
			call_audio_next = 0;
			voice_end(&p);
			call_audio_up = false;
			voice_busy = false;
			call_route_have = 0;
			if (call_real) {
				/* vayu_voice_real=1: the call's indices go, the media path's come back */
				if (call_level_saved) {
					dvc_index = call_level_media;
					ear_dvc_index = call_level_media_ear;
					call_level_saved = false;
					voice_say("vayu_voice_real=1: the call is over: the media's level is index %u "
					    "again (the earpiece's %u)\n", dvc_index, ear_dvc_index);
				}
				call_level_said = 0xffffffffu;
				call_level_want = false;
			}
			if (next != 0) {
				/* vayu_voice_fix=1: the call goes on in the other mode, and its route stays */
				call_audio_want = next;
				call_audio_pending = 1;
				voice_say("vayu_call_audio=1: the call's path is down to come back as vayu_voice=%u\n", next);
			} else {
				call_route_want = 0;
				mic_paused_for_call = false;
				call_conv_rearm = false;
				voice_say("vayu_call_audio=1: the call is over: the voice path is down\n");
			}
			continue;
		}
		delay_for_interval(100, NSEC_PER_MSEC);
	}
}

/*
 * vayu_call_audio=1 in the audio thread: the codec (vayu_jack>=2) and the DSP are held for the call
 * client instead of being finished after the sound step.  The path itself is the worker's above.
 */
static void
call_audio_hold(void)
{
	uint64_t began;

	if (!call_audio || level < 3) {
		return;
	}
	if (!vayu_jack_ready()) {
		say("vayu-audio: vayu_call_audio=1 needs the codec up (vayu_jack>=2): the call client's path "
		    "cannot be brought up\n");
	}
	say("vayu-audio: vayu_call_audio=1: the codec and the DSP are held %u s for the call client "
	    "(/dev/vayu-voice: vayu_call=1|2; the path follows the call state, vayu_call_audio_mode=%u)\n",
	    call_audio_secs, call_audio_forced);
	began = mach_absolute_time();
	for (;;) {
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		if (ns >= (uint64_t)call_audio_secs * NSEC_PER_SEC) {
			break;
		}
		delay_for_interval(200, NSEC_PER_MSEC);
	}
	if (call_audio_up) {
		say("vayu-audio: vayu_call_audio=1: the hold window (%u s) is over with the path still up: it goes down\n",
		    call_audio_secs);
		call_audio_pending = 2;
		for (unsigned waited = 0; waited < 10000 && call_audio_up; waited += 100) {
			delay_for_interval(100, NSEC_PER_MSEC);
		}
	} else {
		say("vayu-audio: vayu_call_audio=1: the hold window (%u s) is over\n", call_audio_secs);
	}
}

/* ---- the steps -------------------------------------------------------------------------------------- */

static bool
step_look(void)
{
	say("vayu-audio: 1: reads: pins, shared memory%s\n", want_i2c ? ", the amplifiers' ID registers" : "");
	show_pins();
	if (!vayu_soc_check("vayu-audio: 1")) {
		return false;
	}
	vayu_pas_survey(&adsp);
	if (want_i2c && !xnu_tlmm) {
		/* (this port's rule: XNU does not write TLMM; I2C by hand is nothing but TLMM writes) */
		say("vayu-audio: 1: the amplifiers are not asked from here: I2C by hand writes TLMM, which XNU does not (the "
		    "loader reads their IDs with vayu_audio_pins=1 vayu_audio_ids=1; vayu_audio_xnu_tlmm=1 overrides)\n");
		crumb("amplifiers: SDZ gpio%u cfg %#x io %#x, gpio%u cfg %#x io %#x (read only)", PIN_SDZ_RIGHT,
		    rd(gpio_cfg(PIN_SDZ_RIGHT)), rd(gpio_io(PIN_SDZ_RIGHT)), PIN_SDZ_LEFT, rd(gpio_cfg(PIN_SDZ_LEFT)),
		    rd(gpio_io(PIN_SDZ_LEFT)));
	} else if (want_i2c) {
		ask_amplifiers();
	}
	return true;
}

/* Probe standard firmware directories so boot logs immediately show where adsp.mdt lives. */
static bool
audio_fw_probe(const char *name, char *found, size_t found_size)
{
	static const char *const dirs[] = { "/fw", "/private/bootstrap/fw", "/redwood/fw" };

	if (rootvnode == NULLVP) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		char path[128];
		vnode_t vp = NULLVP;

		snprintf(path, sizeof(path), "%s/%s", dirs[i], name);
		if (vnode_lookup(path, 0, &vp, vfs_context_kernel()) == 0) {
			vnode_put(vp);
			if (found != NULL && found_size > 0) {
				strlcpy(found, path, found_size);
			}
			return true;
		}
	}
	return false;
}

/* The DSP loaded and started, its GLINK items made first; up for vayu_audio_secs at step 2. */
static bool
step_dsp(void)
{
	uint32_t wait_s = 10, state;
	char fw_path[128];

	PE_parse_boot_argn("vayu_audio_wait", &wait_s, sizeof(wait_s));
	say("vayu-audio: 2: the audio DSP: TrustZone asked, image checked, given to TrustZone, written; GLINK's items made; "
	    "started; watched for %u s\n", wait_s);
	if (!vayu_pas_supported(&adsp)) {
		say("vayu-audio: 2: FAILED: TrustZone does not answer IS_CALL_AVAILABLE either way\n");
		return false;
	}
	if (audio_fw_probe("adsp.mdt", fw_path, sizeof(fw_path))) {
		if (strncmp(fw_path, "/fw/", 4) == 0) {
			say("vayu-audio: 2: firmware found at %s\n", fw_path);
		} else {
			say("vayu-audio: 2: firmware found at %s (fallback dir; vayu_pas_load checks /fw unless multi-dir "
			    "lookup is enabled)\n", fw_path);
		}
	} else {
		say("vayu-audio: 2: adsp.mdt not found in /fw, /private/bootstrap/fw, or /redwood/fw (trying "
		    "vayu_pas_load)\n");
	}
	if (!vayu_pas_load(&adsp)) {
		say("vayu-audio: 2: FAILED: not loaded\n");
		return false;
	}
	if (!vayu_glink_prepare(&glink)) {
		say("vayu-audio: 2: FAILED: GLINK's items not made (the image is written but not started)\n");
		return false;
	}
	if (!vayu_pas_start(&adsp, wait_s * 1000)) {
		say("vayu-audio: 2: FAILED: it did not come up\n");
		vayu_pas_stop(&adsp, "it did not come up");
		return false;
	}
	state = vayu_pas_state(&adsp);
	say("vayu-audio: 2: THE AUDIO DSP IS UP (\"slave-kernel\" %#x)\n", state);
	return !(state & VAYU_RPROC_FATAL);
}

/* GLINK taken up, QRTR's hello and services, APR's core service: the audio services up, and their versions. */
static bool
step_link(void)
{
	uint32_t listen_s = 3, apr_wait_s = 10, asked = 0, state = 0;
	uint64_t began;
	bool up;

	PE_parse_boot_argn("vayu_audio_listen", &listen_s, sizeof(listen_s));
	PE_parse_boot_argn("vayu_audio_apr_wait", &apr_wait_s, sizeof(apr_wait_s));
	say("vayu-audio: 3: GLINK with the audio DSP, QRTR on IPCRTR (%u s), APR on apr_audio_svc\n", listen_s);
	if (!vayu_glink_up(&glink, 5000)) {
		say("vayu-audio: 3: FAILED: the channel IPCRTR is not open\n");
		return false;
	}
	delay_for_interval(listen_s, NSEC_PER_SEC);
	say("vayu-audio: 3: after %u s: %s; the DSP is node %u with %u services; it looked for %u of ours; QRTR in %u, out %u\n",
	    listen_s, qrtr.hellos ? "HELLO BOTH WAYS" : "NO HELLO FROM THE DSP", qrtr.peer, vayu_qrtr_services(&qrtr), qrtr.lookups,
	    qrtr.in, qrtr.out);
	for (unsigned ms = 0; ms < 3000 && !glink.channel[CHANNEL_APR].open; ms++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (!glink.channel[CHANNEL_APR].open) {
		say("vayu-audio: 3: FAILED: the DSP has not opened apr_audio_svc\n");
		return false;
	}
	began = mach_absolute_time();
	for (;;) {
		uint64_t ns;

		asked++;
		if (apr_ask(APR_SVC_ADSP_CORE, 0, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0, 500) &&
		    apr_answer.opcode == AVCS_CMDRSP_ADSP_EVENT_GET_STATE && (state = apr_answer.words[0]) == 1) {
			break;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		if (ns >= apr_wait_s * NSEC_PER_SEC) {
			break;
		}
		delay_for_interval(200, NSEC_PER_MSEC);
	}
	up = state == 1;
	say("vayu-audio: 3: %s after %u questions (the last answer: opcode %#x, %u bytes, %#x)\n", up ? "THE AUDIO SERVICES ARE UP" :
	    "THE AUDIO SERVICES DO NOT SAY THEY ARE UP", asked, apr_answer.opcode, apr_answer.length, apr_answer.words[0]);
	if (apr_ask(APR_SVC_ADSP_CORE, 0, AVCS_GET_VERSIONS, NULL, 0, 1000)) {
		char line[400];
		int at = 0;

		for (uint32_t i = 0; i < apr_answer.length / 4 && i < 64 && at < (int)sizeof(line) - 12; i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %#x", apr_answer.words[i]);
		}
		say("vayu-audio: 3: the services and their versions (opcode %#x, %u bytes):%s\n", apr_answer.opcode, apr_answer.length,
		    line);
	} else {
		say("vayu-audio: 3: no answer to the question of the services' versions\n");
	}
	say("vayu-audio: 3: APR sent %u, received %u packets\n", apr_out, apr_in);
	if (up) {
		vayu_jack_run(&qrtr);                   /* boot-arg vayu_jack=N: the 3.5 mm jack's codec (vayu_jack.c) */
		if (mic_ios) {
			vayu_mic_start(true);           /* vayu_mic=1: /dev/hakios-mic, once the codec is up */
		}
	}
	return up;
}

/* ---- vayu_sound_keep=1: the sound on demand ---------------------------------------------------------- */

/*
 * vayu_sound_keep=1 (with vayu_audio=4 and vayu_sound=4 or 5): the speaker's stream for as long as this kernel
 * runs, with no vayu_sound_secs, and not as one session that holds the port and the stream all the time: a
 * session is the sound step itself (step_sound(): the port, the stream, the feeder and, with 5, the guard and
 * the watcher), brought up when iOS writes something that is not silence and taken down after
 * vayu_sound_idle_ms (default 10000, 1000..600000) without sound. Between sessions the DSP stays up and the
 * amplifiers are in shutdown (SDZ low), as at the end of any sound step. While nothing runs, what iOS writes
 * from its first sound on is kept in the feeder's ring (0.68 s), so the session plays it once it is up.
 *
 * The call's path (vayu_call_audio=1, vayu_voice.c's QMI client) has the ports first: a session ends when the
 * call's path is asked for or up, and none starts again until it is down (sound_yield(); the call's worker
 * waits for steps_busy as it always has).
 *
 * The level: the amplifier's digital volume is held at -6 dB at the most (DVC_DEFAULT) whatever
 * vayu_audio_dvc_max says -- a phone that plays all day with no speaker protection in the DSP -- and the
 * guard stays as it is. A session whose watcher gave up on the amplifier (a fault) leaves it off for the rest
 * of the boot. Three failed sessions in a row end the mode (the DSP has gone, most likely).
 */
static uint32_t sound_keep;                     /* vayu_sound_keep=1 */
static uint32_t sound_idle_ms = 10000;          /* vayu_sound_idle_ms */
static uint32_t listen_heard;                   /* the event listen_sink() wakes sound_on_demand() with */

static bool
sound_yield(void)
{
	return voice_busy || call_audio_pending == 1 || call_audio_up;
}

/* The sink while no session runs: nothing until the first sample that is not silence, then the ring (never waits). */
static uint32_t
listen_sink(const int16_t *frames, uint32_t count)
{
	uint32_t first = 0;

	if (ring_head == ring_tail) {
		for (; first < count; first++) {
			int16_t l = frames[2 * first], r = frames[2 * first + 1];

			if (l > SILENCE || l < -SILENCE || r > SILENCE || r < -SILENCE) {
				break;
			}
		}
		if (first == count) {
			return count;           /* (silence before any sound: not kept) */
		}
		first += ios_sink(frames + 2 * first, count - first);
		thread_wakeup((event_t)&listen_heard);
		return first;
	}
	return ios_sink(frames, count);
}

static void
listen_reset(const char *why)
{
	hakios_audio_set_sink("nothing", NULL);         /* (under hakios.audio.c's lock: no listen_sink() is running after it) */
	ring_head = ring_tail = 0;
	OSMemoryBarrier();
	hakios_audio_set_sink(why, listen_sink);
}

/*
 * ---- vayu_audio2=1: iOS's own device (iokit/Kernel/vayu.audio2.cpp, sys/vayu_audio2.h) ------------------
 *
 * The device is rings, a status page and a clock; what it plays is this file's. What CoreAudio has mixed arrives here
 * as stereo frames, one period (512 frames, 10.67 ms) at a time, and goes into the same ring /dev/hakios-audio feeds
 * (listen_sink(), above), so the session comes up on the first sound of a run, the guard and the amplifier watcher are
 * the ones above, and the jack's route is theirs too. What the microphones hear comes back through the capture's own
 * ring, the one /dev/hakios-mic reads. Neither call waits: the device's clock must not be held by the DSP.
 */

/* The keep mode is up and taking frames: before it is, there is no feeder to play into (the device is not published). */
static volatile bool keep_ready;

uint32_t
vayu_audio2_play(const int16_t *frames, uint32_t count)
{
	if (!keep_ready) {
		return 0;
	}
	return listen_sink(frames, count);
}

uint32_t
vayu_audio2_record(int16_t *samples, uint32_t want)
{
	int error = 0;

	if (want > IOS_RING_FRAMES) {
		want = IOS_RING_FRAMES;
	}
	return ios_ring_read_frames(samples, NULL, want, &error);       /* (a buffer of ours: nothing fails) */
}

/*
 * The input stream runs (true) or has stopped (false). The capture's thread is made on the first stream -- without the
 * node, whose reader would be the plug-in -- and the path itself comes up and goes down with the stream, as the node's
 * open and close do it for the plug-in. A capture that cannot be made says why once and leaves the device's input
 * silent: this is called from the device's thread, which must not wait.
 */
void
vayu_audio2_mic_wanted(bool wanted)
{
	if (wanted) {
		if (!mic_thread_started) {
			vayu_mic_start(false);
		}
		if (!mic_thread_started) {
			return;
		}
		ios_mic_reader_start();
		return;
	}
	ios_wants = 0;
}

/*
 * The jack and the route, as the feeder has them: vayu_jack_state() is the MBHC's (-1 inactive, 0 none, 1 headphones)
 * and audio_route_jack is the port the feeder plays to. A change is counted once, so that the device's look -- every
 * tenth period -- cannot miss one that happened between two looks.
 */
void
vayu_audio2_route(uint32_t *jack, uint32_t *headphones, uint32_t *generation)
{
	static uint32_t seen_jack = ~0u, seen_route = ~0u, counted;
	uint32_t now_jack = vayu_jack_state() == 1 ? 1 : 0, now_route = audio_route_jack ? 1 : 0;

	if (now_jack != seen_jack || now_route != seen_route) {
		seen_jack = now_jack;
		seen_route = now_route;
		counted++;
	}
	*jack = now_jack;
	*headphones = now_route;
	*generation = counted;
}

static void
sound_on_demand(uint32_t sound)
{
	uint32_t sessions = 0, failed = 0;
	bool yielding = false;

	feed_idle_ns = (uint64_t)sound_idle_ms * NSEC_PER_MSEC;
	keep_ready = true;
	/*
	 * vayu_audio2=1: iOS's own device, once (it does nothing without that argument). It is published here and not
	 * earlier because the feeder above is what it plays into: a device with no feeder behind it would report
	 * frames taken and make no sound.
	 */
	VayuAudio2Start();
	say("vayu-audio: keep: vayu_sound_keep=1: vayu_sound=%u on demand for as long as this kernel runs: a session "
	    "when iOS plays, down after %u ms without sound; the DVC at most index %u (%d dB)\n", sound, sound_idle_ms,
	    dvc_most, 2 * (int)dvc_most - 110);
	listen_reset("the ring, until iOS plays (vayu_sound_keep=1)");
	for (;;) {
		bool ok;

		if (sound_yield()) {
			if (!yielding) {
				say("vayu-audio: keep: the call's path has the ports: no session until it is down\n");
				yielding = true;
			}
			delay_for_interval(100, NSEC_PER_MSEC);
			continue;
		}
		if (yielding) {
			yielding = false;
			listen_reset("the ring, until iOS plays (vayu_sound_keep=1)");     /* (nothing of the call's time is played) */
			say("vayu-audio: keep: the call's path is down: sessions again\n");
		}
		if (ring_head == ring_tail) {
			/* (asleep until iOS plays: no polling while the phone is quiet; a look at the call's flags every second) */
			assert_wait_timeout((event_t)&listen_heard, THREAD_UNINT, 1000, NSEC_PER_MSEC);
			if (ring_head == ring_tail) {
				thread_block(THREAD_CONTINUE_NULL);
			} else {
				clear_wait(current_thread(), THREAD_AWAKENED);
			}
			continue;
		}
		/*
		 * The ports are taken first and the call's flags read after, 20 ms later: the call's worker reads
		 * steps_busy before it sets voice_busy, so by then either it has seen steps_busy or voice_busy is set.
		 */
		steps_busy = true;
		OSMemoryBarrier();
		delay_for_interval(20, NSEC_PER_MSEC);
		if (sound_yield()) {
			steps_busy = false;
			continue;
		}
		feed_keep_ring = true;
		feed_quiet = sessions != 0;
		if (sessions < 20 || sessions % 100 == 0) {
			say("vayu-audio: keep: session %u: iOS plays (%u frames waiting)\n", sessions + 1, ring_head - ring_tail);
		}
		ok = step_sound(sound, UINT32_MAX);
		feed_keep_ring = false;
		feed_quiet = false;
		steps_busy = false;
		sessions++;
		if (watcher.given_up && !sound_amp_banned) {
			sound_amp_banned = true;
			say("vayu-audio: keep: the watcher gave up on the amplifier in session %u: it stays off for the rest of "
			    "this boot\n", sessions);
		}
		failed = ok ? 0 : failed + 1;
		if (failed >= 3) {
			say("vayu-audio: keep: three sessions in a row FAILED: vayu_sound_keep=1 ends here\n");
			break;
		}
		listen_reset("the ring, until iOS plays (vayu_sound_keep=1)");
		if (!ok) {
			delay_for_interval(1, NSEC_PER_SEC);
		}
	}
	feed_idle_ns = 0;
	keep_ready = false;
	hakios_audio_set_sink("nothing", NULL);
}

static void
audio_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t secs = 2, keep = 0, keep_sound = 0, selftest = 0;

	PE_parse_boot_argn("vayu_audio_secs", &secs, sizeof(secs));
	PE_parse_boot_argn("vayu_audio_keep", &keep, sizeof(keep));
	PE_parse_boot_argn("vayu_audio2", &audio2, sizeof(audio2));
	PE_parse_boot_argn("vayu_audio_selftest", &selftest, sizeof(selftest));
	crumb_since = mach_absolute_time();
	north = ml_io_map(TLMM_NORTH_PHYS, TLMM_TILE_SIZE);
	south = ml_io_map(TLMM_SOUTH_PHYS, TLMM_TILE_SIZE);
	if (north == 0 || south == 0) {
		say("vayu-audio: cannot map the TLMM tiles (north %#lx south %#lx)\n", north, south);
		thread_terminate(current_thread());
		return;
	}
	if ((mic_ios || audio2 || selftest) && mic_buf == 0) {
		/*
		 * The capture's own 32 KB, before the SMMU mapping is first made: space_on() maps it in the second
		 * region then, whoever asks first. Without it neither vayu_mic=1 nor vayu_audio2=1 is done.
		 */
		if (kmem_alloc(kernel_map, &mic_buf, BUFFER_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			mic_buf = 0;
			mic_ios = 0;
			audio2 = 0;
			say("vayu-audio: mic: no memory for the capture's own 32 KB: vayu_mic=1 and vayu_audio2=1 are not "
			    "done\n");
		}
	}
	if (level >= 2) {
		/* (the firmware may be in /fw of the root, which is not mounted yet when this begins: a minute at most) */
		for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
			delay_for_interval(200, NSEC_PER_MSEC);
		}
	}
	if (!step_look()) {
		say("vayu-audio: 1: FAILED: not vayu's shared memory/command database; nothing more is done\n");
	} else if (level >= 2 && step_dsp()) {
		if (level >= 3 && !step_link()) {
			say("vayu-audio: 3: the steps after it are not attempted\n");
			call_audio = false;     /* (no APR: the call client's path has nothing to talk to) */
		} else if (level >= 4) {
			uint32_t sound = 1, tone_secs = secs, then = 0, pre[2] = { 0, 0 };
			bool have_sound_arg;

			steps_busy = true;              /* (the call client's path must not take the AFE ports now) */
			have_sound_arg = PE_parse_boot_argn("vayu_sound", &sound, sizeof(sound));
			if (!have_sound_arg && audio27_default_sound) {
				sound = 5;
				say("vayu-audio: vayu_audio27=1: defaulting to vayu_sound=5 (HAL feeder + guard; "
				    "amplifiers off unless vayu_audio_amp=1 vayu_audio_xnu_tlmm=1)\n");
			}
			/*
			 * vayu_sound_pre=N, vayu_sound_pre2=M: short steps (1-3, 6) BEFORE the main one, e.g. the headphone tone and
			 * the microphones' recording ahead of the speaker feeder (vayu_sound=5) in a combined session. The jack's
			 * codec is then given back (vayu_jack_finish) so that the main step plays to the speaker, not the jack;
			 * with vayu_jack=3 the MBHC keeps polling, so the codec stays up (vayu_jack_keep).
			 */
			PE_parse_boot_argn("vayu_sound_pre", &pre[0], sizeof(pre[0]));
			PE_parse_boot_argn("vayu_sound_pre2", &pre[1], sizeof(pre[1]));
			for (unsigned i = 0; i < 2; i++) {
				if (pre[i] != 0 && (pre[i] <= 3 || pre[i] == 6)) {
					step_sound(pre[i], 3);
					delay_for_interval(1, NSEC_PER_SEC);
				}
			}
			if ((pre[0] != 0 || pre[1] != 0) && !vayu_jack_keep()) {
				vayu_jack_finish();
			}
			if (sound_keep && sound != 4 && sound != 5) {
				say("vayu-audio: keep: vayu_sound_keep=1 needs vayu_sound=4 or 5, not %u: not done\n", sound);
			}
			if (sound_keep && (sound == 4 || sound == 5)) {
				keep_sound = sound;                     /* (sound_on_demand(), below, after vayu_voice's step) */
			} else if (sound >= 4) {
				tone_secs = 40;                         /* the feeder: amplifiers off, any length */
				PE_parse_boot_argn("vayu_sound_secs", &tone_secs, sizeof(tone_secs));
				/* (a whole run: at most a day; it was 600 s, and Music and ringtones after ten minutes were silent, run 005616) */
				tone_secs = tone_secs > 86400 ? 86400 : tone_secs;
			} else if (tone_secs > 3) {
				tone_secs = 3;                          /* (no speaker protection: short) */
			}
			if (tone_secs == 0) {
				tone_secs = 1;
			}
			/*
			 * vayu_audio_selftest=1: the playback, the capture, the amplifier's I2C and the jack checked once,
			 * before the keep mode takes the port (the sessions below are the same ones, so a selftest and the
			 * step after it do not overlap).
			 */
			if (selftest != 0) {
				audio_selftest();
			}
			if (keep_sound == 0 && !(selftest_only_mode && !have_sound_arg)) {
				step_sound(sound, tone_secs);
			}
			/* vayu_sound_then=N: a second step after the first, in the same boot (e.g. 2 = the headphone tone, then
			 * 6 = the microphones' recording); only the short steps 1-3 and 6 */
			if (PE_parse_boot_argn("vayu_sound_then", &then, sizeof(then)) && then != 0 && then != sound &&
			    (then <= 3 || then == 6)) {
				delay_for_interval(1, NSEC_PER_SEC);
				step_sound(then, tone_secs > 3 ? 3 : tone_secs);
			}
		}
		/*
		 * vayu_voice=N: the q6voice path (MVM/CVS/CVP) after the sound step, which has left the AFE
		 * ports and the amplifiers down for it. The codec is still up (vayu_jack_run), and the final
		 * vayu_jack_finish() below takes it down after the voice step, as it does for the sound.
		 */
		{
			uint32_t voice_mode = 0;

			if (PE_parse_boot_argn("vayu_voice", &voice_mode, sizeof(voice_mode)) && voice_mode != 0) {
				delay_for_interval(200, NSEC_PER_MSEC);
				if (call_audio_up || call_audio_pending != 0) {
					voice_say("vayu_voice=%u: skipped: the call client's path is up or asked for "
					    "(vayu_call_audio=1, /dev/vayu-voice)\n", voice_mode);
				} else {
					step_voice(voice_mode);
				}
			}
		}
		steps_busy = false;
		if (keep_sound != 0) {
			sound_on_demand(keep_sound);    /* (returns only when its sessions keep failing) */
		}
		/*
		 * vayu_call_audio=1: instead of finishing the codec and the DSP after the steps, hold them
		 * for the QMI VOICE client, whose thread brings the path up and down with the call
		 * (vayu_audio_call_audio_start/stop, above).
		 */
		call_audio_hold();
		if (mic_thread_started) {
			/*
			 * vayu_mic=1: the codec and the DSP stay up for /dev/hakios-mic, whose thread brings the
			 * capture's path up and down while iOS records. vayu_audio_keep is implied.
			 */
			say("vayu-audio: mic: the DSP and the codec stay up: /dev/hakios-mic is iOS's while this kernel runs "
			    "(vayu_mic=1 implies vayu_audio_keep=1)\n");
		} else {
			vayu_jack_finish();             /* path off, MCLK off, the codec quiet (vayu_jack.c) */
			delay_for_interval(secs, NSEC_PER_SEC);
			say("vayu-audio: after %u s more its \"slave-kernel\" says %#x\n", secs, vayu_pas_state(&adsp));
			if (!keep) {
				vayu_pas_stop(&adsp, "the steps are over");
			} else {
				say("vayu-audio: the audio DSP stays on (vayu_audio_keep=1)\n");
			}
		}
	}
	say("vayu-audio: done\n");
	thread_terminate(current_thread());
}

void
vayu_audio_quiesce(void)
{
	VayuAudio2Stop();                       /* vayu_audio2=1: the device's clock stopped, its reader let go */
	vayu_mic_quiesce();                     /* vayu_mic=1: the capture's path down before the DSP is stopped */
	if (north != 0) {
		if (amp_bottom.live) {
			wr(gpio_io(PIN_SDZ_RIGHT), 0);  /* the speaker's amplifier into hardware shutdown, first of all */
		}
		if (amp_ear.live || amp_ear.sdz_raised) {
			wr(gpio_io(PIN_SDZ_LEFT), 0);   /* the earpiece's too, if it was set up or its SDZ raised here */
		}
	}
	vayu_pas_quiesce(&adsp);
	if (space.on) {
		/* (the DSP is down: the stream's SMMU entries put back as found, for the next kernel's step 4) */
		wr(smmu_base + SMMU_SMR(space.match), space.old_smr);
		wr(smmu_base + SMMU_S2CR(space.match), space.old_s2cr);
		wr(smmu_context + SMMU_CB_SCTLR, space.old_sctlr);
		space.on = false;
	}
	if (!sdz_driven || north == 0) {
		return;
	}
	wr(gpio_io(PIN_SDZ_LEFT), 0);
	wr(gpio_io(PIN_SDZ_RIGHT), 0);
}

void
vayu_audio_init(void)
{
	uint32_t cx = 0, pause = 2200, ear = 0, cold = 1, mic_port_arg = 0, call_audio_arg = 0;
	uint32_t audio27 = 0, selftest_arg = 0, jack_mic_arg = 0, sound_arg = 0;
	bool have_audio_arg, have_sound_keep, have_sound_arg;
	thread_t thread;

	if (audio_inited) {
		return;
	}
	PE_parse_boot_argn("vayu_mic", &mic_ios, sizeof(mic_ios));
	PE_parse_boot_argn("vayu_mic_order", &mic_order, sizeof(mic_order));
	mic_order = mic_order != 0;     /* anything else is the codec-first order */
	/*
	 * R18: no keep window any more (R17's vayu_mic_keep_ms is gone). What is a boot arg is the port, so
	 * that a run can A/B "the DSP's port instance, not the codec" (vayu_mic_port=0x4002, ...), and
	 * whether a capture that follows another one is re-initialised (vayu_mic_cold=0: the old
	 * teardown/bring-up only, no channel remove and no stop before the start).
	 */
	if (PE_parse_boot_argn("vayu_mic_port", &mic_port_arg, sizeof(mic_port_arg)) &&
	    mic_port_arg >= 0x4001u && mic_port_arg <= 0x400fu) {
		mic_port_id = (uint16_t)mic_port_arg;
		mic_codec_port = mic_port_id;	/* (a headset's call keeps 0x400f for itself, see mic_wire_headset()) */
	}
	if (PE_parse_boot_argn("vayu_mic_cold", &cold, sizeof(cold))) {
		mic_cold_start = cold != 0;
	}
	have_audio_arg = PE_parse_boot_argn("vayu_audio", &level, sizeof(level));
	PE_parse_boot_argn("vayu_audio27", &audio27, sizeof(audio27));
	PE_parse_boot_argn("vayu_audio_selftest", &selftest_arg, sizeof(selftest_arg));
	PE_parse_boot_argn("vayu_jack_mic", &jack_mic_arg, sizeof(jack_mic_arg));
	if (!have_audio_arg) {
		if (audio27 != 0) {
			level = 4;
			audio27_default_sound = true;
			say("vayu-audio: vayu_audio27=1 without vayu_audio=: defaulting to vayu_audio=4 (ADSP + APR + "
			    "HAL ring; amplifiers off unless vayu_audio_amp=1 vayu_audio_xnu_tlmm=1)\n");
		} else if (selftest_arg != 0) {
			level = 4;
			selftest_only_mode = true;
			say("vayu-audio: vayu_audio_selftest=1 without vayu_audio=: defaulting to vayu_audio=4 for "
			    "one-shot selftest\n");
		} else if (jack_mic_arg != 0) {
			level = 3;
			say("vayu-audio: vayu_jack_mic=1 without vayu_audio=: defaulting to vayu_audio=3 (ADSP + APR + "
			    "WCD934x jack)\n");
		} else {
			if (mic_ios) {
				say("vayu-audio: mic: vayu_mic=1 needs vayu_audio>=3 (the DSP) and vayu_jack>=2 (the "
				    "codec): not done\n");
			}
			return;
		}
	} else if (level == 0) {
		if (mic_ios) {
			say("vayu-audio: mic: vayu_mic=1 needs vayu_audio>=3 (the DSP) and vayu_jack>=2 (the codec): not done\n");
		}
		if (audio27 || selftest_arg || jack_mic_arg) {
			say("vayu-audio: vayu_audio=0 explicit: audio DSP bring-up disabled\n");
		}
		return;
	}
	audio_inited = true;
	if (mic_ios && level < 3) {
		say("vayu-audio: mic: vayu_mic=1 needs vayu_audio>=3 (the DSP) and vayu_jack>=2 (the codec): not done\n");
		mic_ios = 0;
	}
	PE_parse_boot_argn("vayu_audio_i2c", &want_i2c, sizeof(want_i2c));
	PE_parse_boot_argn("vayu_audio_xnu_tlmm", &xnu_tlmm, sizeof(xnu_tlmm));
	PE_parse_boot_argn("vayu_audio_dvc", &dvc_index, sizeof(dvc_index));
	PE_parse_boot_argn("vayu_jack_gain", &jack_gain, sizeof(jack_gain));
	jack_gain = jack_gain > JACK_GAIN_MAX ? JACK_GAIN_MAX : jack_gain;
	PE_parse_boot_argn("vayu_sound_gain", &speaker_gain, sizeof(speaker_gain));
	speaker_gain = speaker_gain > HAKIOS_GUARD_MAX_GAIN ? HAKIOS_GUARD_MAX_GAIN : speaker_gain;
	PE_parse_boot_argn("vayu_amp_vendor", &amp_vendor, sizeof(amp_vendor));
	PE_parse_boot_argn("vayu_amp_boost", &amp_boost, sizeof(amp_boost));
	PE_parse_boot_argn("vayu_amp_limiter", &amp_limiter, sizeof(amp_limiter));
	PE_parse_boot_argn("vayu_audio_dvc_max", &dvc_most, sizeof(dvc_most));
	PE_parse_boot_argn("vayu_audio_ear", &ear, sizeof(ear));
	PE_parse_boot_argn("vayu_audio_ear_dvc", &ear_dvc_index, sizeof(ear_dvc_index));
	PE_parse_boot_argn("vayu_sound_diag", &diag, sizeof(diag));
	amp_ear_enabled = ear != 0;
	ear_dvc_index = ear_dvc_index > EAR_DVC_TOP ? EAR_DVC_TOP : ear_dvc_index;
	dvc_most = dvc_most > DVC_TOP ? DVC_TOP : dvc_most;
	have_sound_keep = PE_parse_boot_argn("vayu_sound_keep", &sound_keep, sizeof(sound_keep));
	have_sound_arg = PE_parse_boot_argn("vayu_sound", &sound_arg, sizeof(sound_arg));
	if (!have_sound_keep && audio27_default_sound && !have_sound_arg) {
		sound_keep = 1;
		say("vayu-audio: vayu_audio27=1: defaulting to vayu_sound_keep=1 (on-demand HAL ring)\n");
	}
	if (sound_keep != 0) {
		sound_keep = 1;
		PE_parse_boot_argn("vayu_sound_idle_ms", &sound_idle_ms, sizeof(sound_idle_ms));
		sound_idle_ms = sound_idle_ms < 1000 ? 1000 : sound_idle_ms > 600000 ? 600000 : sound_idle_ms;
		if (dvc_most > DVC_DEFAULT) {
			say("vayu-audio: keep: vayu_audio_dvc_max=%u is held to %u (-6 dB) with vayu_sound_keep=1\n", dvc_most,
			    DVC_DEFAULT);
			dvc_most = DVC_DEFAULT;
		}
	}
	if (dvc_index > dvc_most) {
		dvc_index = dvc_most;                   /* -6 dB at the most, unless vayu_audio_dvc_max says more */
	}
	if (PE_parse_boot_argn("vayu_audio_cx", &cx, sizeof(cx)) && cx != 0) {
		adsp.rails[0] = "cx.lvl";
	}
	PE_parse_boot_argn("vayu_pause", &pause, sizeof(pause));
	vayu_pas_set_pause(pause);
	say("vayu-audio: vayu_audio=%u vayu_audio_i2c=%u vayu_audio_cx=%u vayu_pause=%u\n", level, want_i2c, cx, pause);
	if (mic_ios) {
		say("vayu-audio: mic: vayu_mic=1: /dev/hakios-mic will be made once vayu_jack>=2 has the codec up; "
		    "it implies vayu_audio_keep=1\n");
		say("vayu-audio: mic: the path goes down when the node closes and the next capture is re-initialised "
		    "(vayu_mic_cold=%u); AFE port %#x (vayu_mic_port)\n", mic_cold_start ? 1 : 0, mic_port_id);
	}
	if (amp_ear_enabled) {
		say("vayu-audio: vayu_audio_ear=1: the earpiece's TAS2564 at 0x4d, DVC index %u (%d dB)\n", ear_dvc_index,
		    2 * (int)ear_dvc_index - 110);
	}
	/*
	 * vayu_call_audio=1: the QMI VOICE client (bsd/dev/vayu_voice.c, vayu_call=1|2) is the owner of the
	 * q6voice path: this module's thread serves its requests, and the audio thread holds the codec and
	 * the DSP for it (call_audio_hold).
	 */
	if (PE_parse_boot_argn("vayu_call_mic_share", &call_mic_share, sizeof(call_mic_share)) && call_mic_share != 0) {
		say("vayu-audio: vayu_call_mic_share=1: /dev/hakios-mic pauses cleanly during q6voice calls\n");
	}
	if (PE_parse_boot_argn("vayu_call_audio", &call_audio_arg, sizeof(call_audio_arg)) && call_audio_arg != 0) {
		call_audio = true;
		PE_parse_boot_argn("vayu_call_audio_secs", &call_audio_secs, sizeof(call_audio_secs));
		if (call_audio_secs == 0) {
			call_audio_secs = 3600;
		}
		call_audio_secs = call_audio_secs > 86400 ? 86400 : call_audio_secs;
		PE_parse_boot_argn("vayu_call_audio_mode", &call_audio_forced, sizeof(call_audio_forced));
		if (call_audio_forced != 2 && call_audio_forced != 3) {
			if (call_audio_forced != 0) {
				say("vayu-audio: vayu_call_audio_mode=%u is refused: 0 (from the call), 2 (VoLTE) and "
				    "3 (CS) only\n", call_audio_forced);
			}
			call_audio_forced = 0;
		}
		PE_parse_boot_argn("vayu_call_route", &call_route_arg, sizeof(call_route_arg));
		PE_parse_boot_argn("vayu_call_dl_receiver", &call_dl_receiver, sizeof(call_dl_receiver));
		PE_parse_boot_argn("vayu_call_dl_speaker", &call_dl_speaker, sizeof(call_dl_speaker));
		if (call_route_arg != 0) {
			say("vayu-audio: vayu_call_route=1: a call starts on the earpiece and follows CommCenter's "
			    "audio path (receiver = downlink %d, speaker = downlink %d; -1: not set)\n",
			    call_dl_receiver == 0xffffffffu ? -1 : (int)call_dl_receiver,
			    call_dl_speaker == 0xffffffffu ? -1 : (int)call_dl_speaker);
		}
		PE_parse_boot_argn("vayu_call_audio_retry", &call_audio_retry, sizeof(call_audio_retry));
		if (call_audio_retry == 0) {
			call_audio_retry = 1;
		}
		call_audio_retry = call_audio_retry > 300 ? 300 : call_audio_retry;
		{
			uint32_t fix_arg = 0, real_arg = 0;

			if (PE_parse_boot_argn("vayu_voice_fix", &fix_arg, sizeof(fix_arg)) && fix_arg != 0) {
				call_fix = true;
				say("vayu-audio: vayu_voice_fix=1: the call's path follows the whole call (a held call, "
				    "a multiparty one and a VoLTE/CS change), and with vayu_call_route=1 the earpiece "
				    "becomes its route when the call reaches CONVERSATION, not when the path comes up\n");
			}
			PE_parse_boot_argn("vayu_voice_real", &real_arg, sizeof(real_arg));
			if (real_arg == 1) {
				call_real = true;
				if (call_route_arg == 0) {
					say("vayu-audio: vayu_voice_real=1 needs vayu_call_route=1 (the call's own "
					    "amplifier): the level is not applied\n");
					call_real = false;
				} else {
					say("vayu-audio: vayu_voice_real=1: the call's level is applied to the amplifier "
					    "the call is on -- vayu_voice_dvc (40, -30 dB, by default) less iOS's volume in "
					    "2 dB steps, muffled at zero, never above the earpiece's ceiling -- and the "
					    "media's indices come back when the call's path goes down\n");
				}
			} else if (real_arg != 0) {
				say("vayu-audio: vayu_voice_real=%u is refused: 0 (as before) and 1 only\n", real_arg);
			}
		}
		if (level < 3) {
			say("vayu-audio: vayu_call_audio=1 needs vayu_audio>=3 (the DSP up) and vayu_jack>=2 (the codec): "
			    "the call's path will not be possible\n");
		}
		say("vayu-audio: vayu_call_audio=1 vayu_call_audio_secs=%u vayu_call_audio_mode=%u "
		    "vayu_call_audio_retry=%u: the QMI VOICE client starts and stops the path when a call is in "
		    "conversation\n", call_audio_secs, call_audio_forced, call_audio_retry);
		if (kernel_thread_start(call_audio_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			say("vayu-audio: vayu_call_audio=1: no thread: the call client's path is not possible\n");
			call_audio = false;
		}
	}
	if (kernel_thread_start(audio_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * Standalone probe hook for vayu_audio_selftest=1 or vayu_jack_mic=1 when vayu_audio27=1 is not set.
 * When vayu_audio27=1 IS set, hakios.audio.c's VAYU_HOOK runs first and calls vayu_audio_init(), setting audio_inited.
 * Default=0: if none of these flags are passed, returns immediately and touches nothing.
 */
static void
vayu_audio_probe_start(void)
{
	if (audio_inited || vayu_arg("vayu_audio27")) {
		return;
	}
	if (!vayu_arg("vayu_audio_selftest") && !vayu_arg("vayu_jack_mic")) {
		return;
	}
	if (loader_quiesce_register("vayu-audio", vayu_audio_quiesce) != 0) {
		printf("vayu-audio: no quiesce slot: the DSP and amplifiers may not quiesce on exit\n");
	}
	vayu_audio_init();
}

VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, audio_probe, vayu_audio_probe_start);
