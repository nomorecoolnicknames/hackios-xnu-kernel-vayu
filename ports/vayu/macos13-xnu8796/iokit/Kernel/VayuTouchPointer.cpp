/*
 * VayuTouchPointer and VayuHIDButtons: the touch screen and the buttons of the POCO X3 Pro (vayu) as
 * HID services of macOS's own HID event system, for a macOS 13.4 user space on this kernel. With boot-arg
 * macos_hid=1, or with macos_app_compat=1, which is the whole of that user space's switch and cannot do
 * without a pointer and a keyboard (VayuHIDKeyboard, below); with neither argument no service of ours
 * exists and nothing below runs (vayu_hid_post() returns at once), so iOS boots are as before.
 *
 * macOS has no touch interface; a Mac takes a pointer. On a Mac the path is IOHIDDevice (report
 * descriptor) -> IOHIDEventDriver -> IOHIDEventService -> IOHIDEventServiceUserClient -> the event
 * system in hidd -> WindowServer. This kernel loads no kexts and has no IOHIDFamily, so the two
 * services here are IOHIDEventServices (iokit/Kernel/hid/, IOHIDFamily-1915.120.2's user client,
 * queue and IOHIDEvent) that build the events IOHIDEventDriver would have built:
 *
 *   VayuTouchPointer   Generic Desktop / Mouse. Its samples are the ones every touch driver posts to
 *                      bsd/dev/hakios.input.c (vayu_nvt.c on the phone, virtio_input in QEMU, usbctl's
 *                      "oem touch"). The gesture state machine is iokit/Kernel/VayuTouchGesture.h:
 *                      the pointer goes where a finger lands, a tap clicks, a drag drags, a finger
 *                      held still is a secondary click, two fingers scroll, a two-finger tap is a
 *                      secondary click. In the default absolute mode each report is what
 *                      IOHIDEventService::dispatchAbsolutePointerEvent makes of an absolute tablet
 *                      (a QEMU usb-tablet, macOS-uke's descriptor) in 1915.120.2: an absolute pointer
 *                      event, 16.16 fractions of the display, the button mask, no old-button state.
 *   VayuHIDKeyboard    Generic Desktop / Keyboard (Keyboard page usages 0x04-0xE7), only with macos_app_compat=1
 *                      (bsd/sys/vayu_appcompat.h): the port had no way to type into a macOS application at all --
 *                      a Mac's keyboard is an IOHIDDevice and this kernel loads no kexts, so the interface was a
 *                      pointer and two consumer keys. Its keystrokes come from /dev/hakios-touch,
 *                      HAKIOS_KEY_DOWN/HAKIOS_KEY_UP, `finger` carrying the usage (bsd/dev/hakios.input.c), the
 *                      same channel synthetic touches take; without the argument the service is not created and
 *                      vayu_hid_key() answers false for every record.
 *   VayuHIDButtons     Consumer / Consumer Control: power (the side button) is Consumer Power, the
 *                      key macOS takes as its power key; volume up/down are Consumer Volume
 *                      Increment/Decrement keyboard events. Home (no such button on vayu) is ignored.
 *                      With macos_pwr_btn=1 the side button is told apart by how long it is held: the
 *                      display's sleep or wake on a short press, Consumer Power on a hold.
 *
 * Boot-args (all read once, at start):
 *   macos_hid=1          the pointer and the buttons (and the keyboard); 0 / absent: none unless
 *                        macos_app_compat=1, which brings all three (bsd/sys/vayu_appcompat.h)
 *   macos_hid_buttons_publish=1 publish the consumer button service for matching (default: 0)
 *   macos_hid_rot=N      how the desktop is turned on the upright 1080x2400 panel, clockwise: 0, 90
 *                        (default: the desktop's top along the panel's right edge, 2400x1080), 180, 270.
 *                        Must match the display's rotation.
 *   macos_hid_rel=1      trackpad mode: relative movement, tap-to-click at the pointer, tap and touch
 *                        again to drag (the fallback the Scion kernel needed on macOS 26.5, where its
 *                        absolute events reached WindowServer but did not move the pointer)
 *   macos_hid_slop=PX    travel below which a finger is held still (40 panel pixels, ~2.5 mm)
 *   macos_hid_long_ms=MS a finger held still this long is a secondary click (500)
 *   macos_hid_scroll=PX  panel pixels per scroll line (24); negative reverses the direction
 *   macos_hid_scroll_px=1 (default 0: lines, one report per macos_hid_scroll pixels) the scroll is in
 *                        pixels: the reports carry kIOHIDEventOptionIsPixelUnits and one is given out per
 *                        panel pixel (macos_hid_scroll, when it is also given, is still the step in
 *                        pixels), so the content follows the fingers instead of moving a line at a time
 *                        -- what a Mac's own trackpad does. Off, every scroll report is the line count
 *                        it was before
 *   macos_hid_gestures=1 (default 0: every rule above, unchanged) the two-finger gestures taken from
 *                        the panel's own multi-finger samples (vayu_nvt.c posts every finger the chip
 *                        holds, each with its own id): a second finger is a scroll even when the first
 *                        has already begun to drag or has been held long enough to click (the drag is
 *                        let go where the finger is), either finger steers the scroll, and a
 *                        two-finger tap is judged from the second finger's landing
 *   macos_hid_drag_px=PX (with macos_hid_gestures=1; default 0: macos_hid_slop) the travel past which
 *                        a finger drags the pointer, so that a hand that shakes a little still taps
 *   macos_touch_ux=1     the phone as a comfortable pointer, one switch (default 0: every rule and every default
 *                        above, unchanged, and not one field below is set). It sets, unless the argument it comes from
 *                        is given as well: macos_hid_slop=12, macos_hid_long_ms=550 and macos_hid_drag_px=12 (a
 *                        finger that shakes a little taps, a finger held still for 550 ms without leaving a 12 px
 *                        circle is a secondary click), macos_hid_gestures=1, macos_hid_scroll_px=1 with
 *                        macos_hid_scroll=1 (the scroll is in pixels, so the content follows the fingers instead of
 *                        moving a line at a time), macos_hid_deadzone=6 (a move that stays within 6 panel pixels of
 *                        where the pointer was put is not reported: a finger pressing Safari's address field does
 *                        not drag it out), macos_hid_scroll_gain=1000 (permille of the scroll's travel) and
 *                        macos_hid_momentum=950 (the scroll keeps 95% of its speed a 16 ms step after the last
 *                        finger lifts, until it is under 40 px/s: VayuTouchGesture.h's coasting). The two volume
 *                        keys held together switch the mode between absolute and trackpad (below); their own
 *                        consumer keys are swallowed while they do.
 *   macos_hid_deadzone=PX (default 0: every sample of a drag is reported) absolute mode: the pointer is not moved
 *                        for a move that stays this close to the place it was last put at (0..200)
 *   macos_hid_scroll_gain=PERMILLE (default 0, or 1000: as it is) the scroll's travel, scaled: 2000 gives two
 *                        lines where the finger's own travel gives one, 500 half of it (0..8000)
 *   macos_hid_momentum=PERMILLE (default 0: the scroll stops with the finger) the fraction of the scroll's speed
 *                        kept a 16 ms step after the last finger leaves the glass (1..990)
 *   macos_hid_log=1      a line for every report, not only for clicks, drags and scrolls
 *   macos_hid_external=1 (a test, B-AQUA2) the pointer published as an external USB mouse: Built-In false,
 *                        Transport "USB" (default: built in, "Virtual")
 *   macos_hid_test=1     at start, a scripted tap, drag, long press, two-finger scroll, two-finger tap
 *                        and volume-up press through the same path, on script time rather than the
 *                        clock (QEMU's smoke run lasts under a second after start); ends with
 *                        "VayuTouchPointer: self-test PASS/FAIL". With macos_hid_gestures=1 the same
 *                        is done again for the two-finger rules ("gestures self-test"). Nothing has
 *                        the services open then, so it clicks nothing.
 *   macos_pwr_btn=1      the side button as macOS's power button, not a plain Consumer Power key: a short
 *                        press puts the display to sleep or wakes it (the framebuffer's own backlight switch)
 *                        and a press held for macos_pwr_btn_hold_ms is Consumer Power, which macOS's user
 *                        space reads as NX_POWER_KEY and answers with its power dialog (default: 0)
 *   macos_pwr_btn_hold_ms=MS how long the side button is held to be that key (default 800, 200 to 5000)
 *
 * Origin. The idea and the device's shape -- the panel as an absolute one-button pointer over the
 * whole screen, transport "Virtual", a non-Apple vendor id -- are those of macOS-uke's
 * touch/src/package/UkeTouchPointer.cpp (github.com/iOSNJBrepo/macOS-uke, commit 3d27d4f,
 * SPDX-License-Identifier: BSD-2-Clause-Patent; the repository has no LICENSE file and the file names
 * no copyright holder). No code of it is copied: it is an IOHIDDevice with a report descriptor on top
 * of the real IOHIDFamily, which does not exist here, and it has neither gestures nor buttons. The
 * Mac-mouse registry properties are from the Scion kernel's SweetHID.cpp (APSL 2.0), whose comment
 * says WindowServer did not move the pointer without HIDPointerResolution.
 *
 * macos_touch_mode, a sysctl (kern.macos_touch_mode: 0 absolute, 1 trackpad): the same switch as the volume chord,
 * for a host that can write it; it is applied to the gesture machine at the next sample, and refused (the value
 * written back) while a finger is down.
 *
 * Not proven: that hidd/WindowServer of 13.4 open these services (look for "VayuTouchPointer: open
 * by IOHIDEventServiceUserClient" and "... N clients" in the gesture lines), that the entitlement
 * check of the user client passes for them ("not entitled" otherwise), and the sign of the scroll.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h> /* F44_05_VTP_INC_TPLOG */
#include <sys/sysctl.h>

#include "hid/IOHIDEventService.h"
#include "hid/IOHIDEvent.h"
#include "hid/IOHIDKeys.h"
#include "hid/IOHIDUsageTables.h"
#include "VayuTouchGesture.h"
#include "vayu_mac_trackpad.h" /* N08_MAC13_TRACKPAD */
#include "vayu_mac13_input_disp_f44_logic.h" /* F44_05_VTP_LOGIC_AND_TPLOG */
#include "MiniDrivers.h"

extern "C" void loader_log_putc(char c);
static void tpLog(const char * format, ...) __printflike(1, 2);

static void
tpLog(const char * format, ...)
{
	char line[512];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char * c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	(IOLog)("%s", line);
}
#define IOLog(...) tpLog(__VA_ARGS__)

extern "C" uint64_t mach_absolute_time(void);
extern "C" void hakios_touch_panel_size(uint32_t *width, uint32_t *height);
extern "C" bool vayu_hid_key(uint32_t usage, bool down) __attribute__((weak)); /* N08_MAC13_TRACKPAD */

static bool
vayu_trackpad_kbd_ready(void)
{
	return vayu_hid_key != NULL;
}

static bool
vayu_trackpad_hid_key_cb(void *ctx, uint32_t usage, bool down)
{
	(void)ctx;
	return (vayu_hid_key != NULL) ? vayu_hid_key(usage, down) : false;
}
/* the panel's backlight and what it was last asked for (iokit/Kernel/MiniIOMobileFramebuffer.cpp) */
extern "C" bool hakios_display_ask(bool on);
extern "C" bool hakios_display_on;
extern "C" bool (*hakios_display_power)(bool on);

/* the record types of sys/hakios.input.h (not seen from iokit/) */
#define HAKIOS_TOUCH_DOWN       1
#define HAKIOS_TOUCH_MOVE       2
#define HAKIOS_TOUCH_UP         3
#define HAKIOS_BUTTON_DOWN      4
#define HAKIOS_BUTTON_UP        5
#define HAKIOS_BUTTON_LOCK      1
#define HAKIOS_BUTTON_VOLUME_UP 2
#define HAKIOS_BUTTON_VOLUME_DOWN 3

static bool gVayuHIDLog;
static bool gVayuScrollPx;      /* macos_hid_scroll_px=1: the scroll reports are pixels, not lines */
static bool gVayuHIDDig;        /* macos_hid_dig=1: the absolute reports as a pen digitizer's events (B-AQUA Q-M4) */
static bool gVayuHIDExternal;   /* macos_hid_external=1: published as an external USB mouse (B-AQUA2 Q-M4, a test) */
static bool gVayuPwrBtn;        /* macos_pwr_btn=1: the side button as macOS's power button, not a plain Consumer Power */
static uint64_t gVayuPwrHoldUs; /* how long it is held to be that key (macos_pwr_btn_hold_ms) */
static uint32_t gVayuReports[4], gVayuKeys;     /* reports by kind, key events: for macos_hid_test */
static bool gVayuTouchUx;       /* macos_touch_ux=1: the comfortable pointer (and the volume chord) */
static bool gVayuBtnChords;     /* F44_05_VTP_BTN_CHORDS_FLAG: macos_btn_chords=1 owned by hakios.buttons.c */
static int gVayuTouchMode;      /* macos_touch_mode / the chord: 0 absolute, 1 trackpad (the machine's, at its next sample) */
static int gVayuTouchModeSet;   /* what the machine has: 0 absolute, 1 trackpad */
static uint64_t gVayuVolUpAt, gVayuVolDownAt;   /* when each volume key went down (0: up) */
static bool gVayuChordDown;                     /* the two held together: their keys are not macOS's */
static uint64_t gVayuChordWindow;               /* how soon the second press has to come (400 ms) */

/* kern.macos_touch_mode: 0 absolute, 1 trackpad (macos_touch_ux=1 only; the pointer publishes what it took) */
SYSCTL_INT(_kern, OID_AUTO, macos_touch_mode, CTLFLAG_RW, &gVayuTouchMode, 0,
    "the touch screen's reading of the pointer: 0 absolute (a touch places it), 1 trackpad (a touch moves it); "
    "takes effect at the next sample, and is refused while a finger is down (macos_touch_ux=1)");

static uint64_t
abs_to_us(uint64_t abs)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / 1000;
}

class VayuTouchPointer : public IOHIDEventService {
	OSDeclareDefaultStructors(VayuTouchPointer);
public:
	bool configure(const struct vtg_config *config);
	void configureTrackpad(const struct vmt_config *cfg); /* N08_MAC13_TRACKPAD */
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, uint64_t stamp);
	void tickAt(uint64_t stamp);
	bool toggleMode(void);          /* macos_touch_ux=1: the volume chord and kern.macos_touch_mode */
protected:
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return gVayuHIDDig ? kHIDPage_Digitizer : kHIDPage_GenericDesktop; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return gVayuHIDDig ? kHIDUsage_Dig_Pen : kHIDUsage_GD_Mouse; }
	virtual OSString *getProduct() APPLE_KEXT_OVERRIDE { return OSString::withCString("vayu Touch Pointer"); }
	virtual UInt32 getVendorID() APPLE_KEXT_OVERRIDE { return 0x5555; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0x7a33; }
	virtual UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return 4166; }        /* the panel's 240 Hz */
private:
	static void timerFired(thread_call_param_t self, thread_call_param_t);
	void deliver(const struct vtg_out *out, int count, uint64_t stamp);
	void deliverTrackpad(const struct vmt_out *out, int count, uint64_t stamp); /* N08_MAC13_TRACKPAD */
	void rearm(void);
	void applyMode(void);           /* (with fLock held) the mode kern.macos_touch_mode asks for, if it can */

	IOLock *fLock;
	thread_call_t fTimer;
	struct vtg_state fGesture;
	struct vmt_state fTrackpad; /* N08_MAC13_TRACKPAD */
	uint64_t fTimerUs;              /* the deadline the timer is set for, 0 none */
	uint8_t fRelButtons;            /* trackpad mode: the buttons of the last relative report */
	uint8_t fAbsButtons;            /* the buttons of the last absolute report */
};
OSDefineMetaClassAndStructors(VayuTouchPointer, IOHIDEventService);

class VayuHIDButtons : public IOHIDEventService {
	OSDeclareDefaultStructors(VayuHIDButtons);
public:
	bool configure(void);
	void key(uint32_t button, bool down, uint64_t stamp);
	void cancelHold(void); /* F44_05_VTP_CANCEL_HOLD_DECL */
protected:
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Consumer; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Csmr_ConsumerControl; }
	virtual OSString *getProduct() APPLE_KEXT_OVERRIDE { return OSString::withCString("vayu Buttons"); }
	virtual UInt32 getVendorID() APPLE_KEXT_OVERRIDE { return 0x5555; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0x7a34; }
private:
	static void holdFired(thread_call_param_t self, thread_call_param_t);
	void press(bool down, uint64_t stamp);
	void held(void);
	void display(bool on);
	void powerKey(uint64_t stamp);

	IOLock *fLock;                  /* macos_pwr_btn=1: the press, its hold's deadline, the display's state */
	thread_call_t fHold;
	uint64_t fDownAt;               /* when the side button went down (for the log) */
	bool fDown, fLong;              /* held now; the hold's deadline has passed */
};
OSDefineMetaClassAndStructors(VayuHIDButtons, IOHIDEventService);

/*
 * macos_app_compat=1 only: a Mac keyboard's service. Generic Desktop / Keyboard, built in, transport "Virtual", with
 * the usage pairs a real keyboard publishes (Keyboard and Keypad), so that macOS's key mapping and its modifiers
 * find it through the same match IOHIDEventDriver would have made.
 */
class VayuHIDKeyboard : public IOHIDEventService {
	OSDeclareDefaultStructors(VayuHIDKeyboard);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void key(uint32_t usage, bool down);
protected:
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_KeyboardOrKeypad; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_GD_Keyboard; }
	virtual OSString *getProduct() APPLE_KEXT_OVERRIDE { return OSString::withCString("vayu Keyboard"); }
	virtual UInt32 getVendorID() APPLE_KEXT_OVERRIDE { return 0x5555; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0x7a35; }
};
OSDefineMetaClassAndStructors(VayuHIDKeyboard, IOHIDEventService);

static VayuTouchPointer *gVayuPointer;
static VayuHIDButtons *gVayuButtons;
static VayuHIDKeyboard *gVayuKeyboard;

bool
VayuTouchPointer::configure(const struct vtg_config *config)
{
	fLock = IOLockAlloc();
	fTimer = thread_call_allocate(&VayuTouchPointer::timerFired, this);
	if (fLock == NULL || fTimer == NULL) {
		return false;
	}
	vtg_init(&fGesture, config);
	vmt_init(&fTrackpad, NULL); /* N08_MAC13_TRACKPAD: default disabled */
	return true;
}

void
VayuTouchPointer::configureTrackpad(const struct vmt_config *cfg)
{
	/* F41_08_MAC13_TP_LOCK: serialize fTrackpad mutation under fLock */
	if (fLock != NULL) {
		IOLockLock(fLock);
	}
	vmt_init(&fTrackpad, cfg);
	if (cfg != NULL && cfg->enabled) { /* F44_05_VTP_CFG_TP_SAFE_FALLBACK */
		/* Keep relative fallback active so 4-finger tap never drops into broken absolute mode */
		fGesture.cfg.relative = vayu_f44_trackpad_fallback_relative(true, fGesture.cfg.relative);
	}
	if (fLock != NULL) {
		IOLockUnlock(fLock);
	}
}

bool
VayuTouchPointer::start(IOService *provider)
{
	if (!IOHIDEventService::start(provider)) {
		return false;
	}
	/*
	 * A Mac mouse's usage pairs (mouse and pointer), and what a Mac's USB mouse service publishes for
	 * the pointer and scroll filters: the acceleration step scales by the resolution, and with none the
	 * Scion kernel's pointer never moved (SweetHID.cpp, boot 154332).
	 */
	OSArray *pairs = OSArray::withCapacity(2);
	static const UInt32 usages[] = { kHIDUsage_GD_Mouse, kHIDUsage_GD_Pointer };
	for (unsigned i = 0; pairs != NULL && i < 2; i++) {
		OSDictionary *pair = OSDictionary::withCapacity(2);
		OSNumber *page = OSNumber::withNumber(kHIDPage_GenericDesktop, 32);
		OSNumber *usage = OSNumber::withNumber(usages[i], 32);
		if (pair != NULL && page != NULL && usage != NULL) {
			pair->setObject(kIOHIDDeviceUsagePageKey, page);
			pair->setObject(kIOHIDDeviceUsageKey, usage);
			pairs->setObject(pair);
		}
		OSSafeReleaseNULL(pair);
		OSSafeReleaseNULL(page);
		OSSafeReleaseNULL(usage);
	}
	if (pairs != NULL) {
		setProperty(kIOHIDDeviceUsagePairsKey, pairs);
		pairs->release();
	}
	setProperty("HIDPointerResolution", (unsigned long long)(400 << 16), 32);
	setProperty("HIDScrollResolution", (unsigned long long)(400 << 16), 32);
	setProperty("HIDPointerAccelerationType", "HIDMouseAcceleration");
	if (gVayuScrollPx) {
		/*
		 * macos_hid_scroll_px=1 (default 0): publish per-axis scroll resolution and disable
		 * mouse-wheel scroll acceleration so WindowServer's IOHIDPointerScrollFilter treats
		 * kIOHIDEventOptionIsPixelUnits scroll deltas as linear pixel steps.
		 */
		setProperty("HIDScrollResolutionX", (unsigned long long)(400 << 16), 32);
		setProperty("HIDScrollResolutionY", (unsigned long long)(400 << 16), 32);
		setProperty(kIOHIDScrollAccelerationSupportKey, kOSBooleanFalse);
		setProperty("HIDScrollAccelerationType", "HIDTrackpadScrollAcceleration");
		setProperty("HIDTrackpadScrollAcceleration", 0ULL, 32);
		setProperty("HIDMouseScrollAcceleration", 0ULL, 32);
		setProperty("HIDScrollAcceleration", 0ULL, 32);
		setProperty("VayuScrollPx", 1ULL, 32);
		setProperty("VayuScrollStepPx", (unsigned long long)fGesture.cfg.scroll_px, 32);
	} else {
		setProperty("HIDScrollAccelerationType", "HIDMouseScrollAcceleration");
	}
	setProperty("HIDPointerButtonCount", 2ULL, 32);
	setProperty("HIDPointerReportRate", 240ULL, 32);
	if (gVayuHIDExternal) {
		/* (B-AQUA2 Q-M4) WindowServer puts this built-in "Virtual" pointer's moves at 0,0 (QEMU q9-q11): the same
		 * service as a Mac's external USB mouse publishes itself, to see whether those two properties are why */
		setProperty(kIOHIDBuiltInKey, kOSBooleanFalse);
		setProperty(kIOHIDTransportKey, "USB");
	}
	setProperty("VayuRotation", (unsigned long long)fGesture.cfg.rotation, 32);
	/* F41_08_MAC13_TP_IOREG: publish accurate VayuMode before registerService() */
	setProperty("VayuMode", (vmt_is_trackpad_mode(&fTrackpad) || fGesture.cfg.relative) ? "trackpad" : "absolute");
	setProperty("VayuTrackpad", (unsigned long long)(fTrackpad.cfg.enabled ? 1 : 0), 32);
	setProperty("VayuGestures", (unsigned long long)(fGesture.cfg.gestures ? 1 : 0), 32);
	setProperty("VayuDragPx", (unsigned long long)fGesture.cfg.drag_px, 32);
	setProperty("VayuTouchUx", (unsigned long long)(gVayuTouchUx ? 1 : 0), 32);
	setProperty("VayuDeadzonePx", (unsigned long long)fGesture.cfg.deadzone_px, 32);
	setProperty("VayuScrollGain", (unsigned long long)fGesture.cfg.scroll_gain, 32);
	setProperty("VayuMomentum", (unsigned long long)fGesture.cfg.momentum, 32);
	registerService();
	return true;
}

/* Reports -> IOHIDEvents, with fLock held (so that a timer's and a sample's reports keep their order). */
void
VayuTouchPointer::deliver(const struct vtg_out *out, int count, uint64_t stamp)
{
	for (int i = 0; i < count; i++) {
		IOHIDEvent *event = NULL;
		const struct vtg_out *o = &out[i];

		switch (o->kind) {
		case VTG_ABS:
			/*
			 * the buttons of the report before too: the event's button children are the bits that changed
			 * (IOHIDEvent.cpp), a down once and an up once, as the Scion kernel's SweetHID.cpp passes them
			 */
			if (gVayuHIDDig) {
				/*
				 * (B-AQUA Q-M4, macos_hid_dig=1) a pen in range over the panel, its tip down while the button is:
				 * QEMU r49/r52 showed 13.4's window server taking an absolute pointer event's 16.16 fractions as
				 * a relative move (the pointer crept to 2,6), where a tablet's digitizer events are placed
				 */
				event = IOHIDEvent::digitizerEvent(stamp, 0, kIOHIDDigitizerTransducerTypeStylus, true, o->buttons, o->a, o->b, 0,
				    (o->buttons & 1) ? 0x10000 : 0);
				if (event != NULL) {
					event->setIntegerValue(kIOHIDEventFieldDigitizerRange, 1);
					event->setIntegerValue(kIOHIDEventFieldDigitizerTouch, (o->buttons & 1) ? 1 : 0);
				}
			} else {
				event = IOHIDEvent::absolutePointerEvent(stamp, o->a, o->b, 0, o->buttons, fAbsButtons);
			}
			if (event != NULL) {
				fAbsButtons = o->buttons;
			}
			break;
		case VTG_REL:
			event = IOHIDEvent::relativePointerEvent(stamp, o->a, o->b, 0, o->buttons, fRelButtons);
			if (event != NULL) {
				fRelButtons = o->buttons;
			}
			break;
		case VTG_SCROLL:
			/* x horizontal, y vertical, as dispatchScrollWheelEventWithFixed hands them on, and z 0;
			 * with macos_hid_scroll_px the two are panel pixels and say so in the options
			 * (kIOHIDEventOptionIsPixelUnits, iokit/Kernel/hid/IOHIDEventTypes.h:625) */
			event = IOHIDEvent::scrollEvent(stamp, o->a, o->b, 0,
			    gVayuScrollPx ? kIOHIDEventOptionIsPixelUnits : 0);
			break;
		}
		if (event == NULL) {
			continue;
		}
		gVayuReports[o->kind & 3]++;
		if (gVayuHIDLog) {
			IOLog("VayuTouchPointer: report %d buttons %u %d %d\n", o->kind, o->buttons, o->a, o->b);
		}
		dispatchEvent(event);
		event->release();
	}
}

/* N08_MAC13_TRACKPAD: Virtual Multi-Touch Trackpad reports -> IOHIDEvents (fLock held). */
void
VayuTouchPointer::deliverTrackpad(const struct vmt_out *out, int count, uint64_t stamp)
{
	for (int i = 0; i < count; i++) {
		const struct vmt_out *o = &out[i];
		IOHIDEvent *event = NULL;

		switch (o->kind) {
		case VMT_OUT_REL: /* F44_05_VTP_DELIVER_TP */
			event = IOHIDEvent::relativePointerEvent(stamp, o->a, o->b, 0, o->buttons, fRelButtons);
			if (event != NULL) {
				fRelButtons = o->buttons;
				gVayuReports[VTG_REL]++;
			}
			break;
		case VMT_OUT_SCROLL:
			event = IOHIDEvent::scrollEvent(stamp, o->a, o->b, 0,
			    gVayuScrollPx ? kIOHIDEventOptionIsPixelUnits : 0);
			if (event != NULL) {
				gVayuReports[VTG_SCROLL]++;
			}
			break;
		case VMT_OUT_ZOOM: {
			/* Wire VMT_OUT_ZOOM: Cmd+/Cmd- under pinch_key_mode=1, else native zoomEvent */
			bool batch_has_pinch_key = false;
			for (int j = 0; j < count; j++) {
				if (out[j].kind == VMT_OUT_KEY_COMBO && out[j].tag == VMT_TAG_PINCH) {
					batch_has_pinch_key = true;
					break;
				}
			}
			if (fTrackpad.cfg.pinch_key_mode) {
				uint16_t zmod = 0, zkey = 0;
				if (!batch_has_pinch_key &&
				    vayu_f44_zoom_to_key_combo(o->a, fTrackpad.cfg.pinch_thresh_px, &zmod, &zkey)) {
					if (vmt_dispatch_key_combo(gVayuKeyboard != NULL, vayu_trackpad_hid_key_cb, NULL, zmod, zkey)) {
						gVayuKeys += 2;
					}
				}
			} else {
				IOFixed zfix = (IOFixed)vayu_f44_zoom_q8_to_fixed16(o->b);
				if (zfix != 0) {
					event = IOHIDEvent::zoomEvent(stamp, 0, 0, zfix, 0);
				}
			}
			if (gVayuHIDLog) {
				IOLog("VayuTouchPointer: trackpad zoom delta=%d q8=%d pinch_keys=%u\n",
				    o->a, o->b, fTrackpad.cfg.pinch_key_mode ? 1u : 0u);
			}
			break;
		}
		case VMT_OUT_KEY_COMBO:
			if (vmt_dispatch_key_combo(gVayuKeyboard != NULL, vayu_trackpad_hid_key_cb, NULL,
			    o->mod_usage, o->key_usage)) {
				gVayuKeys += 2;
			}
			break;
		case VMT_OUT_MODE_TOGGLE:
			gVayuTouchMode = gVayuTouchModeSet = (o->a != 0) ? 1 : 0;
			if (o->a == 0) {
				struct vtg_config saved_cfg = fGesture.cfg;
				saved_cfg.relative = vayu_f44_trackpad_fallback_relative(fTrackpad.cfg.enabled, saved_cfg.relative);
				vtg_init(&fGesture, &saved_cfg);
			}
			setProperty("VayuMode", o->a ? "trackpad" : (fGesture.cfg.relative ? "trackpad-basic" : "absolute"));
			IOLog("VayuTouchPointer: 4-finger tap -> %s mode (clients=%u)\n",
			    o->a ? "trackpad" : (fGesture.cfg.relative ? "trackpad-basic" : "absolute"), clientCount());
			break;
		default:
			break;
		}
		if (event != NULL) {
			dispatchEvent(event);
			event->release();
		}
	}
}

/* With fLock held: the timer set for the next long press, or cancelled. */
void
VayuTouchPointer::rearm(void)
{
	uint64_t deadline_us = vmt_is_trackpad_mode(&fTrackpad) ? vmt_deadline(&fTrackpad) : vtg_deadline(&fGesture), deadline; /* N08_MAC13_TRACKPAD */

	if (deadline_us == fTimerUs) {
		return;                 /* as it is: not touched again for every sample of a touch */
	}
	fTimerUs = deadline_us;
	if (deadline_us == 0) {
		thread_call_cancel(fTimer);
		return;
	}
	nanoseconds_to_absolutetime(deadline_us * 1000, &deadline);
	thread_call_enter_delayed(fTimer, deadline);
}

void
VayuTouchPointer::post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, uint64_t stamp)
{
	static const char *const names[VTG_STATES] = { "idle", "touch", "drag", "move", "scroll", "coast", "spent" };
	struct vtg_out out[VTG_OUT_MAX];
	int before, count;
	bool scrolled;

	IOLockLock(fLock);
	applyMode(); /* F44_05_VTP_POST_APPLYMODE: apply kern.macos_touch_mode before trackpad dispatch */
	if (fTrackpad.cfg.enabled) { /* N08_MAC13_TRACKPAD */
		bool was_tp = vmt_is_trackpad_mode(&fTrackpad);
		struct vmt_out tp_out[VMT_OUT_MAX];
		int tp_n = vmt_touch(&fTrackpad, type, finger, x, y, abs_to_us(stamp), tp_out, VMT_OUT_MAX);
		if (tp_n > 0) {
			deliverTrackpad(tp_out, tp_n, stamp);
		}
		if (was_tp || vmt_is_trackpad_mode(&fTrackpad)) {
			rearm();
			IOLockUnlock(fLock);
			return;
		}
	}
	before = fGesture.state;
	scrolled = fGesture.scrolled;
	count = vtg_touch(&fGesture, type, finger, x, y, abs_to_us(stamp), out);
	deliver(out, count, stamp);
	rearm();
	/* a line for each step of a gesture, not for each sample */
	if (before == VTG_PENDING && fGesture.state == VTG_IDLE) {
		IOLog("VayuTouchPointer: tap = click (%u clients)\n", clientCount());
	} else if (before == VTG_SCROLLING && fGesture.state == VTG_IDLE && count != 0) {
		IOLog("VayuTouchPointer: two-finger tap = secondary click (%u clients)\n", clientCount());
	} else if (fGesture.state != before) {
		IOLog("VayuTouchPointer: %s -> %s, finger %u at %u,%u (%u clients)\n", names[before % VTG_STATES],
		    names[fGesture.state % VTG_STATES], finger, x, y, clientCount());
	} else if (fGesture.scrolled && !scrolled) {
		IOLog("VayuTouchPointer: scrolling (%u clients)\n", clientCount());
	}
	IOLockUnlock(fLock);
}

/* the passing of time up to stamp (mach_absolute_time): a long press that is due */
void
VayuTouchPointer::tickAt(uint64_t stamp)
{
	struct vtg_out out[VTG_OUT_MAX];
	int count;

	IOLockLock(fLock);
	fTimerUs = 0;                   /* fired: a deadline still due is set again below */
	applyMode();
	if (vmt_is_trackpad_mode(&fTrackpad)) { /* N08_MAC13_TRACKPAD */
		struct vmt_out tp_out[VMT_OUT_MAX];
		int tp_n = vmt_tick(&fTrackpad, abs_to_us(stamp), tp_out, VMT_OUT_MAX);
		if (tp_n > 0) {
			deliverTrackpad(tp_out, tp_n, stamp);
		}
		rearm();
		IOLockUnlock(fLock);
		return;
	}
	count = vtg_tick(&fGesture, abs_to_us(stamp), out);
	deliver(out, count, stamp);
	if (count != 0) {
		IOLog("VayuTouchPointer: long press = secondary click (%u clients)\n", clientCount());
	}
	rearm();
	IOLockUnlock(fLock);
}

void
VayuTouchPointer::timerFired(thread_call_param_t param, thread_call_param_t)
{
	((VayuTouchPointer *)param)->tickAt(mach_absolute_time());
}

/* With fLock held: the mode gVayuTouchMode asks for (kern.macos_touch_mode, the volume chord), if a mode change is due. */
void
VayuTouchPointer::applyMode(void)
{
	/* F44_05_VTP_APPLY_TOGGLE_MODE: keep fTrackpad.trackpad_mode & safe relative fallback in sync */
	bool want = gVayuTouchMode != 0;

	if (fTrackpad.cfg.enabled) {
		bool cur = vmt_is_trackpad_mode(&fTrackpad);
		if (!gVayuTouchUx) {
			gVayuTouchMode = cur ? 1 : 0;
			gVayuTouchModeSet = gVayuTouchMode;
			return;
		}
		if (cur == want) {
			gVayuTouchModeSet = want ? 1 : 0;
			return;
		}
		if (!vmt_set_mode(&fTrackpad, want)) {
			gVayuTouchMode = gVayuTouchModeSet;
			return;
		}
		if (!want) {
			(void)vtg_set_mode(&fGesture, vayu_f44_trackpad_fallback_relative(true, fGesture.cfg.relative));
		}
		gVayuTouchModeSet = want ? 1 : 0;
		setProperty("VayuMode", want ? "trackpad" : "trackpad-basic");
		IOLog("VayuTouchPointer: %s mode, applied at the next sample (fTrackpad synced)\n",
		    want ? "trackpad" : "trackpad-basic");
		return;
	}
	if (!gVayuTouchUx) {
		gVayuTouchMode = gVayuTouchModeSet;
		return;
	}
	if ((fGesture.cfg.relative ? 1 : 0) == (want ? 1 : 0)) {
		gVayuTouchModeSet = want;
		return;
	}
	if (!vtg_set_mode(&fGesture, want)) {
		gVayuTouchMode = gVayuTouchModeSet;
		return;
	}
	gVayuTouchModeSet = want;
	setProperty("VayuMode", want ? "trackpad" : "absolute");
	IOLog("VayuTouchPointer: %s mode, applied at the next sample (kern.macos_touch_mode or the volume chord)\n",
	    want ? "trackpad" : "absolute");
}

/* The chord's and the sysctl's switch, from outside a sample: false while a finger is down. */
bool
VayuTouchPointer::toggleMode(void)
{
	bool ok;

	if (!gVayuTouchUx || fLock == NULL) {
		return false;
	}
	IOLockLock(fLock);
	if (fTrackpad.cfg.enabled) {
		bool want = !vmt_is_trackpad_mode(&fTrackpad);
		ok = vmt_set_mode(&fTrackpad, want);
		if (ok) {
			if (!want) {
				(void)vtg_set_mode(&fGesture, vayu_f44_trackpad_fallback_relative(true, fGesture.cfg.relative));
			}
			gVayuTouchMode = want ? 1 : 0;
			gVayuTouchModeSet = gVayuTouchMode;
			setProperty("VayuMode", want ? "trackpad" : "trackpad-basic");
			IOLog("VayuTouchPointer: %s mode (fTrackpad synced)\n", want ? "trackpad" : "trackpad-basic");
		} else {
			IOLog("VayuTouchPointer: the mode is not switched while a finger is down\n");
		}
		IOLockUnlock(fLock);
		return ok;
	}
	ok = vtg_set_mode(&fGesture, !fGesture.cfg.relative);
	if (ok) {
		gVayuTouchMode = fGesture.cfg.relative ? 1 : 0;
		gVayuTouchModeSet = gVayuTouchMode;
		setProperty("VayuMode", fGesture.cfg.relative ? "trackpad" : "absolute");
		IOLog("VayuTouchPointer: %s mode (macos_touch_ux=1: the volume chord)\n",
		    fGesture.cfg.relative ? "trackpad" : "absolute");
	} else {
		IOLog("VayuTouchPointer: the mode is not switched while a finger is down\n");
	}
	IOLockUnlock(fLock);
	return ok;
}

/*
 * macos_pwr_btn=1: what the side button needs to tell a press from a hold, and nothing without it.
 */
bool
VayuHIDButtons::configure(void)
{
	fLock = NULL;
	fHold = NULL;
	if (!gVayuPwrBtn) {
		return true;
	}
	fLock = IOLockAlloc();
	fHold = thread_call_allocate(&VayuHIDButtons::holdFired, this);
	if (fLock == NULL || fHold == NULL) {
		gVayuPwrBtn = false;    /* (the side button stays the plain Consumer Power key) */
		IOLog("VayuHIDButtons: no %s for the side button's hold: macos_pwr_btn has no effect\n",
		    fLock == NULL ? "lock" : "timer");
	}
	fDown = fLong = false;
	fDownAt = 0;
	return true;
}

/*
 * Consumer Power twice, a tap a millisecond long: what a Mac's power button sends and what macOS's user space
 * reads as NX_POWER_KEY, the event its power button setting answers with the power dialog. Sent while the
 * button is still held, at the hold's deadline, as a Mac asks for it.
 */
void
VayuHIDButtons::powerKey(uint64_t stamp)
{
	uint64_t gap;
	IOHIDEvent *events[2];

	nanoseconds_to_absolutetime(NSEC_PER_MSEC, &gap);
	events[0] = IOHIDEvent::keyboardEvent(stamp, kHIDPage_Consumer, kHIDUsage_Csmr_Power, true);
	events[1] = IOHIDEvent::keyboardEvent(stamp + gap, kHIDPage_Consumer, kHIDUsage_Csmr_Power, false);

	for (unsigned i = 0; i < 2; i++) {
		if (events[i] == NULL) {
			continue;
		}
		gVayuKeys++;
		dispatchEvent(events[i]);
		events[i]->release();
	}
}

/* The display, through the switch the framebuffer's own power change uses, and with its state kept. */
void
VayuHIDButtons::display(bool on)
{
	bool done = hakios_display_ask(on);

	IOLog("VayuHIDButtons: power: display %s%s (%u clients)\n", on ? "on" : "off",
	    hakios_display_power == NULL ? " (no backlight driver)" : done ? "" : " (the backlight said no)", clientCount());
}

/*
 * The hold's deadline with the button still down: the power key, and the display awake to show the dialog.
 */
void
VayuHIDButtons::held(void)
{
	IOLockLock(fLock);
	if (!fDown || fLong) {
		IOLockUnlock(fLock);
		return;
	}
	fLong = true;
	IOLockUnlock(fLock);
	display(true);
	powerKey(mach_absolute_time());
	IOLog("VayuHIDButtons: power held %llu ms: the power key, the user space's dialog\n", gVayuPwrHoldUs / 1000);
}

void
VayuHIDButtons::holdFired(thread_call_param_t param, thread_call_param_t)
{
	((VayuHIDButtons *)param)->held();
}

/*
 * A press of the side button: let go of before the deadline it is the display's sleep or its wake (the state
 * the press itself does not change: bsd/dev/hakios.buttons.c only ever lights it), at it the held() above has
 * sent the power key already and there is nothing left to do.
 */
void
VayuHIDButtons::press(bool down, uint64_t stamp)
{
	uint64_t hold, held_ns;
	bool dialog, on;

	IOLockLock(fLock);
	if (down) {
		fDown = true;
		fLong = false;
		fDownAt = stamp;
		nanoseconds_to_absolutetime(gVayuPwrHoldUs * 1000, &hold);
		thread_call_enter_delayed(fHold, mach_absolute_time() + hold);
		IOLockUnlock(fLock);
		return;
	}
	dialog = fLong;
	on = !hakios_display_on;
	fDown = fLong = false;
	thread_call_cancel(fHold);
	absolutetime_to_nanoseconds(stamp - fDownAt, &held_ns);
	IOLockUnlock(fLock);
	if (dialog) {
		return;
	}
	IOLog("VayuHIDButtons: power released after %llu ms\n", held_ns / NSEC_PER_MSEC);
	if (hakios_display_power == NULL) {
		powerKey(stamp);        /* (no backlight of ours: the key is the whole of what a press can be) */
		return;
	}
	display(on);
}

/*
 * macos_touch_ux=1: the two volume keys held together switch the touch screen between absolute and trackpad
 * (VayuTouchGesture.h's vtg_set_mode), and their own consumer keys are swallowed while they do. The first press's
 * key has already gone to macOS when the second lands, so a chord also moves the volume one step; a second press
 * that comes later than gVayuChordWindow (400 ms) is what it was.
 */
static bool
vayuChord(uint32_t button, bool down, uint64_t stamp)
{
	uint64_t *at = button == HAKIOS_BUTTON_VOLUME_UP ? &gVayuVolUpAt : &gVayuVolDownAt;
	uint64_t *other = button == HAKIOS_BUTTON_VOLUME_UP ? &gVayuVolDownAt : &gVayuVolUpAt;

	if (!down) {
		*at = 0;
		if (gVayuChordDown && gVayuVolUpAt == 0 && gVayuVolDownAt == 0) {
			gVayuChordDown = false;
		}
		return gVayuChordDown;
	}
	if (gVayuChordDown) {
		*at = stamp;
		return true;
	}
	if (*other != 0 && stamp > *other && stamp - *other <= gVayuChordWindow) {
		*at = stamp;
		gVayuChordDown = true;
		if (gVayuPointer != NULL) {
			(void)gVayuPointer->toggleMode();
		} else {
			IOLog("VayuTouchPointer: the volume chord: there is no pointer to switch\n");
		}
		return true;
	}
	*at = stamp;
	return false;
}

/* F44_05_VTP_CANCEL_HOLD_IMPL: cancel power hold/sleep when Power+Vol chord fires in hakios.buttons.c */
void
VayuHIDButtons::cancelHold(void)
{
	if (fLock == NULL || fHold == NULL) {
		return;
	}
	IOLockLock(fLock);
	if (fDown) {
		fLong = true;
		thread_call_cancel(fHold);
	}
	IOLockUnlock(fLock);
}

extern "C" void
vayu_hid_cancel_power_hold(void)
{
	if (gVayuButtons != NULL) {
		gVayuButtons->cancelHold();
	}
}

void
VayuHIDButtons::key(uint32_t button, bool down, uint64_t stamp)
{
	UInt32 usage;

	if (gVayuTouchUx && !gVayuBtnChords && (button == HAKIOS_BUTTON_VOLUME_UP || button == HAKIOS_BUTTON_VOLUME_DOWN) &&
	    vayuChord(button, down, stamp)) {
		return;                 /* (the chord's own keys are not macOS's) */
	}
	if (gVayuPwrBtn && button == HAKIOS_BUTTON_LOCK) {
		press(down, stamp);
		return;
	}
	switch (button) {
	case HAKIOS_BUTTON_LOCK:        usage = kHIDUsage_Csmr_Power; break;
	case HAKIOS_BUTTON_VOLUME_UP:   usage = kHIDUsage_Csmr_VolumeIncrement; break;
	case HAKIOS_BUTTON_VOLUME_DOWN: usage = kHIDUsage_Csmr_VolumeDecrement; break;
	default:                        return;
	}
	IOHIDEvent *event = IOHIDEvent::keyboardEvent(stamp, kHIDPage_Consumer, usage, down);
	if (event != NULL) {
		gVayuKeys++;
		IOLog("VayuHIDButtons: consumer 0x%x %s (%u clients)\n", (unsigned)usage, down ? "down" : "up", clientCount());
		dispatchEvent(event);
		event->release();
	}
}

/* bsd/dev/hakios.input.c: every sample a touch or button driver posts (sys/hakios.input.h). */
extern "C" void
vayu_hid_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, uint64_t stamp)
{
	if (type == HAKIOS_BUTTON_DOWN || type == HAKIOS_BUTTON_UP) {
		if (gVayuButtons != NULL) {
			gVayuButtons->key(finger, type == HAKIOS_BUTTON_DOWN, stamp);
		}
	} else if (gVayuPointer != NULL && type >= HAKIOS_TOUCH_DOWN && type <= HAKIOS_TOUCH_UP) {
		gVayuPointer->post(type, finger, x, y, stamp);
	}
}

/*
 * macos_hid_test=1: one of each gesture, as a driver would post them (finger, type, x, y in 0..65535
 * of the upright panel, then the pause before the next step). Expected with the defaults: a click,
 * a drag, a long-press secondary click, two scroll reports, a two-finger-tap secondary click and a
 * volume-up press and release.
 */
struct vayuTestStep {
	uint16_t delay_ms;
	uint8_t type, finger;
	uint16_t x, y;
};

static const struct vayuTestStep gTestScript[] = {
	{ 0, HAKIOS_TOUCH_DOWN, 0, 32768, 32768 }, { 80, HAKIOS_TOUCH_UP, 0, 32768, 32768 },           /* tap */
	{ 400, HAKIOS_TOUCH_DOWN, 0, 20000, 20000 }, { 30, HAKIOS_TOUCH_MOVE, 0, 24000, 24000 },
	{ 30, HAKIOS_TOUCH_MOVE, 0, 28000, 28000 }, { 30, HAKIOS_TOUCH_UP, 0, 28000, 28000 },          /* drag */
	{ 400, HAKIOS_TOUCH_DOWN, 0, 40000, 40000 }, { 800, HAKIOS_TOUCH_UP, 0, 40000, 40000 },        /* long press */
	{ 400, HAKIOS_TOUCH_DOWN, 0, 30000, 30000 }, { 20, HAKIOS_TOUCH_DOWN, 1, 36000, 30000 },
	{ 30, HAKIOS_TOUCH_MOVE, 0, 34000, 30000 }, { 30, HAKIOS_TOUCH_MOVE, 0, 38000, 30000 },
	{ 30, HAKIOS_TOUCH_UP, 0, 38000, 30000 }, { 10, HAKIOS_TOUCH_UP, 1, 36000, 30000 },            /* scroll */
	{ 400, HAKIOS_TOUCH_DOWN, 0, 50000, 50000 }, { 20, HAKIOS_TOUCH_DOWN, 1, 52000, 50000 },
	{ 60, HAKIOS_TOUCH_UP, 0, 50000, 50000 }, { 10, HAKIOS_TOUCH_UP, 1, 52000, 50000 },            /* two-finger tap */
	{ 400, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_VOLUME_UP, 0, 0 }, { 100, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_VOLUME_UP, 0, 0 },
};
/*
 * macos_hid_gestures=1: what only those rules do, posted the same way. A drag that a second finger
 * turns into a scroll (the drag is let go where the finger is, and the second finger steers), then a
 * two-finger tap whose first finger drifted within the slop, which is a secondary click all the same.
 * Expected: 7 absolute reports (drag 3, let go 1, tap 3) and 1 scroll report.
 */
static const struct vayuTestStep gGesturesScript[] = {
	{ 0, HAKIOS_TOUCH_DOWN, 0, 30000, 30000 }, { 30, HAKIOS_TOUCH_MOVE, 0, 40000, 30000 },
	{ 20, HAKIOS_TOUCH_DOWN, 1, 45000, 30000 }, { 30, HAKIOS_TOUCH_MOVE, 1, 53000, 30000 },
	{ 10, HAKIOS_TOUCH_UP, 0, 40000, 30000 }, { 10, HAKIOS_TOUCH_UP, 1, 53000, 30000 },
	{ 400, HAKIOS_TOUCH_DOWN, 0, 50000, 50000 }, { 20, HAKIOS_TOUCH_MOVE, 0, 52000, 50000 },
	{ 20, HAKIOS_TOUCH_DOWN, 1, 56000, 50000 }, { 60, HAKIOS_TOUCH_UP, 0, 52000, 50000 },
	{ 10, HAKIOS_TOUCH_UP, 1, 56000, 50000 },
};

/* One script through the same path a driver's samples take, on script time. */
static void
runScript(const struct vayuTestStep *script, unsigned count)
{
	uint64_t stamp = mach_absolute_time(), step;

	for (unsigned i = 0; i < count; i++) {
		nanoseconds_to_absolutetime((uint64_t)script[i].delay_ms * NSEC_PER_MSEC, &step);
		stamp += step;
		gVayuPointer->tickAt(stamp);    /* a long press that fell due during the pause */
		vayu_hid_post(script[i].type, script[i].finger, script[i].x, script[i].y, stamp);
	}
}
/*
 * Expected with the default settings (absolute mode): 15 absolute reports (tap 3, drag 5, long press 3,
 * scroll 1, two-finger tap 3), 2 scroll reports, 2 key events.
 */
static void
selfTest(bool absolute, bool gestures, bool strict)
{
	uint32_t abs0, scroll0, rel0;
	bool pass;

	runScript(gTestScript, sizeof(gTestScript) / sizeof(gTestScript[0]));
	/* (the counts are the base machine's: macos_touch_ux's momentum and deadzone change them, and are said so) */
	pass = !strict || !absolute || (gVayuReports[VTG_ABS] == 15 && gVayuReports[VTG_SCROLL] == 2 && gVayuKeys == 2);
	IOLog("VayuTouchPointer: self-test %s: %u absolute, %u relative, %u scroll reports, %u keys%s\n",
	    pass ? "PASS" : "FAIL", gVayuReports[VTG_ABS], gVayuReports[VTG_REL], gVayuReports[VTG_SCROLL], gVayuKeys,
	    absolute ? " (want 15, 0, 2, 2)" : "");
	if (!gestures || !absolute) {
		return;
	}
	abs0 = gVayuReports[VTG_ABS];
	rel0 = gVayuReports[VTG_REL];
	scroll0 = gVayuReports[VTG_SCROLL];
	runScript(gGesturesScript, sizeof(gGesturesScript) / sizeof(gGesturesScript[0]));
	pass = !strict || (gVayuReports[VTG_ABS] - abs0 == 7 && gVayuReports[VTG_REL] == rel0 &&
	    gVayuReports[VTG_SCROLL] - scroll0 >= 1);
	IOLog("VayuTouchPointer: gestures self-test %s: %u absolute, %u scroll reports%s\n", pass ? "PASS" : "FAIL",
	    gVayuReports[VTG_ABS] - abs0, gVayuReports[VTG_SCROLL] - scroll0, " (want 7, 1)");
}

bool
VayuHIDKeyboard::start(IOService *provider)
{
	if (!IOHIDEventService::start(provider)) {
		return false;
	}
	OSArray *pairs = OSArray::withCapacity(2);
	static const UInt32 usages[] = { kHIDUsage_GD_Keyboard, kHIDUsage_GD_Keypad };
	for (unsigned i = 0; pairs != NULL && i < 2; i++) {
		OSDictionary *pair = OSDictionary::withCapacity(2);
		OSNumber *page = OSNumber::withNumber(kHIDPage_KeyboardOrKeypad, 32);
		OSNumber *usage = OSNumber::withNumber(usages[i], 32);
		if (pair != NULL && page != NULL && usage != NULL) {
			pair->setObject(kIOHIDDeviceUsagePageKey, page);
			pair->setObject(kIOHIDDeviceUsageKey, usage);
			pairs->setObject(pair);
		}
		OSSafeReleaseNULL(pair);
		OSSafeReleaseNULL(page);
		OSSafeReleaseNULL(usage);
	}
	if (pairs != NULL) {
		setProperty(kIOHIDDeviceUsagePairsKey, pairs);
		pairs->release();
	}
	setProperty(kIOHIDBuiltInKey, kOSBooleanTrue);
	setProperty(kIOHIDTransportKey, "Virtual");
	registerService();
	return true;
}

/*
 * One keystroke as IOHIDEventService's keyboard event: the usage page and usage the record carried and whether the
 * key went down. macOS's own key mapping (the layout, the modifiers, key repeat) happens above this, in the event
 * system the WindowServer reads, so nothing here translates a usage.
 */
void
VayuHIDKeyboard::key(uint32_t usage, bool down)
{
	IOHIDEvent *event = IOHIDEvent::keyboardEvent(mach_absolute_time(), kHIDPage_KeyboardOrKeypad, usage, down);

	if (event == NULL) {
		return;
	}
	if (gVayuHIDLog) {
		IOLog("VayuHIDKeyboard: usage 0x%x %s (%u clients)\n", usage, down ? "down" : "up", clientCount());
	}
	gVayuKeys++;
	dispatchEvent(event);
	event->release();
}

/* the C entry point of the keyboard (sys/hakios.input.h); false without macos_app_compat=1 and macos_hid=1 */
extern "C" bool
vayu_hid_key(uint32_t usage, bool down)
{
	if (gVayuKeyboard == NULL || usage == 0 || usage > 0xFF) {
		return false;
	}
	gVayuKeyboard->key(usage, down);
	return true;
}

/* under IOResources, as the real IOHIDFamily's resource-matched services are; false if it did not start */
static bool
attachAndStart(IOService *service, IOService *resources)
{
	if (!service->attach(resources)) {
		return false;
	}
	if (!service->start(resources)) {
		service->detach(resources);
		return false;
	}
	return true;            /* the reference is kept: the service lives as long as the kernel */
}

void
VayuTouchPointerStart(void)
{
	uint32_t publish = 0, app_compat = 0;
	uint32_t on = 0, rot = 90, rel = 0, slop = 40, long_ms = 500, log = 0, test = 0, gestures = 0;
	uint32_t drag_px = 0, deadzone = 0, gain = 0, momentum = 0, touch_ux = 0;
	int32_t scroll = 24;
	IOService *resources = IOService::getResourceService();
	struct vtg_config config = { 0 };
	VayuTouchPointer *pointer;
	VayuHIDButtons *buttons;
	VayuHIDKeyboard *keyboard;

	/*
	 * macos_app_compat=1 (sys/vayu_appcompat.h) is the one switch of a macOS 13.4 user space, and a pointer to click
	 * and a keyboard to type with are what such a session is unusable without: it brings these three services with
	 * it. With neither argument there is no HID service of ours, as before.
	 */
	PE_parse_boot_argn("macos_hid", &on, sizeof(on));
	PE_parse_boot_argn("macos_app_compat", &app_compat, sizeof(app_compat));
	if (on == 0 && app_compat == 0) {
		return;
	}
	PE_parse_boot_argn("macos_hid_buttons_publish", &publish, sizeof(publish));
	PE_parse_boot_argn("macos_hid_rot", &rot, sizeof(rot));
	PE_parse_boot_argn("macos_hid_rel", &rel, sizeof(rel));
	bool slop_given = PE_parse_boot_argn("macos_hid_slop", &slop, sizeof(slop));
	bool long_given = PE_parse_boot_argn("macos_hid_long_ms", &long_ms, sizeof(long_ms));
	bool scroll_given = PE_parse_boot_argn("macos_hid_scroll", &scroll, sizeof(scroll));
	bool gestures_given = PE_parse_boot_argn("macos_hid_gestures", &gestures, sizeof(gestures));
	bool drag_given = PE_parse_boot_argn("macos_hid_drag_px", &drag_px, sizeof(drag_px));
	bool scroll_px_given;
	PE_parse_boot_argn("macos_hid_deadzone", &deadzone, sizeof(deadzone));
	PE_parse_boot_argn("macos_hid_scroll_gain", &gain, sizeof(gain));
	PE_parse_boot_argn("macos_hid_momentum", &momentum, sizeof(momentum));
	PE_parse_boot_argn("macos_hid_log", &log, sizeof(log));
	PE_parse_boot_argn("macos_hid_test", &test, sizeof(test));
	{
		uint32_t dig = 0;

		PE_parse_boot_argn("macos_hid_dig", &dig, sizeof(dig));
		gVayuHIDDig = dig != 0;
		dig = 0;
		PE_parse_boot_argn("macos_hid_external", &dig, sizeof(dig));
		gVayuHIDExternal = dig != 0;
	}
	{
		uint32_t pwr = 0, pwr_hold = 800;

		PE_parse_boot_argn("macos_pwr_btn", &pwr, sizeof(pwr));
		gVayuPwrBtn = pwr != 0;
		PE_parse_boot_argn("macos_pwr_btn_hold_ms", &pwr_hold, sizeof(pwr_hold));
		if (pwr_hold < 200 || pwr_hold > 5000) {
			if (gVayuPwrBtn) {
				IOLog("VayuTouchPointer: macos_pwr_btn_hold_ms=%u is not 200..5000, using 800\n", pwr_hold);
			}
			pwr_hold = 800;
		}
		gVayuPwrHoldUs = (uint64_t)pwr_hold * NSEC_PER_MSEC;
	}
	if (rot != 0 && rot != 90 && rot != 180 && rot != 270) {
		IOLog("VayuTouchPointer: macos_hid_rot=%u is not 0/90/180/270, using 90\n", rot);
		rot = 90;
	}
	/* (scroll 0 would be a division by zero in the gesture machine; INT32_MIN has no positive) */
	if (slop == 0 || slop > 1000) {
		IOLog("VayuTouchPointer: macos_hid_slop=%u is not 1..1000, using 40\n", slop);
		slop = 40;
	}
	if (long_ms < 50 || long_ms > 10000) {
		IOLog("VayuTouchPointer: macos_hid_long_ms=%u is not 50..10000, using 500\n", long_ms);
		long_ms = 500;
	}
	if (scroll == 0 || scroll < -2400 || scroll > 2400) {
		IOLog("VayuTouchPointer: macos_hid_scroll=%d is not +-1..2400, using 24\n", scroll);
		scroll = 24;
		scroll_given = false;
	}
	{
		uint32_t px = 0;

		scroll_px_given = PE_parse_boot_argn("macos_hid_scroll_px", &px, sizeof(px));
		gVayuScrollPx = px != 0;
	}
	/*
	 * macos_touch_ux=1: the comfortable reading of this panel, and nothing when it is not given. Every value it sets
	 * is the default of the argument it comes from, so any of them can still be asked for on the same command line.
	 */
	PE_parse_boot_argn("macos_touch_ux", &touch_ux, sizeof(touch_ux));
	gVayuTouchUx = touch_ux != 0;
	{
		uint32_t btn_chords = 0; /* F44_05_VTP_PARSE_CHORDS */
		PE_parse_boot_argn("macos_btn_chords", &btn_chords, sizeof(btn_chords));
		gVayuBtnChords = btn_chords != 0;
	}
	if (gVayuTouchUx) {
		if (!slop_given) {
			slop = 12;              /* (~0.8 mm: a finger held still, not a finger that shakes) */
		}
		if (!long_given) {
			long_ms = 550;          /* the secondary click's hold */
		}
		if (!drag_given) {
			drag_px = 12;           /* a hand that shakes a little still taps */
		}
		if (!gestures_given) {
			gestures = 1;           /* two fingers scroll from any state */
		}
		if (!scroll_px_given) {
			gVayuScrollPx = true;   /* pixel-unit scroll: the content follows the fingers */
		}
		if (!scroll_given) {
			scroll = 1;             /* one panel pixel a report */
			scroll_given = true;
		}
		if (deadzone == 0) {
			deadzone = 6;           /* (a press on a small control does not drag the pointer off it) */
		}
		if (gain == 0) {
			gain = 1000;            /* the finger's own travel, 1:1 */
		}
		if (momentum == 0) {
			momentum = 950;         /* the scroll coasts for about a second after the fingers lift */
		}
		{
			uint64_t window;

			nanoseconds_to_absolutetime(400 * NSEC_PER_MSEC, &window);
			gVayuChordWindow = window;
		}
	}
	if (gVayuScrollPx && !scroll_given) {
		scroll = 1;             /* one report a panel pixel: the reports are pixels now */
	}
	if (gestures == 0 && drag_px != 0) {
		IOLog("VayuTouchPointer: macos_hid_drag_px=%u needs macos_hid_gestures=1, using the slop\n", drag_px);
		drag_px = 0;
	}
	if (drag_px > 1000) {
		IOLog("VayuTouchPointer: macos_hid_drag_px=%u is not 0..1000, using the slop\n", drag_px);
		drag_px = 0;
	}
	if (drag_px == 0) {
		drag_px = slop;                 /* unset: the drag threshold is the slop, as before */
	}
	if (deadzone > 200) {
		IOLog("VayuTouchPointer: macos_hid_deadzone=%u is not 0..200, using 0\n", deadzone);
		deadzone = 0;
	}
	if (gain > 8000) {
		IOLog("VayuTouchPointer: macos_hid_scroll_gain=%u is not 0..8000, using 1000\n", gain);
		gain = 1000;
	}
	if (momentum > 990) {
		IOLog("VayuTouchPointer: macos_hid_momentum=%u is not 0..990, using 0\n", momentum);
		momentum = 0;
	}
	gVayuHIDLog = log != 0 || test != 0;
	hakios_touch_panel_size(&config.panel_w, &config.panel_h);
	config.rotation = rot;
	config.relative = rel != 0;
	config.slop_px = (int32_t)slop;
	config.long_us = (uint64_t)long_ms * 1000;
	config.double_us = 300000;
	config.scroll_px = scroll;
	config.gestures = gestures != 0;
	config.drag_px = (int32_t)drag_px;
	config.deadzone_px = (int32_t)deadzone;
	config.scroll_gain = (int32_t)gain;
	config.momentum = (int32_t)momentum;
	gVayuTouchMode = gVayuTouchModeSet = config.relative ? 1 : 0;   /* (macos_hid_rel=1 is the machine's own) */

	if (resources == NULL) {
		return;
	}
	pointer = OSTypeAlloc(VayuTouchPointer);
	if (pointer != NULL && pointer->init() && pointer->configure(&config)) {
		/* F41_08_MAC13_TP_PRE_START: configure trackpad BEFORE attachAndStart()/registerService() */
		uint32_t tp_on = 0, tp_nat = 1, tp_pkeys = 0;
		if (PE_parse_boot_argn("vayu_mac_trackpad", &tp_on, sizeof(tp_on)) && tp_on != 0) {
			struct vmt_config tp_cfg;
			vmt_default_config(&tp_cfg);
			PE_parse_boot_argn("vayu_mac_trackpad_natural", &tp_nat, sizeof(tp_nat));
			PE_parse_boot_argn("vayu_mac_trackpad_pinch_keys", &tp_pkeys, sizeof(tp_pkeys));
			tp_cfg.enabled = true;
			tp_cfg.natural_scroll = (tp_nat != 0);
			tp_cfg.pinch_key_mode = (tp_pkeys != 0);
			tp_cfg.panel_w = config.panel_w;
			tp_cfg.panel_h = config.panel_h;
			tp_cfg.rotation = rot;
			tp_cfg.tap_slop_px = (int32_t)slop;
			tp_cfg.long_press_us = (uint64_t)long_ms * 1000ULL;
			pointer->configureTrackpad(&tp_cfg);
			gVayuTouchMode = gVayuTouchModeSet = 1; /* F44_05_VTP_START_SYNC */
			IOLog("VayuTouchPointer: virtual trackpad ON (natural=%u pinch_keys=%u rot=%u)\n",
			    tp_nat != 0, tp_pkeys != 0, rot);
		}
		if (attachAndStart(pointer, resources)) {
			gVayuPointer = pointer;
		} else {
			OSSafeReleaseNULL(pointer);
		}
	} else {
		OSSafeReleaseNULL(pointer);
	}
	buttons = OSTypeAlloc(VayuHIDButtons);
	if (buttons != NULL && buttons->init() && buttons->configure() && attachAndStart(buttons, resources)) {
		gVayuButtons = buttons;
		if (publish != 0) {
			buttons->registerService();
		}
	} else {
		OSSafeReleaseNULL(buttons);
	}
	/* macos_app_compat=1: the keyboard, beside the pointer and the buttons read above */
	if (app_compat != 0) {
		keyboard = OSTypeAlloc(VayuHIDKeyboard);
		if (keyboard != NULL && keyboard->init() && attachAndStart(keyboard, resources)) {
			gVayuKeyboard = keyboard;
		} else {
			OSSafeReleaseNULL(keyboard);
			IOLog("VayuHIDKeyboard: no service: the session cannot be typed into\n");
		}
	}
	IOLog("VayuTouchPointer: %s, %s mode, %ux%u panel turned %u, slop %d px, drag %d px, long press %u ms, "
	    "scroll %d %s, gestures %s; buttons %s, power %s, keyboard %s\n",
	    gVayuPointer != NULL ? "started" : "FAILED",
	    /* F46_11_VTP_BANNER_MODE: report virtual-trackpad accurately when vayu_mac_trackpad=1 */
	    vayu_f46_tp_banner_mode_str(gVayuPointer != NULL && gVayuTouchMode != 0 && !config.relative,
	        gVayuTouchMode != 0, config.relative), config.panel_w, config.panel_h, rot, config.slop_px,
	    config.drag_px, long_ms, scroll, gVayuScrollPx ? "px/report (pixels, not lines)" : "px/line",
	    config.gestures ? "on" : "off",
	    gVayuButtons != NULL ? "started" : "FAILED",
	    gVayuPwrBtn ? "the display on a press, the power key on a hold" : "as the Consumer Power key",
	    gVayuKeyboard != NULL ? "started" : (app_compat != 0 ? "FAILED" : "off"));
	if (gVayuTouchUx) {
		IOLog("VayuTouchPointer: macos_touch_ux=1: deadzone %d px, scroll gain %d/1000, momentum %d/1000 a 16 ms "
		    "step, the two volume keys together switch absolute/trackpad (kern.macos_touch_mode: 0 absolute, "
		    "1 trackpad)\n", config.deadzone_px, config.scroll_gain, config.momentum);
	}
	if (gVayuScrollPx) {
		IOLog("VayuTouchPointer: macos_hid_scroll_px=1: pixel-unit scroll active (step %d px, "
		    "kIOHIDEventOptionIsPixelUnits, HIDScrollResolutionX/Y 400 dpi, HIDSupportsScrollAcceleration=false)\n",
		    scroll);
	}

	if (test != 0 && gVayuPointer != NULL && gVayuButtons != NULL) {
		selfTest(!config.relative, config.gestures,
		    config.momentum == 0 && config.deadzone_px == 0 && (config.scroll_gain == 0 || config.scroll_gain == 1000));
	}
}
