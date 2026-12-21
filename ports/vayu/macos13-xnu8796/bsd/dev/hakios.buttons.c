/*
 * The buttons of the POCO X5 Pro (redwood) -- power, volume up, volume down -- as a source of
 * button records for /dev/hakios-touch (sys/hakios.input.h). Only with boot-arg buttons=1:
 * every address below belongs to this phone.
 *
 * None of the three is a pin of the SoC. They are inputs of two of the power management chips:
 *   power        KPDPWR_N of the power-on block ("PON") of the PMK8350
 *   volume down  RESIN_N of the same block
 *   volume up    GPIO6 of the PM7325, pulled up; the key pulls it low
 * On vayu: KPDPWR_N/RESIN_N of the PM8150's power-on block (0x0800) and GPIO6 of the PM8150 (0xc000).
 * Both chips sit on the SPMI bus (slaves 0 and 1), and the way to that bus is the SoC's "PMIC
 * arbiter": it owns the bus and gives each of the systems on the chip (this one, the modem, the
 * always-on processor, TrustZone...) a set of registers per PMIC peripheral -- a "channel" -- to
 * ask for a transfer with. Reads go through the "observer" channels, which every system has for
 * every peripheral, whoever owns it.
 *
 * THIS DRIVER ONLY READS THE KEYS. Nothing is written to either chip for them, neither a register
 * of a PMIC nor the configuration of the pin: the PMICs make the phone's supplies, and a wrong
 * write there can switch one off. The firmware reads the same keys itself (volume down and volume
 * up choose between fastboot and recovery) and has left both inputs as they are needed; the driver
 * checks that before it believes them, and where it finds something else it says so and leaves
 * that key alone.
 *
 * The one write path in this file is the arbiter's, for the charger (hakios_spmi_update below): it
 * writes only through a channel the arbiter's own configuration says this system owns, only for a
 * driver whose boot-arg asks for it (vayu_chg_enable=1, bsd/dev/hakios.battery.c), and with the
 * read, the write and the read back under one lock. Without that boot-arg nothing calls it and no
 * register of any PMIC is written at all.
 *
 * The mapping of the arbiter is this file's too, but not this driver's alone: hakios_spmi_arbiter_map()
 * maps it and checks its version once, whoever asks first -- this driver at its step 1 (buttons=1), or
 * the charger's module, which reads and writes the PMIC's registers with vayu_chg_enable=1 whether the
 * keys are driven or not. An id asked of hakios_spmi_peek()/owned()/update() is twelve bits (slave << 8 |
 * peripheral: 0x213 is the PM8150B's USBIN), and anything else is refused rather than looked for.
 *
 * What a press is: the PON's "real time status" has a bit per key, set while the key is held
 * (after the block's own debouncing); the GPIO's has the level of the pin. A thread reads the
 * two registers 60 times a second, and a key has changed when two looks in a row say so. A key
 * that reads as held before it has ever been seen released is not believed (a pin that is not
 * what it was taken for must not become a volume key held down for the whole session).
 * No interrupt is used; what one would take is said at the end of this file.
 *
 * The mapping: the phone has what the iPhone X has, whose user space runs here -- a side button
 * and two volume keys, no home button. Power is the side button (HAKIOS_BUTTON_LOCK).
 *
 * The bring-up is made in steps, each said in the log before it is made. Boot-arg
 * buttons_steps=N stops after the first N:
 *   1  map the arbiter and read its version             (the first access to that block)
 *   2  find the channels of the two peripherals         (reads of the arbiter's tables)
 *   3  ask each peripheral what it is                   (the first transfers on the bus)
 *   4  read how the keys' inputs are set up, and what they say now
 *   5  watch them                                       (the default)
 *
 * Register layouts: Linux drivers/spmi/spmi-pmic-arb.c (arbiter version 5),
 * drivers/input/misc/pm8941-pwrkey.c (the "pmk8350" kind), drivers/pinctrl/qcom/pinctrl-spmi-gpio.c,
 * and the phone's own device tree (qcom,spmi@c440000, pon_hlos@1300, gpio_keys).
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <os/atomic_private.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/vayu_wled.h> /* F44_05_BTN_INC */
#include <sys/vayu_mac13_input_disp_f44_logic.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

/*
 * Every line goes to the loader's log directly as well: without -v the kernel's own messages
 * reach that log only at the end of a run (with the kernel's message buffer), and "xl log"
 * during a run is to show a press when it happens.
 */
extern void loader_log_putc(char c);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return ml_get_interrupts_enabled() ? printf("%s", line) : (int)strlen(line);   /* (not with interrupts off) */
}
#define printf say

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

/* ---- the PMIC arbiter ---------------------------------------------------------------------------- */

#define ARB_CORE_PHYS           0x0c440000UL    /* "core": the version, and which peripheral each channel is */
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL    /* "cnfg": which system owns each channel */
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL    /* "obsrvr": 0x10000 per system, 0x80 per channel in it */
#define ARB_OBSERVER_SIZE       0x10000UL       /* ours is the first */
#define ARB_SYSTEM              0               /* who we are to the arbiter: the device tree's "qcom,ee" */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u     /* what follows is version 5's; 7 moved things again */
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004           /* [10:0] the number of channels */
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* core: [19:8] slave and peripheral, [24] interrupts go to the owner */
/*
 * [19:8] of that word is the peripheral's "PPID", twelve bits: the slave in [11:8] and the peripheral in [7:0] -- the way
 * this tree names one too (slave << 8 | peripheral: the PM8150B, slave 2, is 0x210 CHGR, 0x213 USBIN, 0x216 MISC). A
 * value from the table is compared only against those twelve bits, and an id that cannot be one of them (zero, or
 * anything above them) is refused before a transfer is made instead of being looked for and missed.
 */
#define ARB_PPID(map)           (((map) >> 8) & 0xfff)
#define ARB_PPID_VALID(id)      (((id) & 0xf000) == 0 && (id) != 0)
#define ARB_CHANNEL_INTERRUPTS  (1u << 24)
#define ARB_OWNER(n)            (0x700 + 4 * (n))       /* cnfg: [2:0] the system that may write through channel n */
#define ARB_MAX_CHANNELS        512

#define OBSERVER_COMMAND        0x00
#define OBSERVER_STATUS         0x08
#define OBSERVER_DATA0          0x18            /* the bytes read, the first in the lowest byte */
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_READ            (1u << 27)      /* "extended register read long"; [11:4] register, [2:0] bytes - 1 */
#define READ_TIMEOUT_US         2000            /* a read takes some tens of microseconds */

static vm_offset_t arb_core, arb_cnfg, arb_observer;
static uint32_t arb_channels = ARB_MAX_CHANNELS;        /* ARB_FEATURES as mapped: how many there are to look at */

/*
 * One transfer at a time through the arbiter for this system, whoever asks (the flashlight's
 * driver, bsd/dev/hakios.torch.c, as well): with two at once the arbiter drops one ("the transfer
 * was dropped"), as Linux never lets happen (one lock for the bus).
 */
static LCK_GRP_DECLARE(spmi_lck_grp, "hakios-spmi");
static LCK_SPIN_DECLARE(spmi_lock, &spmi_lck_grp);
static LCK_MTX_DECLARE(arb_map_lock, &spmi_lck_grp);    /* the mapping (ml_io_map may sleep: a thread, once) */
static int      arb_map_state;                          /* 0 not looked at; 1 version 5, mapped; -1 not to be used */

void
hakios_spmi_lock(void)
{
	lck_spin_lock(&spmi_lock);
}

void
hakios_spmi_unlock(void)
{
	lck_spin_unlock(&spmi_lock);
}

/*
 * The arbiter mapped and its version checked: once, by whichever driver needs it first -- buttons_thread() below at its
 * step 1 (buttons=1), or hakios.battery.c with vayu_chg_enable=1, which reads the charger's own registers and cannot
 * wait for a driver of the keys that a run may not start at all. Until this answered true there is no peek and no
 * write: a driver that asked before it is up asks again and nothing is written (hakios.battery.c chg_poll()).
 *
 * A thread's call only (ml_io_map may sleep, and the spin lock of a transfer is not held here). False: the arbiter
 * cannot be mapped, is not version 5, or was found not to be -- each said in the log once.
 */
bool
hakios_spmi_arbiter_map(void)
{
	uint32_t version, channels;

	lck_mtx_lock(&arb_map_lock);
	if (arb_map_state != 0) {
		lck_mtx_unlock(&arb_map_lock);
		return arb_map_state > 0;
	}
	arb_map_state = -1;
	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	if (arb_core == 0 || arb_cnfg == 0 || arb_observer == 0) {
		printf("buttons: the PMIC arbiter cannot be mapped (%#lx, %#lx, %#lx): no PMIC register is read and none is "
		    "written\n", ARB_CORE_PHYS, ARB_CNFG_PHYS, ARB_OBSERVER_PHYS);
		goto out;
	}
	version = rd(arb_core + ARB_VERSION);
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	printf("buttons: PMIC arbiter version %#x, %u channels\n", version, channels);
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
		printf("buttons: this driver knows version 5 of the arbiter only: no PMIC register is read and none is "
		    "written\n");
		goto out;
	}
	arb_channels = channels == 0 || channels > ARB_MAX_CHANNELS ? ARB_MAX_CHANNELS : channels;
	os_atomic_store(&arb_map_state, 1, release);    /* (the pointers above are what it publishes) */
out:
	lck_mtx_unlock(&arb_map_lock);
	return arb_map_state > 0;
}

/* Is the arbiter up (mapped, version 5)? Read alone: this asks for nothing and maps nothing. */
bool
hakios_spmi_arbiter_mapped(void)
{
	return os_atomic_load(&arb_map_state, acquire) > 0;
}

/* The first channel of `id' (ARB_PPID) in the arbiter's own table, or -1: twelve bits against twelve bits. */
static int
arb_channel_of(uint16_t id)
{
	if (!ARB_PPID_VALID(id)) {
		return -1;
	}
	for (uint32_t n = 0; n < arb_channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n));

		if (map != 0 && ARB_PPID(map) == id) {
			return (int)n;
		}
	}
	return -1;
}

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral: the high byte of its register addresses */
	uint16_t        channel;
	bool            found;
	uint8_t         subtype;        /* as read in step 3 */
};
extern bool (*hakios_display_power)(bool on);  /* MiniIOMobileFramebuffer.cpp: the backlight, if a driver has one */
extern void vayu_hid_cancel_power_hold(void) __attribute__((weak)); /* F44_05_BTN_CHORD_STATE */
static struct vayu_f44_btn_chord gMacBtnChords;
static bool gMacPwrBtnActive;

static bool
buttons_send_hid_key(void *ctx, uint32_t usage, bool down)
{
	(void)ctx;
	return vayu_hid_key(usage, down);
}
extern void IOSleep(unsigned int milliseconds);

static struct peripheral pon = { .name = "the PM8150's power-on block", .id = 0x008 };            /* registers 0x0800 of slave 0 */
/*
 * GPIO6 is registers 0xc500, not 0xc000 (that is GPIO1): a PMIC GPIO is 0x100 of registers each from 0xc000
 * (vendor pinctrl-spmi-gpio.c:1173, pad->base = start + i * 0x100), and the PM8150's gpio6 interrupt is
 * peripheral 0xc5 (pm8150.dtsi:115,119). Before, volume up was read from GPIO1 and never changed.
 */
static struct peripheral pin = { .name = "GPIO6 of the PM8150", .id = 0x0c5 };                    /* registers 0xc500 of slave 0 */

/* How the reads have gone: said once a minute. */
static struct {
	uint64_t reads, failed, total_ns, longest_ns, last_ns;
} bus;

/*
 * Read `count` (1 to 8) registers of a peripheral, from register `reg` on. Returns NULL, or what
 * went wrong.
 */
static const char *
spmi_read(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * p->channel;
	uint64_t start = mach_absolute_time(), now, interval, taken;
	uint32_t status, data[2];
	const char *problem = NULL;

	nanoseconds_to_absolutetime(READ_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	hakios_spmi_lock();
	wr(channel + OBSERVER_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	do {
		status = rd(channel + OBSERVER_STATUS);
		now = mach_absolute_time();
	} while (!(status & STATUS_DONE) && now - start < interval);
	data[0] = rd(channel + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
	hakios_spmi_unlock();

	if (!(status & STATUS_DONE)) {
		problem = "no answer from the arbiter";
	} else if (status & STATUS_DENIED) {
		problem = "the arbiter refuses";
	} else if (status & STATUS_FAILURE) {
		problem = "the transfer failed (nobody at that address?)";
	} else if (status & STATUS_DROPPED) {
		problem = "the transfer was dropped";
	} else {
		for (uint32_t i = 0; i < count; i++) {
			bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
		}
	}
	absolutetime_to_nanoseconds(now - start, &taken);
	bus.reads++;
	bus.total_ns += taken;
	bus.last_ns = taken;
	if (taken > bus.longest_ns) {
		bus.longest_ns = taken;
	}
	if (problem != NULL) {
		bus.failed++;
	}
	return problem;
}

/*
 * Which channel is that peripheral's. Several can be: one per system that may write to it. As
 * Linux chooses: the first, unless a later one is ours to write through.
 */
static void
find_channel(struct peripheral *p, uint32_t channels)
{
	if (!ARB_PPID_VALID(p->id)) {
		printf("buttons: %#x is not a peripheral of this arbiter (slave << 8 | peripheral, twelve bits)\n", p->id);
		return;
	}
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n)), owner;

		if (map == 0 || ARB_PPID(map) != p->id) {
			continue;
		}
		owner = rd(arb_cnfg + ARB_OWNER(n)) & 7;
		printf("buttons: channel %u is %s (%#x); written by system %u%s\n", n, p->name, map, owner,
		    (map & ARB_CHANNEL_INTERRUPTS) ? ", which also gets its interrupts" : "");
		if (!p->found || owner == ARB_SYSTEM) {
			p->found = true;
			p->channel = (uint16_t)n;
		}
	}
	if (!p->found) {
		printf("buttons: no channel of the arbiter is %s (slave %u, peripheral %#x)\n", p->name, p->id >> 8, p->id & 0xff);
	}
}

/*
 * One register of any peripheral, read through our observer channel, for other drivers (the battery's
 * charger state): `id` = slave << 8 | peripheral, twelve bits. Read only; false until the arbiter is
 * mapped (hakios_spmi_arbiter_map(), whichever driver mapped it), for an id that cannot be a channel's,
 * or if no channel is that peripheral's. Channels are looked up once and kept (sixteen at most).
 *
 * The table is looked at and added to under the arbiter's spin lock: the battery's and the charger's
 * threads ask at the same time, and two of them finding the same id new must make one entry, not two
 * (sixteen entries, and the second writer of one id would be a lost one).
 */
bool
hakios_spmi_peek(uint16_t id, uint8_t reg, uint8_t *value)
{
	static struct peripheral kept[16];       /* (battery 5, thermal 3, charger limits 2: more than 8) */
	static unsigned count;
	struct peripheral *p = NULL;
	int channel;

	if (!hakios_spmi_arbiter_mapped() || arb_core == 0 || arb_observer == 0 || !ARB_PPID_VALID(id)) {
		return false;
	}
	hakios_spmi_lock();
	for (unsigned i = 0; i < count; i++) {
		if (kept[i].id == id) {
			p = &kept[i];
		}
	}
	if (p == NULL) {
		if (count == sizeof(kept) / sizeof(kept[0])) {
			hakios_spmi_unlock();
			return false;
		}
		p = &kept[count];
		p->name = "a peripheral asked for by another driver";
		p->id = id;
		channel = arb_channel_of(id);
		p->found = channel >= 0;
		p->channel = channel >= 0 ? (uint16_t)channel : 0;
		p->subtype = 0;
		count++;                /* (kept even if not found: not looked for again) */
	}
	hakios_spmi_unlock();
	return p->found && spmi_read(p, reg, value, 1) == NULL;
}

/*
 * vayu_chg_enable=1 (bsd/dev/hakios.battery.c): one register of a peripheral written, read-modify-write, through the
 * arbiter channel this system owns for it -- never another's (cnfg ARB_OWNER is ours, as Linux spmi-pmic-arb.c
 * pmic_arb_offset_v5 requires for PMIC_ARB_CHANNEL_RW). The channel's write window: "chnls" 0x0c600000 + 0x10000 *
 * channel (pmic_arb_offset_v5); WDATA0 0x10, then the command EXT_WRITEL (opcode 0) [11:4] register, [2:0] bytes - 1,
 * and STATUS 0x08 polled (pmic_arb_write_cmd). The read, the write and the read back are under the arbiter's one lock
 * together: no other writer (the flashlight, WLED, haptics) gets between them. mask 0: `value` written as it is (a
 * command register), nothing read.
 *
 * False if the arbiter is not mapped (hakios_spmi_arbiter_map(), whichever driver mapped it), `id` cannot be one of its
 * channels' (twelve bits), the channel is not ours, or a transfer fails. The window is
 * mapped once, from a thread; the table of windows is read under a spin lock, so hakios_battery_quiesce() may call
 * this with interrupts off on the way back to the loader and only ever fail rather than sleep.
 */
#define ARB_CHNLS_PHYS          0x0c600000UL    /* "chnls": 0x10000 per channel, its owner's writes */
#define CHANNEL_WDATA0          0x10
#define COMMAND_WRITE           (0u << 27)      /* "extended register write long" */
#define WRITE_TIMEOUT_US        2000

static LCK_GRP_DECLARE(spmi_write_lck_grp, "hakios-spmi-write");
static LCK_MTX_DECLARE(spmi_write_lock, &spmi_write_lck_grp);   /* the write windows' table (ml_io_map may block) */
static LCK_SPIN_DECLARE(spmi_windows_lock, &spmi_write_lck_grp); /* the same table, looked at where nothing sleeps */
static struct {
	uint16_t id, channel;
	vm_offset_t write;
} spmi_writable[8];
static unsigned spmi_writable_count;

/* the channel of `id` this system owns, or -1 (the arbiter's tables as they are now) */
static int
spmi_owned_channel(uint16_t id)
{
	if (!ARB_PPID_VALID(id)) {
		return -1;              /* (not a peripheral of this arbiter: nothing of the table can be it) */
	}
	for (uint32_t n = 0; n < arb_channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n));

		if (map != 0 && ARB_PPID(map) == id && (rd(arb_cnfg + ARB_OWNER(n)) & 7) == ARB_SYSTEM) {
			return (int)n;
		}
	}
	return -1;
}

bool
hakios_spmi_owned(uint16_t id)
{
	if (!hakios_spmi_arbiter_mapped() || arb_core == 0 || arb_cnfg == 0) {
		return false;
	}
	return spmi_owned_channel(id) >= 0;     /* (the mapping is version 5 only: checked once, there) */
}

/* one observer read or channel write, with the lock held: the status, or 0 after WRITE_TIMEOUT_US */
static uint32_t
spmi_transfer_locked(vm_offset_t channel, uint32_t command)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(WRITE_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	wr(channel + OBSERVER_COMMAND, command);
	do {
		status = rd(channel + OBSERVER_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return status & STATUS_DONE ? status : 0;
}

#define SPMI_OK(status)         ((status) != 0 && !((status) & (STATUS_DENIED | STATUS_FAILURE | STATUS_DROPPED)))

/* The window of `id` as the table has it, or 0 (under the spin lock: a quiesce asks with interrupts off). */
static vm_offset_t
spmi_window_lookup(uint16_t id, uint16_t *channel)
{
	vm_offset_t write = 0;

	lck_spin_lock(&spmi_windows_lock);
	for (unsigned i = 0; i < spmi_writable_count && write == 0; i++) {
		if (spmi_writable[i].id == id) {
			write = spmi_writable[i].write;
			*channel = spmi_writable[i].channel;
		}
	}
	lck_spin_unlock(&spmi_windows_lock);
	return write;
}

/*
 * The window of `id` mapped, if this system owns one of its channels; 0 if it does not, or (with interrupts off) if it
 * is not mapped yet: the way back to the loader must not sleep or map. Everything else is a thread.
 *
 * The table is looked at again with the mapping lock held: the charger's thread and the way back to the loader may ask
 * for the same peripheral at once, and the second one must find the first one's window (one entry, one mapping) and
 * must not be able to push the table past its eight entries -- the check inside the spin lock is what makes the count
 * and the table one thing.
 */
static vm_offset_t
spmi_window_map(uint16_t id, uint16_t *channel)
{
	vm_offset_t write, mapped;
	int n;

	if (!ml_get_interrupts_enabled()) {
		return 0;
	}
	if (!ARB_PPID_VALID(id)) {
		return 0;
	}
	lck_mtx_lock(&spmi_write_lock);
	mapped = spmi_window_lookup(id, channel);
	if (mapped != 0) {
		lck_mtx_unlock(&spmi_write_lock);
		return mapped;
	}
	n = spmi_owned_channel(id);
	if (n < 0) {
		lck_mtx_unlock(&spmi_write_lock);
		return 0;
	}
	write = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * (uint32_t)n, 0x1000);
	if (write == 0) {
		lck_mtx_unlock(&spmi_write_lock);
		return 0;
	}
	lck_spin_lock(&spmi_windows_lock);
	if (spmi_writable_count >= sizeof(spmi_writable) / sizeof(spmi_writable[0])) {
		lck_spin_unlock(&spmi_windows_lock);
		lck_mtx_unlock(&spmi_write_lock);
		return 0;
	}
	spmi_writable[spmi_writable_count].id = id;
	spmi_writable[spmi_writable_count].channel = (uint16_t)n;
	spmi_writable[spmi_writable_count].write = write;
	spmi_writable_count++;
	lck_spin_unlock(&spmi_windows_lock);
	lck_mtx_unlock(&spmi_write_lock);
	*channel = (uint16_t)n;
	printf("buttons: peripheral %#x is written through channel %u's own window (%#lx)\n", id, n,
	    (unsigned long)(ARB_CHNLS_PHYS + 0x10000UL * (uint32_t)n));
	return write;
}

bool
hakios_spmi_update(uint16_t id, uint8_t reg, uint8_t mask, uint8_t value, uint8_t *before, uint8_t *after,
    bool *written)
{
	vm_offset_t write, observer;
	uint16_t channel = 0;
	uint8_t old = 0, next = value, back = 0;
	uint32_t status;
	bool ok = false;

	*written = false;
	*before = *after = 0;
	/*
	 * `id` is twelve bits (slave << 8 | peripheral: 0x21370 is USBIN's ICL at 0x213, register 0x70) and it is kept as
	 * sixteen all the way here -- the charger's own write path used to hold it in a uint8_t, which left 0x13 of 0x213,
	 * a channel that is nobody's: the raise to 900 mA was refused for the whole run with "not written". Nothing above
	 * twelve bits can be a channel's, so an id that does not fit them is refused here by name.
	 */
	if (!hakios_spmi_arbiter_mapped() || arb_core == 0 || arb_cnfg == 0 || arb_observer == 0 || !ARB_PPID_VALID(id)) {
		return false;
	}
	write = spmi_window_lookup(id, &channel);
	if (write == 0 && (write = spmi_window_map(id, &channel)) == 0) {
		return false;
	}
	observer = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * channel;

	hakios_spmi_lock();
	/* (the channel still that peripheral's, and ours) */
	if (ARB_PPID(rd(arb_core + ARB_CHANNEL(channel))) != id ||
	    (rd(arb_cnfg + ARB_OWNER(channel)) & 7) != ARB_SYSTEM) {
		goto out;
	}
	if (mask != 0) {
		status = spmi_transfer_locked(observer, COMMAND_READ | (uint32_t)reg << 4);
		if (!SPMI_OK(status)) {
			goto out;
		}
		old = (uint8_t)rd(observer + OBSERVER_DATA0);
		next = (uint8_t)((old & ~mask) | (value & mask));
		if (next == old) {
			*before = *after = old;
			ok = true;
			goto out;
		}
	}
	wr(write + CHANNEL_WDATA0, next);
	status = spmi_transfer_locked(write, COMMAND_WRITE | (uint32_t)reg << 4);
	if (!SPMI_OK(status)) {
		goto out;
	}
	if (mask != 0) {
		status = spmi_transfer_locked(observer, COMMAND_READ | (uint32_t)reg << 4);
		if (!SPMI_OK(status)) {
			goto out;
		}
		back = (uint8_t)rd(observer + OBSERVER_DATA0);
		if ((back & mask) != (next & mask)) {
			goto out;
		}
	}
	*before = old;
	*after = mask != 0 ? back : next;
	*written = true;
	ok = true;
out:
	hakios_spmi_unlock();
	return ok;
}

/* ---- the two peripherals ------------------------------------------------------------------------- */

/* every peripheral of these PMICs */
#define REG_TYPE                0x04
#define REG_SUBTYPE             0x05
#define REG_RT_STATUS           0x10            /* the inputs as they are now */
#define REG_INT_SET_TYPE        0x11            /* interrupts: a bit per input in each of these */
#define REG_INT_POLARITY_HIGH   0x12
#define REG_INT_POLARITY_LOW    0x13
#define REG_INT_ENABLED         0x15
#define REG_INT_LATCHED         0x18
#define REG_INT_PENDING         0x19

/* the power-on block, of the kind that is split in two ("generation 3"): this is its half for the operating system */
#define PON_TYPE                0x01
#define PON_SUBTYPE_HLOS        0x04            /* vayu's PM8150 is 0x04; redwood's PMK8350 is 0x09 */
#define PON_SUBTYPE_HLOS_END    0x09
/*
 * The keys' bits in the status (and interrupt) registers depend on the block's generation. The split
 * "generation 3" HLOS half (redwood's PMK8350, subtype 0x09): KPDPWR bit 7, RESIN bit 6. The PM8150's
 * PON_GEN2_PRIMARY (subtype 0x04, vayu; vendor qpnp-power-on.c:47-51) and the older ones: KPDPWR bit 0,
 * RESIN bit 1, CBLPWR bit 2 (qpnp-power-on.c:121-123, read at :1112 and :1162-1168). Vayu's status read
 * 0x04 at rest with USB in = CBLPWR (the bring-up notes), consistent with that map.
 */
#define PON_GEN3_KPDPWR         0x80
#define PON_GEN3_RESIN          0x40
#define PON_GEN2_KPDPWR         0x01
#define PON_GEN2_RESIN          0x02
static uint8_t PON_KPDPWR = PON_GEN3_KPDPWR, PON_RESIN = PON_GEN3_RESIN;

/* a GPIO of the low or medium voltage kind */
#define GPIO_TYPE               0x10
#define GPIO_SUBTYPE_LV         0x10
#define GPIO_SUBTYPE_MV_VIN3    0x13            /* 0x10 to 0x13: one layout */
#define GPIO_LEVEL              0x01            /* in the status */
#define GPIO_REG_MODE           0x40            /* [1:0]: 0 input, 1 output, 2 both, 3 analog */
#define GPIO_REG_SUPPLY         0x41
#define GPIO_REG_PULL           0x42            /* [2:0]: 0 to 3 up (30, 1.5, 31.5 uA, 1.5 with a boost), 4 down, 5 none */
#define GPIO_REG_ENABLE         0x46            /* [7] */

#define POLL_MS                 16
#define MINUTE_TICKS            (60 * 1000 / POLL_MS)

static struct button {
	const char *    name;
	uint32_t        record;         /* HAKIOS_BUTTON_* */
	bool            usable;         /* its input is what it was taken for */
	bool            live;           /* it has been seen released */
	bool            last;           /* the look before this one */
	bool            down;           /* as reported */
	uint64_t        since;          /* when it went down */
	uint32_t        presses;
} power = { .name = "power", .record = HAKIOS_BUTTON_LOCK },
    volume_up = { .name = "volume up", .record = HAKIOS_BUTTON_VOLUME_UP },
    volume_down = { .name = "volume down", .record = HAKIOS_BUTTON_VOLUME_DOWN };

/* "12.345 s (08:13:05.918 UTC)": since boot as in the log's own stamps, and as the daemons' lines have it */
static void
now_text(char *text, size_t size, uint64_t now)
{
	clock_sec_t seconds;
	clock_usec_t micro;
	uint64_t up;

	absolutetime_to_nanoseconds(now, &up);
	clock_get_calendar_microtime(&seconds, &micro);
	snprintf(text, size, "%llu.%03llu s (%02u:%02u:%02u.%03u UTC)", up / NSEC_PER_SEC, up / NSEC_PER_MSEC % 1000,
	    (unsigned)(seconds / 3600 % 24), (unsigned)(seconds / 60 % 60), (unsigned)(seconds % 60), (unsigned)(micro / 1000));
}

static void
button_look(struct button *b, bool pressed)
{
	uint64_t now = mach_absolute_time(), held;
	bool steady = pressed == b->last;
	char when[64];

	b->last = pressed;
	if (!b->usable || !steady) {
		return;
	}
	if (!b->live) {
		if (!pressed) {
			b->live = true;
			printf("buttons: %s is released now: believed from here on\n", b->name);
		}
		return;
	}
	if (pressed == b->down) {
		return;
	}
	b->down = pressed;
	now_text(when, sizeof(when), now);
	if (pressed) {
		b->since = now;
		b->presses++;
		printf("buttons: %s PRESSED at %s\n", b->name, when);
	} else {
		absolutetime_to_nanoseconds(now - b->since, &held);
		printf("buttons: %s released at %s, after %llu ms\n", b->name, when, held / NSEC_PER_MSEC);
	}
	/*
	 * A press of power always gives the panel its backlight back (vayu_wled.c, vayu_wled=2): if iOS
	 * powered the display down and never asks for it again, the screen must not stay dark. iOS's own
	 * request that follows (off when it locks) is then honoured as usual.
	 */
	if (pressed && b == &power && !gMacPwrBtnActive) { /* F44_05_BTN_CHORD_LOOK */
		bool (*display_power)(bool) = os_atomic_load(&hakios_display_power, acquire);

		if (display_power != NULL) {
			display_power(true);
		}
	}
	struct vayu_f44_chord_result cres;
	vayu_f44_btn_chord_feed(&gMacBtnChords, b->record, pressed, &cres);
	if (cres.cancel_power_hold && vayu_hid_cancel_power_hold != NULL) {
		vayu_hid_cancel_power_hold();
	}
	if (cres.action == VAYU_F44_CHORD_ACCESSIBILITY_KBD) {
		bool ok = vayu_f44_dispatch_accessibility_kbd(buttons_send_hid_key, NULL);
		printf("buttons: chord VolUp+VolDown -> AssistiveControl (LALT+LGUI+F5) %s\n",
		    ok ? "sent" : "no keyboard");
	} else if (cres.action == VAYU_F44_CHORD_WLED_UP || cres.action == VAYU_F44_CHORD_WLED_DOWN) {
		int32_t dir = (cres.action == VAYU_F44_CHORD_WLED_UP) ? 1 : -1;
		uint32_t cur = vayu_wled_get();
		uint32_t next = vayu_f44_wled_chord_step(cur, dir);
		bool ok = vayu_wled_set(next);
		printf("buttons: chord Power+%s -> WLED %u -> %u (128..3600) %s\n",
		    dir > 0 ? "VolUp" : "VolDown", cur, next, ok ? "ok" : "skipped");
	}
	if (cres.forward_to_hid) {
		hakios_touch_post(pressed ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, b->record, 0, 0);
	}
}

/*
 * One key, pressed and let go: DOWN, HOLD_MS, UP. The display's wake-on-touch is what asks (vayu_display_power.c,
 * wake_on_touch_hid=1): a finger on a dark screen, and iOS is given the side button the power key gives it
 * (button_look() above), which is iOS's own way back from sleep. A hold longer than a second, or a button that
 * does not exist, is refused: this must never leave a key down or look like a long press (the side button's own
 * long press is the power-off panel).
 */
void
hakios_button_pulse(uint32_t which, uint32_t hold_ms)
{
	if (which == 0 || which > HAKIOS_BUTTON_HOME || hold_ms > 1000) {
		printf("buttons: a pulse of button %u for %u ms is not one this driver sends\n", which, hold_ms);
		return;
	}
	hakios_touch_post(HAKIOS_BUTTON_DOWN, which, 0, 0);
	if (hold_ms != 0) {
		IOSleep(hold_ms);
	}
	hakios_touch_post(HAKIOS_BUTTON_UP, which, 0, 0);
}

/* One look at both peripherals. */
static void
buttons_poll(void)
{
	static unsigned said;
	const char *problem;
	uint8_t status;

	if (power.usable || volume_down.usable) {
		problem = spmi_read(&pon, REG_RT_STATUS, &status, 1);
		if (problem == NULL) {
			button_look(&power, status & PON_KPDPWR);
			button_look(&volume_down, status & PON_RESIN);
		} else if (said < 8) {
			said++;
			printf("buttons: reading %s: %s\n", pon.name, problem);
		}
	}
	if (volume_up.usable) {
		problem = spmi_read(&pin, REG_RT_STATUS, &status, 1);
		if (problem == NULL) {
			button_look(&volume_up, !(status & GPIO_LEVEL));
		} else if (said < 8) {
			said++;
			printf("buttons: reading %s: %s\n", pin.name, problem);
		}
	}
}

/* Step 3: is each peripheral what the registers above are those of? */
static bool
identify(const struct peripheral *p, uint8_t type, uint8_t subtype_from, uint8_t subtype_to)
{
	const char *problem;
	uint8_t is[2];

	if (!p->found) {
		return false;
	}
	printf("buttons: next: read the type of %s through channel %u (2 registers, 0x%02x04)\n", p->name, p->channel, p->id & 0xff);
	problem = spmi_read(p, REG_TYPE, is, 2);
	if (problem != NULL) {
		printf("buttons: %s: %s\n", p->name, problem);
		return false;
	}
	printf("buttons: %s says type %#x, subtype %#x (the read took %llu us)\n", p->name, is[0], is[1], bus.last_ns / 1000);
	((struct peripheral *)(uintptr_t)p)->subtype = is[1];
	if (is[0] != type || is[1] < subtype_from || is[1] > subtype_to) {
		printf("buttons: ... which is not what this driver knows (type %#x, subtype %#x to %#x): left alone\n", type,
		    subtype_from, subtype_to);
		return false;
	}
	return true;
}

/* Step 4 for the power-on block: nothing to check but what it says now; its interrupt setup goes to the log. */
static void
pon_inputs(void)
{
	const char *problem;
	uint8_t r[8], more[2];

	printf("buttons: next: read the status and the interrupt setup of %s (registers 0x1310 to 0x1319)\n", pon.name);
	problem = spmi_read(&pon, REG_RT_STATUS, r, 8);
	if (problem == NULL) {
		problem = spmi_read(&pon, REG_INT_LATCHED, more, 2);
	}
	if (problem != NULL) {
		printf("buttons: %s: %s\n", pon.name, problem);
		return;
	}
	printf("buttons: power-on block: status %#x (power %s, volume down %s); interrupts: edge %#x, high %#x, low %#x, "
	    "enabled %#x, latched %#x, pending %#x\n", r[0], (r[0] & PON_KPDPWR) ? "HELD" : "released",
	    (r[0] & PON_RESIN) ? "HELD" : "released", r[REG_INT_SET_TYPE - REG_RT_STATUS], r[REG_INT_POLARITY_HIGH - REG_RT_STATUS],
	    r[REG_INT_POLARITY_LOW - REG_RT_STATUS], r[REG_INT_ENABLED - REG_RT_STATUS], more[0], more[1]);
	power.usable = volume_down.usable = true;
	power.last = r[0] & PON_KPDPWR;
	volume_down.last = r[0] & PON_RESIN;
}

/* Step 4 for the pin: it is volume up only if it is an input with a pull-up, and switched on. */
static void
pin_input(void)
{
	const char *problem;
	uint8_t c[8], status = 0;
	unsigned mode, pull;

	printf("buttons: next: read the setup and the level of %s (registers 0x8d40 to 0x8d47, 0x8d10)\n", pin.name);
	problem = spmi_read(&pin, GPIO_REG_MODE, c, 8);
	if (problem == NULL) {
		problem = spmi_read(&pin, REG_RT_STATUS, &status, 1);
	}
	if (problem != NULL) {
		printf("buttons: %s: %s\n", pin.name, problem);
		return;
	}
	mode = c[0] & 3;
	pull = c[GPIO_REG_PULL - GPIO_REG_MODE] & 7;
	printf("buttons: volume up's pin: mode %u (%s), supply %u, pull %u (%s), %s; registers 0x40.. = %02x %02x %02x %02x %02x %02x "
	    "%02x %02x; level %s\n", mode, mode == 0 ? "input" : mode == 1 ? "output" : mode == 2 ? "input and output" : "analog",
	    c[GPIO_REG_SUPPLY - GPIO_REG_MODE] & 7, pull, pull < 4 ? "up" : pull == 4 ? "down" : "none",
	    (c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80) ? "enabled" : "DISABLED", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
	    (status & GPIO_LEVEL) ? "high (released)" : "LOW (held)");
	if (mode != 0 || pull >= 4 || !(c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80)) {
		printf("buttons: volume up's pin is not an enabled input with a pull-up. Making it one is a write to the PMIC, "
		    "which this driver does not do: volume up is left alone\n");
		return;
	}
	volume_up.usable = true;
	volume_up.last = !(status & GPIO_LEVEL);
}

static void
say_summary(void)
{
	printf("buttons: so far %u presses of power, %u of volume up, %u of volume down; now%s%s%s%s; %llu reads of the bus, "
	    "%llu us each (the longest %llu), %llu failed\n", power.presses, volume_up.presses, volume_down.presses,
	    power.down ? " power" : "", volume_up.down ? " volume-up" : "", volume_down.down ? " volume-down" : "",
	    (power.down || volume_up.down || volume_down.down) ? " held" : " none held", bus.reads,
	    bus.reads ? bus.total_ns / bus.reads / 1000 : 0, bus.longest_ns / 1000, bus.failed);
}

static void
buttons_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t steps = (uint32_t)(uintptr_t)parameter;
	bool pon_known, pin_known;

	printf("buttons: step 1: map the PMIC arbiter (%#lx, %#lx, %#lx) and read its version\n", ARB_CORE_PHYS, ARB_CNFG_PHYS,
	    ARB_OBSERVER_PHYS);
	/*
	 * ... unless another driver got there first: hakios.battery.c with vayu_chg_enable=1 maps it for the charger, and
	 * this then finds it mapped (hakios_spmi_arbiter_map()). One mapping, one version check, one line in the log.
	 */
	if (!hakios_spmi_arbiter_map()) {
		printf("buttons: no PMIC arbiter of version 5: no buttons\n");
		goto out;
	}
	if (steps < 2) {
		goto out;
	}

	printf("buttons: step 2: look through the arbiter's table for the channels of the two peripherals\n");
	find_channel(&pon, arb_channels);
	find_channel(&pin, arb_channels);
	if (steps < 3) {
		goto out;
	}

	printf("buttons: step 3: the first transfers on the SPMI bus\n");
	pon_known = identify(&pon, PON_TYPE, PON_SUBTYPE_HLOS, PON_SUBTYPE_HLOS_END);
	if (pon_known && pon.subtype <= 0x05) {
		PON_KPDPWR = PON_GEN2_KPDPWR;
		PON_RESIN = PON_GEN2_RESIN;
	}
	if (pon_known) {
		printf("buttons: power-on block subtype %#x: power is status bit %#x, volume down %#x\n", pon.subtype, PON_KPDPWR,
		    PON_RESIN);
	}
	pin_known = identify(&pin, GPIO_TYPE, GPIO_SUBTYPE_LV, GPIO_SUBTYPE_MV_VIN3);
	if (steps < 4) {
		goto out;
	}

	printf("buttons: step 4: how the keys' inputs are set up\n");
	if (pon_known) {
		pon_inputs();
	}
	if (pin_known) {
		pin_input();
	}
	if (!power.usable && !volume_up.usable) {
		printf("buttons: nothing that can be read: no buttons\n");
		goto out;
	}
	if (power.last || volume_down.last || volume_up.last) {
		printf("buttons: a key reads as held before anything was watched:%s%s%s. It is not reported until it has been "
		    "seen released\n", power.last ? " power" : "", volume_up.last ? " volume-up" : "",
		    volume_down.last ? " volume-down" : "");
	}
	/* (a key that is released now is believed at once) */
	power.live = power.usable && !power.last;
	volume_down.live = volume_down.usable && !volume_down.last;
	volume_up.live = volume_up.usable && !volume_up.last;
	if (steps < 5) {
		goto out;
	}

	printf("buttons: step 5: watching%s%s%s, every %u ms: power is the side button\n", power.usable ? " power" : "",
	    volume_up.usable ? " volume-up" : "", volume_down.usable ? " volume-down" : "", POLL_MS);
	for (unsigned tick = 1;; tick++) {
		buttons_poll();
		/* once early on as well: a short run is to say what the reads cost too */
		if (tick % MINUTE_TICKS == 0 || tick == 10 * 1000 / POLL_MS) {
			say_summary();
		}
		if (bus.failed >= 1000 && bus.failed * 2 > bus.reads) {
			printf("buttons: more than half of %llu reads have failed: giving up\n", bus.reads);
			break;
		}
		delay_for_interval(POLL_MS, NSEC_PER_MSEC);
	}
out:
	if (steps < 5) {
		printf("buttons: stopping here (buttons_steps=%u)\n", steps);
	}
	thread_terminate(current_thread());
}

void
hakios_buttons_init(void)
{
	uint32_t enabled = 0, steps = 5;
	thread_t thread;

	/*
	 * On with the touch screen (the phone, somebody at it) unless buttons=0 says otherwise: a hand
	 * has pressed all three keys and each press and release was read as it was made.
	 */
	if (!PE_parse_boot_argn("buttons", &enabled, sizeof(enabled))) {
		uint32_t touch_screen = 0;

		enabled = PE_parse_boot_argn("touchscreen", &touch_screen, sizeof(touch_screen)) && touch_screen != 0;
	}
	if (!enabled) {
		return;
	}
	PE_parse_boot_argn("buttons_steps", &steps, sizeof(steps));
	if (steps == 0) {
		return;
	}
	{
		/* F44_05_BTN_CHORD_INIT: opt-in macos_btn_chords=1 (default 0) */
		uint32_t chords = 0, pwr_btn = 0;
		PE_parse_boot_argn("macos_btn_chords", &chords, sizeof(chords));
		PE_parse_boot_argn("macos_pwr_btn", &pwr_btn, sizeof(pwr_btn));
		gMacPwrBtnActive = (pwr_btn != 0);
		vayu_f44_btn_chord_init(&gMacBtnChords, chords != 0);
		if (chords != 0) {
			printf("buttons: macos_btn_chords=1: VolUp+VolDown=AssistiveControl (LALT+LGUI+F5), "
			    "Power+VolUp/Down=WLED +-15%% (128..3600)\n");
		}
	}
	if (kernel_thread_start(buttons_thread, (void *)(uintptr_t)steps, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * What interrupts would take, instead of looking 60 times a second:
 *
 *   - The arbiter has one interrupt line for all the PMICs' peripherals ("periph_irq": through the
 *     power domain controller's pin 1 to the interrupt controller's SPI 481). This kernel has no
 *     driver that takes a hardware interrupt other than the timer's so far; that is the first
 *     thing to add (a handler registered for one more interrupt of the GICv3 the kernel already
 *     drives, and that line unmasked and set to level, high).
 *   - Per channel, the arbiter has an enable bit ("ACC_ENABLE"), a status and a clear register
 *     (in the "chnls" region: 0x100, 0x104, 0x108 of 0x10000 per channel), and per system a
 *     summary of which channels have something. Those are writes to the arbiter, not to a PMIC.
 *   - But the peripheral must be told to raise them as well: for each key a bit in "interrupt
 *     type" (edge), "polarity high" and "polarity low" (both edges), and "enable set". Those are
 *     WRITES TO THE PMIC -- to the power-on block for power and volume down, to the GPIO for
 *     volume up -- unless the firmware has left them set; step 4 prints what it finds there.
 *     After an interrupt the peripheral's latched status is cleared by another write to it.
 *   - Only the system that owns a peripheral's channel gets its interrupts (step 2 prints the
 *     owners).
 * Looking costs two reads of some tens of microseconds each, 60 times a second (the minute's
 * summary line says what they really take), so the reason to want interrupts would not be
 * processor time; it would be a system that sleeps and is to be woken by a key, and this one
 * does not sleep.
 */
