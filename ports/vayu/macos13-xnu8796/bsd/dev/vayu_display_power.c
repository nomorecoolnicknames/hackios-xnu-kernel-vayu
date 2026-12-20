/*
 * The screen off beyond its backlight (POCO X3 Pro, vayu, SM8150), bsd/dev/vayu_display_power.c.
 *
 * iOS locks and powers the display down the native way: backboardd asks the framebuffer for it
 * (MiniIOMobileFramebuffer, RequestPowerChange 0), and with vayu_wled=2 the PM8150L's WLED goes
 * off (vayu_wled.c). The power button brings it back: hakios.buttons.c lights the backlight
 * (hakios_display_power(true)) and hands iOS its Lock press, and iOS asks for the display again.
 * That much only darkens the panel. Behind it the display controller still scans the panel out of
 * memory 120 times a second (VIG0 -> LM0 -> DSC0 -> INTF1 -> DSI0, as vayu_mdp.c found UEFI's
 * video mode): 1080 x 2400 x 4 bytes x 120, about 1.2 GB/s of DRAM read for a picture nobody
 * sees; and the touch panel is still read touch_hz (240) times a second.
 *
 * Boot-args, each 0 by default (then nothing here does anything):
 *
 *   display_off_intf=1  while iOS has the display off, INTF1's timing engine is stopped: INTF1 is at
 *                       0x0ae6b800 (sm8150-sde.dtsi:17,89-92: mdp 0x0ae00000 + 0x6b800; vayu_vsync.c
 *                       reads its frame counter there), INTF_TIMING_ENGINE_EN at +0x000, 1 running,
 *                       0 stopped (mainline dpu_hw_intf.c: INTF_TIMING_ENGINE_EN 0x000,
 *                       dpu_hw_intf_enable_timing_engine()). No frame is fetched or sent then. It is
 *                       stopped only if it reads 1 (UEFI's state, as the boot left it) and only once
 *                       the backlight is off; it is started again before the backlight comes back,
 *                       which then waits two frames (17 ms at 120 Hz) so that the first light is a
 *                       whole picture. The frame counter (+0x0ac) is read before the stop and after
 *                       the start: the line says whether frames run again. Nothing else of the
 *                       display controller is written: CTL, LM, DSC and the DSI link stay as they are.
 *                       The start is tried INTF_START_TRIES times, two frames apart; the line says
 *                       which start counted.
 *                       HYPOTHESIS until a run shows the panel's picture back: a video-mode panel
 *                       without its stream for a while (NT36672C here) is expected to follow the
 *                       stream again from the next frame start; if it does not, the next boot (or
 *                       the command port's reboot) gives it UEFI's sequence again.
 *   touch_off_hz=N      while the display is off, the touch panel is looked at N times a second
 *                       (1..60) instead of touch_hz (vayu_nvt.c asks vayu_display_touch_hz()); from the
 *                       moment the display is lit again (the button lights it first), touch_hz again.
 *   wake_on_touch=1     a finger on the panel while the display is off lights it again the way a press
 *                       of power does (hakios.buttons.c): INTF1 started again, then the backlight lit
 *                       (hakios_display_power(true), vayu_wled=2). iOS's own wake follows from the
 *                       touch that is already on its way to it. 0: a finger changes nothing.
 *   wake_on_touch_hid=1 ... and iOS is told so: once the backlight is lit, a pulse of the side button
 *                       (HAKIOS_BUTTON_LOCK, pressed and let go WAKE_KEY_MS later, hakios_button_pulse()
 *                       of hakios.buttons.c) -- the record the power key itself sends, which is what
 *                       backboardd and the window server wake from. Only with wake_on_touch=1, and only
 *                       on the way out of sleep (a lit screen takes the early return above), never on a
 *                       screen the backlight refused to light. 0: the touch alone, as wake_on_touch did.
 *
 * Not here (yet): the panel's own sleep (DCS 28h display off, 10h sleep in, through DSI0's command
 * DMA engine, and 11h/29h with the panel's 120 ms on the way back -- the j20s node's ON and POST-OFF
 * command sets in recovery-live.dts:3065-3074 are the sequence), DSI ULPS, and the MDP's own clocks
 * and GDSC (dispcc): each is a step of its own after this one is seen to come back.
 *
 * Lines: "display-power: off: INTF1 stopped (frame N)", "display-power: on: INTF1 running again
 * (frames N -> M)" or "... INTF1 DOES NOT COUNT FRAMES after the start".
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/sysctl.h> /* F41_08_MAC13_DP_INCLUDES */
#include <sys/vayu_display_power.h>
#include <sys/vayu_mac_pocket_display.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IOSleep(unsigned int milliseconds);
extern void loader_log_putc(char c);
extern bool (*hakios_display_power)(bool on);    /* vayu_wled.c's (vayu_wled=2), for wake_on_touch */
extern void vayu_cpufreq_display(bool on);

static int tee_printf(const char *format, ...) __printflike(1, 2);

static int
tee_printf(const char *format, ...)
{
	char line[256];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {
		(printf)("%s", line);
	}
	return length;
}
#define printf(...) tee_printf(__VA_ARGS__)

#define INTF1_PHYS              0x0ae6b800UL    /* mdp 0x0ae00000 + 0x6b800 (sm8150-sde.dtsi:17,89-92) */
#define INTF_MAP_SIZE           0x1000UL
#define INTF_TIMING_ENGINE_EN   0x000           /* dpu_hw_intf.c */
#define INTF_FRAME_COUNT        0x0ac
#define INTF_FRAME_MS           9               /* one frame at 120 Hz is 8.33 ms */
#define INTF_START_TRIES        3
#define WAKE_KEY_MS             20u             /* the synthetic side-button press's length (a tap, not a hold) */

static LCK_GRP_DECLARE(display_power_group, "vayu-display-power");
static LCK_MTX_DECLARE(display_power_lock, &display_power_group);

static uint32_t intf_off, touch_off_hz, wake_on_touch, wake_on_touch_hid;
static bool configured;
static vm_offset_t intf;
static bool intf_stopped;                       /* by us: started again before the light comes back */
static volatile bool display_off;               /* iOS has the display off (and the button has not lit it) */

static void
configure(void)
{
	if (configured) {
		return;
	}
	configured = true;
	PE_parse_boot_argn("display_off_intf", &intf_off, sizeof(intf_off));
	PE_parse_boot_argn("touch_off_hz", &touch_off_hz, sizeof(touch_off_hz));
	PE_parse_boot_argn("wake_on_touch", &wake_on_touch, sizeof(wake_on_touch));
	PE_parse_boot_argn("wake_on_touch_hid", &wake_on_touch_hid, sizeof(wake_on_touch_hid));
	if (touch_off_hz > 60) {
		touch_off_hz = 60;
	}
	if (intf_off != 0) {
		intf = ml_io_map(INTF1_PHYS, INTF_MAP_SIZE);
	}
	if (intf_off != 0 || touch_off_hz != 0) {
		printf("display-power: while iOS has the display off:%s%s%s\n", intf_off != 0 ? " INTF1's timing engine stopped" : "",
		    intf_off != 0 && touch_off_hz != 0 ? ";" : "", touch_off_hz != 0 ? " the touch panel read touch_off_hz times a second" : "");
	}
	if (wake_on_touch != 0) {
		if (wake_on_touch_hid != 0) {
			printf("display-power: a finger on the panel starts INTF1 again, lights the backlight, and iOS is "
			    "given a %u ms press of the side button\n", WAKE_KEY_MS);
		} else {
			printf("display-power: a finger on the panel starts INTF1 again and lights the backlight\n");
		}
	}
}

static inline uint32_t
intf_read(uint32_t reg)
{
	return *(volatile uint32_t *)(intf + reg);
}

static inline void
intf_write(uint32_t reg, uint32_t value)
{
	*(volatile uint32_t *)(intf + reg) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * With the lock held: the timing engine back on if we stopped it; true if it was stopped. A start that
 * leaves the frame counter where it was is tried again (INTF_START_TRIES, two frames apart): a stalled
 * INTF is what a screen that does not come back looks like, and the engine is ours to start either way.
 */
static bool
intf_start(void)
{
	uint32_t before, after;
	int tries;

	if (!intf_stopped) {
		return false;
	}
	before = intf_read(INTF_FRAME_COUNT);
	for (tries = 1; tries <= INTF_START_TRIES; tries++) {
		intf_write(INTF_TIMING_ENGINE_EN, 1);
		intf_stopped = false;
		IOSleep(2 * INTF_FRAME_MS);
		after = intf_read(INTF_FRAME_COUNT);
		if (after != before) {
			printf("display-power: on: INTF1 running again (frames %u -> %u, start %d)\n", before, after, tries);
			return true;
		}
		printf("display-power: on: INTF1 does not count frames after start %d (frame %u, enable reads %#x)\n", tries, after,
		    intf_read(INTF_TIMING_ENGINE_EN));
	}
	printf("display-power: on: INTF1 DOES NOT COUNT FRAMES after %d starts (frame %u, enable reads %#x)\n", INTF_START_TRIES,
	    after, intf_read(INTF_TIMING_ENGINE_EN));
	return true;
}

/*
 * iOS's display power, from the framebuffer's RequestPowerChange, after the backlight has been
 * switched (MiniIOMobileFramebuffer.cpp).
 */
void
vayu_display_power_state(bool on)
{
	lck_mtx_lock(&display_power_lock);
	configure();
	if (on) {
		(void)intf_start();
		os_atomic_store(&display_off, false, release);
	} else {
		os_atomic_store(&display_off, true, release);
		if (intf_off != 0 && intf != 0 && !intf_stopped) {
			uint32_t enabled = intf_read(INTF_TIMING_ENGINE_EN), frame = intf_read(INTF_FRAME_COUNT);

			if (enabled & 1) {
				intf_write(INTF_TIMING_ENGINE_EN, 0);
				intf_stopped = true;
				printf("display-power: off: INTF1 stopped (frame %u)\n", frame);
			} else {
				printf("display-power: off: INTF1's timing engine reads %#x, not running: left alone\n", enabled);
			}
		}
	}
	lck_mtx_unlock(&display_power_lock);
	vayu_cpufreq_display(on);
}

/* Before the backlight is lit, by whoever lights it (vayu_wled_power(true): iOS, the power button). */
void
vayu_display_power_wake(void)
{
	if (!os_atomic_load(&display_off, acquire) && !intf_stopped) {
		return;                 /* (the usual case: a brightness change on a lit screen) */
	}
	lck_mtx_lock(&display_power_lock);
	configure();
	(void)intf_start();
	os_atomic_store(&display_off, false, release);
	lck_mtx_unlock(&display_power_lock);
	vayu_cpufreq_display(true);
	/* (woken) */
}

/*
 * vayu_nvt.c, on the first finger of a contact while the display is off (wake_on_touch=1): INTF1 back
 * first, then the backlight, in the order the power button uses (hakios.buttons.c lights the light and
 * lets iOS's own wake follow; the finger's samples are already on their way to it).
 */
void
vayu_display_touch_wake(void)
{
	bool (*backlight)(bool on);

	if (!os_atomic_load(&display_off, acquire) && !intf_stopped) {
		return;                 /* (a lit screen: every finger lands here) */
	}
	configure();
	if (wake_on_touch == 0) {
		return;
	}
	lck_mtx_lock(&display_power_lock);
	(void)intf_start();
	os_atomic_store(&display_off, false, release);
	lck_mtx_unlock(&display_power_lock);
	backlight = os_atomic_load(&hakios_display_power, acquire);
	if (backlight != NULL && !backlight(true)) {
		printf("display-power: touch: the backlight said no\n");
		return;                 /* (a screen that stays dark is not to be locked as well) */
	}
	if (os_atomic_load(&wake_on_touch_hid, relaxed) != 0) {
		/* (the finger is already on its way to iOS; this is the button record it wakes from as well) */
		hakios_button_pulse(HAKIOS_BUTTON_LOCK, WAKE_KEY_MS);
	}
}

/* vayu_nvt.c: how many looks a second the touch panel gets now; 0: its own rate. */
uint32_t
vayu_display_touch_hz(void)
{
	return os_atomic_load(&display_off, relaxed) ? touch_off_hz : 0;
}

/* The display as iOS left it, for the power line (hakios.battery.c). */
bool
vayu_display_is_off(void)
{
	return os_atomic_load(&display_off, relaxed);
}

/* F41_08_MAC13_DP_SYSCTL: opt-in read-only SM8150 DP Alt-Mode diagnostic (default 0; 0 MMIO reads on vayu) */
static int
sysctl_vayu_dp_altmode SYSCTL_HANDLER_ARGS
{
	uint32_t on = 0;
	vayu_dp_probe_cfg_t cfg;
	vayu_dp_probe_result_t res;

	(void)oidp;
	(void)arg1;
	(void)arg2;
	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	memset(&cfg, 0, sizeof(cfg));
	cfg.enabled = (PE_parse_boot_argn("vayu_dp_altmode", &on, sizeof(on)) && on == 1u);
	cfg.board_wired = 0u; /* POCO X3 Pro vayu Type-C is USB 2.0 HS only -> 0 MMIO reads */
	cfg.clk_off_bit = 1u;
	vayu_dp_probe_safe(&cfg, &res);
	return SYSCTL_OUT(req, res.diag, strlen(res.diag) + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, vayu_dp_altmode,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_vayu_dp_altmode, "A",
    "HakiOS vayu safe read-only SM8150 DP Alt-Mode probe (opt-in vayu_dp_altmode=1)");
