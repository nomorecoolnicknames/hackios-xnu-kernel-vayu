/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * registers (:466-500), the looks and the debouncing (:529-596), step 3 (:621-646) and step 4 (:648-707) unchanged in
 * what they read and decide. Ported to xnu-12377 (B-BTN); what is different here:
 *  - started by a VAYU_HOOK after devfs (vayu27=1) with buttons=1 only, and only on the phone (/arm-io "vayu",
 *    vayu_display_hw_present()): on the 8796 line touchscreen=1 brought it as well, here nothing does but buttons=1;
 *  - every PMIC register is read through hakios_spmi_peek() (bsd/dev/vayu_spmi.c), one at a time: this file maps
 *    nothing and has no write path at all. The 8796 line's steps 1 and 2 (the arbiter mapped, the channels found)
 *    are that function's first call here; it reads through the first channel of a peripheral (the PM8150's power-on
 *    block: channel 1, not 249 as there -- observer reads go through any channel, as Linux spmi-pmic-arb.c reads the
 *    peripherals of other systems), so buttons_steps=N counts from 3 as there (3 identify, 4 inputs, 5 watch);
 *  - a press goes to vayu_touch_post(VAYU_BUTTON_DOWN/UP) (bsd/dev/vayu_input.c), and from there to SweetHID's
 *    button service (SweetHIDButtons, iokit/Kernel/arm/hid/SweetHID.cpp: consumer-page keyboard events, power 0x30,
 *    volume up 0xe9, volume down 0xea, the usages iOS's buttons have), which backboardd opens -- not into
 *    /dev/hakios-touch and a backboardd plugin;
 *  - a press of power does not light the backlight by itself (the 8796 line called hakios_display_power(true)):
 *    iOS asks the framebuffer for the display on and off (SweetFramebuffer's "asks for the display" line);
 *  - buttons_test=1: not on the phone (QEMU), one press and release of each key through the same path, in the hook
 *    (SweetHID registers its services before the hooks run; QEMU's init exits at once), for the HID side's lines
 *    ("SWEET HID: key 0x30 down (0 clients)").
 */
/*
 * The buttons of the POCO X3 Pro (vayu, SM8150) -- power, volume up, volume down -- as iOS's hardware buttons.
 * Only with boot-arg buttons=1: every address below belongs to this phone.
 *
 * None of the three is a pin of the SoC. They are inputs of the PM8150 (SPMI slave 0):
 *   power        KPDPWR_N of its power-on block ("PON", registers 0x0800)
 *   volume down  RESIN_N of the same block
 *   volume up    its GPIO6 (registers 0xc500), pulled up; the key pulls it low
 *
 * THIS DRIVER ONLY READS. Nothing is written to the PMIC, neither a register nor the configuration of the pin: the
 * PMICs make the phone's supplies, and a wrong write there can switch one off. The firmware reads the same keys
 * itself (volume down and volume up choose between fastboot and recovery) and has left both inputs as they are
 * needed; the driver checks that before it believes them, and where it finds something else it says so and leaves
 * that key alone.
 *
 * What a press is: the PON's "real time status" has a bit per key, set while the key is held (after the block's own
 * debouncing); the GPIO's has the level of the pin. A thread reads the two registers 60 times a second, and a key has
 * changed when two looks in a row say so. A key that reads as held before it has ever been seen released is not
 * believed (a pin that is not what it was taken for must not become a volume key held down for the whole session).
 * No interrupt is used (the 8796 line's file says at its end what one would take).
 *
 * The mapping: the phone has what the iPhone 11 has, whose user space runs here -- a side button and two volume
 * keys, no home button. Power is the side button (VAYU_BUTTON_DOWN finger 1, SweetHID's power).
 *
 * Boot-args (each with vayu27=1):
 *   buttons=1          the driver (default 0)
 *   buttons_steps=N    stop after step N: 3 ask each peripheral what it is (the first transfers), 4 read how the keys'
 *                      inputs are set up and what they say now, 5 watch them (the default)
 *   buttons_test=1     QEMU only (not the phone): synthetic presses into the same path, once
 *
 * Register layouts: Linux drivers/input/misc/pm8941-pwrkey.c, drivers/pinctrl/qcom/pinctrl-spmi-gpio.c, the vendor's
 * qpnp-power-on.c, and the phone's own device tree (pm8150.dtsi: qcom,power-on@800, gpio6 = peripheral 0xc5).
 */
/* (the kernel builds with warnings on and not as errors: these two are this file's errors, as vayu_input.c's) */
#pragma clang diagnostic error "-Wuninitialized"
#pragma clang diagnostic error "-Wsometimes-uninitialized"
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_input.h>
#include <sys/vayu_mdp.h>
#include <sys/vayu_spmi.h>

extern void IOSleep(unsigned int milliseconds);

/* ---- the two peripherals ------------------------------------------------------------------------- */

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral: the high byte of its register addresses */
	uint8_t         subtype;        /* as read in step 3 */
};

static struct peripheral pon = { .name = "the PM8150's power-on block", .id = 0x008 };            /* registers 0x0800 of slave 0 */
/*
 * GPIO6 is registers 0xc500, not 0xc000 (that is GPIO1): a PMIC GPIO is 0x100 of registers each from 0xc000
 * (vendor pinctrl-spmi-gpio.c:1173, pad->base = start + i * 0x100), and the PM8150's gpio6 interrupt is
 * peripheral 0xc5 (pm8150.dtsi:115,119).
 */
static struct peripheral pin = { .name = "GPIO6 of the PM8150", .id = 0x0c5 };                    /* registers 0xc500 of slave 0 */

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

/* the power-on block */
#define PON_TYPE                0x01
#define PON_SUBTYPE_HLOS        0x04            /* vayu's PM8150 is 0x04; redwood's PMK8350 is 0x09 */
#define PON_SUBTYPE_HLOS_END    0x09
/*
 * The keys' bits in the status (and interrupt) registers depend on the block's generation. The split
 * "generation 3" HLOS half (redwood's PMK8350, subtype 0x09): KPDPWR bit 7, RESIN bit 6. The PM8150's
 * PON_GEN2_PRIMARY (subtype 0x04, vayu; vendor qpnp-power-on.c:47-51) and the older ones: KPDPWR bit 0,
 * RESIN bit 1, CBLPWR bit 2 (qpnp-power-on.c:121-123, read at :1112 and :1162-1168). Vayu's status reads
 * 0x04 at rest with USB in = CBLPWR (daily5's log), consistent with that map.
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

/* How the reads have gone: said once a minute. */
static struct {
	uint64_t reads, failed, total_ns, longest_ns, last_ns;
} bus;

/* One register, timed: false if it could not be read. */
static bool
peek(const struct peripheral *p, uint8_t reg, uint8_t *value)
{
	uint64_t start = mach_absolute_time(), taken;
	bool ok = hakios_spmi_peek(p->id, reg, value);

	absolutetime_to_nanoseconds(mach_absolute_time() - start, &taken);
	bus.reads++;
	bus.total_ns += taken;
	bus.last_ns = taken;
	if (taken > bus.longest_ns) {
		bus.longest_ns = taken;
	}
	if (!ok) {
		bus.failed++;
	}
	return ok;
}

/* `count' registers from `reg' on, one read each: false at the first that fails. */
static bool
peek_some(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		if (!peek(p, (uint8_t)(reg + i), &bytes[i])) {
			return false;
		}
	}
	return true;
}

static struct button {
	const char *    name;
	uint32_t        record;         /* VAYU_BUTTON_DOWN/UP's finger: 1 lock, 2 volume up, 3 volume down */
	bool            usable;         /* its input is what it was taken for */
	bool            live;           /* it has been seen released */
	bool            last;           /* the look before this one */
	bool            down;           /* as reported */
	uint64_t        since;          /* when it went down */
	uint32_t        presses;
} power = { .name = "power", .record = 1 },
    volume_up = { .name = "volume up", .record = 2 },
    volume_down = { .name = "volume down", .record = 3 };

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

/* A key went down or up: the log, then iOS's HID (SweetHIDButtons). */
static void
button_report(struct button *b, bool pressed, uint64_t now)
{
	uint64_t held;
	char when[64];

	b->down = pressed;
	now_text(when, sizeof(when), now);
	if (pressed) {
		b->since = now;
		b->presses++;
		printf("VAYU BUTTONS: %s PRESSED at %s\n", b->name, when);
	} else {
		absolutetime_to_nanoseconds(now - b->since, &held);
		printf("VAYU BUTTONS: %s released at %s, after %llu ms\n", b->name, when, held / NSEC_PER_MSEC);
	}
	vayu_touch_post(pressed ? VAYU_BUTTON_DOWN : VAYU_BUTTON_UP, b->record, 0, 0, now);
}

static void
button_look(struct button *b, bool pressed)
{
	bool steady = pressed == b->last;

	b->last = pressed;
	if (!b->usable || !steady) {
		return;
	}
	if (!b->live) {
		if (!pressed) {
			b->live = true;
			printf("VAYU BUTTONS: %s is released now: believed from here on\n", b->name);
		}
		return;
	}
	if (pressed != b->down) {
		button_report(b, pressed, mach_absolute_time());
	}
}

/* One look at both peripherals. */
static void
buttons_poll(void)
{
	static unsigned said;
	uint8_t status;

	if (power.usable || volume_down.usable) {
		if (peek(&pon, REG_RT_STATUS, &status)) {
			button_look(&power, status & PON_KPDPWR);
			button_look(&volume_down, status & PON_RESIN);
		} else if (said < 8) {
			said++;
			printf("VAYU BUTTONS: reading %s: failed\n", pon.name);
		}
	}
	if (volume_up.usable) {
		if (peek(&pin, REG_RT_STATUS, &status)) {
			button_look(&volume_up, !(status & GPIO_LEVEL));
		} else if (said < 8) {
			said++;
			printf("VAYU BUTTONS: reading %s: failed\n", pin.name);
		}
	}
}

/* Step 3: is each peripheral what the registers above are those of? */
static bool
identify(struct peripheral *p, uint8_t type, uint8_t subtype_from, uint8_t subtype_to)
{
	uint8_t is[2];

	printf("VAYU BUTTONS: next: read the type of %s (slave %u, registers 0x%02x04 and 0x%02x05)\n", p->name, p->id >> 8,
	    p->id & 0xff, p->id & 0xff);
	if (!peek_some(p, REG_TYPE, is, 2)) {
		printf("VAYU BUTTONS: %s: not read (no channel of the arbiter is it, or the transfer failed)\n", p->name);
		return false;
	}
	printf("VAYU BUTTONS: %s says type %#x, subtype %#x (the read took %llu us)\n", p->name, is[0], is[1],
	    bus.last_ns / 1000);
	p->subtype = is[1];
	if (is[0] != type || is[1] < subtype_from || is[1] > subtype_to) {
		printf("VAYU BUTTONS: ... which is not what this driver knows (type %#x, subtype %#x to %#x): left alone\n", type,
		    subtype_from, subtype_to);
		return false;
	}
	return true;
}

/* Step 4 for the power-on block: nothing to check but what it says now; its interrupt setup goes to the log. */
static void
pon_inputs(void)
{
	uint8_t r[REG_INT_ENABLED - REG_RT_STATUS + 1], more[2];

	printf("VAYU BUTTONS: next: read the status and the interrupt setup of %s (registers 0x0810 to 0x0819)\n", pon.name);
	if (!peek_some(&pon, REG_RT_STATUS, r, sizeof(r)) || !peek_some(&pon, REG_INT_LATCHED, more, 2)) {
		printf("VAYU BUTTONS: %s: not read\n", pon.name);
		return;
	}
	printf("VAYU BUTTONS: power-on block: status %#x (power %s, volume down %s); interrupts: edge %#x, high %#x, low %#x, "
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
	uint8_t c[8], status = 0;
	unsigned mode, pull;

	printf("VAYU BUTTONS: next: read the setup and the level of %s (registers 0xc540 to 0xc547, 0xc510)\n", pin.name);
	if (!peek_some(&pin, GPIO_REG_MODE, c, sizeof(c)) || !peek(&pin, REG_RT_STATUS, &status)) {
		printf("VAYU BUTTONS: %s: not read\n", pin.name);
		return;
	}
	mode = c[0] & 3;
	pull = c[GPIO_REG_PULL - GPIO_REG_MODE] & 7;
	printf("VAYU BUTTONS: volume up's pin: mode %u (%s), supply %u, pull %u (%s), %s; registers 0x40.. = %02x %02x %02x %02x "
	    "%02x %02x %02x %02x; level %s\n", mode, mode == 0 ? "input" : mode == 1 ? "output" : mode == 2 ? "input and output" :
	    "analog", c[GPIO_REG_SUPPLY - GPIO_REG_MODE] & 7, pull, pull < 4 ? "up" : pull == 4 ? "down" : "none",
	    (c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80) ? "enabled" : "DISABLED", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
	    (status & GPIO_LEVEL) ? "high (released)" : "LOW (held)");
	if (mode != 0 || pull >= 4 || !(c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80)) {
		printf("VAYU BUTTONS: volume up's pin is not an enabled input with a pull-up. Making it one is a write to the PMIC, "
		    "which this driver does not do: volume up is left alone\n");
		return;
	}
	volume_up.usable = true;
	volume_up.last = !(status & GPIO_LEVEL);
}

static void
say_summary(void)
{
	printf("VAYU BUTTONS: so far %u presses of power, %u of volume up, %u of volume down; now%s%s%s%s; %llu reads of the "
	    "bus, %llu us each (the longest %llu), %llu failed\n", power.presses, volume_up.presses, volume_down.presses,
	    power.down ? " power" : "", volume_up.down ? " volume-up" : "", volume_down.down ? " volume-down" : "",
	    (power.down || volume_up.down || volume_down.down) ? " held" : " none held", bus.reads,
	    bus.reads ? bus.total_ns / bus.reads / 1000 : 0, bus.longest_ns / 1000, bus.failed);
}

static void
buttons_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t steps = (uint32_t)(uintptr_t)parameter;
	bool pon_known, pin_known;

	printf("VAYU BUTTONS: step 3: the first transfers on the SPMI bus (through vayu-spmi, read only)\n");
	pon_known = identify(&pon, PON_TYPE, PON_SUBTYPE_HLOS, PON_SUBTYPE_HLOS_END);
	if (pon_known && pon.subtype <= 0x05) {
		PON_KPDPWR = PON_GEN2_KPDPWR;
		PON_RESIN = PON_GEN2_RESIN;
	}
	if (pon_known) {
		printf("VAYU BUTTONS: power-on block subtype %#x: power is status bit %#x, volume down %#x\n", pon.subtype,
		    PON_KPDPWR, PON_RESIN);
	}
	pin_known = identify(&pin, GPIO_TYPE, GPIO_SUBTYPE_LV, GPIO_SUBTYPE_MV_VIN3);
	if (steps < 4) {
		goto out;
	}

	printf("VAYU BUTTONS: step 4: how the keys' inputs are set up\n");
	if (pon_known) {
		pon_inputs();
	}
	if (pin_known) {
		pin_input();
	}
	if (!power.usable && !volume_up.usable) {
		printf("VAYU BUTTONS: nothing that can be read: no buttons\n");
		goto out;
	}
	if (power.last || volume_down.last || volume_up.last) {
		printf("VAYU BUTTONS: a key reads as held before anything was watched:%s%s%s. It is not reported until it has "
		    "been seen released\n", power.last ? " power" : "", volume_up.last ? " volume-up" : "",
		    volume_down.last ? " volume-down" : "");
	}
	/* (a key that is released now is believed at once) */
	power.live = power.usable && !power.last;
	volume_down.live = volume_down.usable && !volume_down.last;
	volume_up.live = volume_up.usable && !volume_up.last;
	if (steps < 5) {
		goto out;
	}

	printf("VAYU BUTTONS: step 5: watching%s%s%s, every %u ms: power is the side button; presses go to SweetHID's "
	    "buttons (consumer page: power 0x30, volume up 0xe9, volume down 0xea)\n", power.usable ? " power" : "",
	    volume_up.usable ? " volume-up" : "", volume_down.usable ? " volume-down" : "", POLL_MS);
	for (unsigned tick = 1;; tick++) {
		buttons_poll();
		/* once early on as well: a short run is to say what the reads cost too */
		if (tick % MINUTE_TICKS == 0 || tick == 10 * 1000 / POLL_MS) {
			say_summary();
		}
		if (bus.failed >= 1000 && bus.failed * 2 > bus.reads) {
			printf("VAYU BUTTONS: more than half of %llu reads have failed: giving up\n", bus.reads);
			break;
		}
		delay_for_interval(POLL_MS, NSEC_PER_MSEC);
	}
out:
	if (steps < 5) {
		printf("VAYU BUTTONS: stopping here (buttons_steps=%u)\n", steps);
	}
}

/* buttons_test=1, not on the phone: each key pressed for 10 ms through button_report(), as a real press would be. */
static void
buttons_test(void)
{
	struct button *all[] = { &power, &volume_up, &volume_down };

	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		button_report(all[i], true, mach_absolute_time());
		IOSleep(10);
		button_report(all[i], false, mach_absolute_time());
	}
	printf("VAYU BUTTONS: test: %u presses of power, %u of volume up, %u of volume down posted\n", power.presses,
	    volume_up.presses, volume_down.presses);
}

static void
vayu_buttons_after_devfs(void)
{
	uint32_t steps = 5;
	thread_t thread;

	if (!vayu_arg("buttons")) {
		return;
	}
	if (!vayu_display_hw_present()) {
		printf("VAYU BUTTONS: not the phone (/arm-io is not \"vayu\"): no PMIC to read%s\n",
		    vayu_arg("buttons_test") ? "; buttons_test=1: synthetic presses" : "");
		if (vayu_arg("buttons_test")) {
			buttons_test();
		}
		return;
	}
	PE_parse_boot_argn("buttons_steps", &steps, sizeof(steps));
	if (steps < 3) {
		steps = 3;
	}
	if (kernel_thread_start(buttons_thread, (void *)(uintptr_t)steps, &thread) != KERN_SUCCESS) {
		printf("VAYU BUTTONS: the thread cannot be started\n");
		return;
	}
	thread_deallocate(thread);
}

VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, buttons, vayu_buttons_after_devfs);
