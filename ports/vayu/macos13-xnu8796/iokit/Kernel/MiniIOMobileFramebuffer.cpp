/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of iOS 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <libkern/crc.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include <os/atomic_private.h>
extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniIOSurface.h"
#include "MiniDrivers.h"
#include "vayu_mac13_input_disp_f44_logic.h" /* F44_05_IOMFB_INC */

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
static void fbLogProperty(const char * who, const OSSymbol * key, OSObject * value);

extern "C" void loader_log_putc(char c);
/*
 * Every line of this driver also goes to the loader's log, which is the one a run's log keeps: IOLog
 * alone does not reach it. (The TEST5Q run -- 73 boots, 2823889 lines, artifacts/vayu/test5-20261027 --
 * has not one line of this driver in it, while the same boot's printf lines from bsd/dev/ are all
 * there: "vayu: ...", "vayu-vsync: ...". A frame that comes out blank cannot be seen in a log that
 * the driver of the panel does not write to.) The same way MiniAppleStockholm.cpp and vayu_vsync.c do it.
 */
static void fbLog(const char * format, ...) __printflike(1, 2);

static void
fbLog(const char * format, ...)
{
	char line[1024];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char * c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	(IOLog)("%s", line);                    /* (in parentheses: IOLog is this, below) */
}
#define IOLog(...)      fbLog(__VA_ARGS__)

/*
 * The panel's backlight, if a driver has one (vayu: vayu_wled.c sets it with vayu_wled=2): called with false when
 * iOS asks for the display to be powered down (RequestPowerChange, in[0] == 0) and true when it asks for it back.
 */
extern "C" { bool (*hakios_display_power)(bool on) = NULL; }
/* bsd/dev/vayu_cpufreq.c: iOS's display power, for cpufreq_screen_off=1 (nothing without it) */
extern "C" void vayu_cpufreq_display(bool on);
/*
 * The same switch with what was last asked for kept; the three asks of this file go through it. The side
 * button's short press (boot-arg macos_pwr_btn=1, iokit/Kernel/VayuTouchPointer.cpp) is the display's sleep or
 * its wake, and which of the two it is depends on the last ask -- this driver's power change, CoreBrightness's
 * brightness factor, or AppleARMBacklight. The button driver's own "a press always gives the backlight back"
 * (bsd/dev/hakios.buttons.c) asks the pointer directly and so is not kept: if it were, the press that is to
 * wake a dark display would be taken as the one that puts a lit one to sleep.
 */
extern "C" bool hakios_display_on = true;
static uint32_t gDisplayOnFlag = 1;
extern "C" bool
hakios_display_ask(bool on)
{
	hakios_display_on = on;
	os_atomic_store(&gDisplayOnFlag, on ? 1u : 0u, relaxed);
	return hakios_display_power != NULL && hakios_display_power(on);
}

/*
 * The panel's own frame timing, if a driver can read it (vayu: vayu_vsync.c with vayu_vsync=2, from
 * the display controller's line counter): the absolute time of the next frame start, and a frame's
 * length. Without them refreshes are a timer at fb_hz, which beats against the panel's real rate.
 *
 * Boot-arg fb_120=1: the display is the panel's 120 Hz one, and iOS is told so. The mode's SyncRate
 * (TimingElements, publishModes()) and the refresh timer are 120, a refresh is told to iOS every
 * panel frame (no adaptive divisor of 2), and a frame is put on the panel as rows copied (the middle
 * 1080x2400 of the picture, as fb_fit=1) rather than scaled: a scaled frame costs 5.5-7.9 ms of the
 * 8.33 ms a 120 Hz frame has.
 *
 * That is this driver's half, and it was already done when a tester said 120 Hz was not visible:
 * a test run had fb_hz=120 vayu_vsync=2 fb_vsync_div=1 fb_fit=1 fb_threads=6, and 48-59 frames a
 * second with 292 of 300 intervals between 10 and 18 ms -- a steady 60, while the copy cost 1.0 ms
 * and the GPU 0.7-7.7 ms. A test run had the panel's timing armed as well, and the same
 * 301-302 frames in 5005-5013 ms: every one of ~300 swaps a window came more than a 120 Hz period
 * after the one before. Nothing in this driver was the ceiling: the window server asked for 60
 * frames a second. CoreAnimation keeps a 16.7 ms floor (its "minimum frame duration") on every
 * display that is not a ProMotion one, and an iPhone X's identity is not; the port lifts it from
 * user space, from this same boot-arg: src/inject.c (backboardd) and src/inject_sb.c (SpringBoard)
 * answer CoreAnimation's CADisableMinimumFrameDuration[OnPhone] Info.plist key with true (the key
 * is read through CFBundleGetValueForInfoDictionaryKey, not getenv; see inject.c). What this driver
 * can do is tell the refreshes at the panel's rate and say in the log how many it told, so the next
 * run shows whether the compositor took them.
 */
extern "C" { uint64_t (*hakios_vsync_next)(uint64_t now) = NULL; uint64_t (*hakios_vsync_frame)(void) = NULL; uint32_t (*hakios_vsync_line)(void) = NULL; }
/* the panel's brightness, 1..1000 of its full scale, if a driver has one (vayu: vayu_wled.c, vayu_wled=2) */
extern "C" { bool (*hakios_display_brightness)(uint32_t permille) = NULL; }
extern "C" bool vayu_wled_set(uint32_t raw_level); /* F44_05_IOMFB_WLED_EXTERN */
extern "C" uint32_t vayu_wled_get(void);
/*
 * macos_display_fix=1 / macos_gpu_hw=1 / vayu_fps_fix2=1: the panel's own frame timing, measured and
 * armed on demand (bsd/dev/vayu_vsync.c). Synchronous and idempotent: it returns whether the timing is
 * armed now, which is what the two callers below log.
 */
extern "C" bool vayu_vsync_panel_arm(void);

/* IOConnectCallMethod selectors of the framebuffer user client (iOS 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/*
 * Boot-arg macos_abi=1 (bsd/kern/kern_exec.c): the display is macOS 13.4's (Ventura, 22F66) as well. Its
 * IOMobileFramebuffer.framework numbers the calls its own way -- the lab worked them out from the framework
 * (work/macos13-vayu step0/ws/iomfb-selectors-13.4.md): 3, 7, 8, 25, 28, 29, 57, 77, 82 are iOS 16.5's,
 * 4/5/6 the swap's are too (the table has RequestPowerChange at 2, yet the lab's phone run logged 12 as
 * the power-on, which is answered as for iOS) -- and these are asked for by its WindowServer/CoreDisplay
 * that iOS's never asks for. They, 29 and 57, and the 1128-byte swap are
 * answered with macos_abi=1 only (macosMethod below); without it every call is what it was.
 */
extern "C" uint32_t hakios_macos_abi;
enum {
	kFBMacMethodSetDebugFlags       = 15,
	kFBMacMethodSetDisplayDevice    = 22,
	kFBMacMethodEnableDisableVideoPowerSavings = 33,
	kFBMacMethodCopyLayerDisplayedSurface = 83,    /* in: layer; out: a send right for the surface shown */
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz (or fb_120) says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define FRAME_LATE_US           12000                   /* a frame this late did not come on a 120 or an 80 Hz beat */
#define FENCE_LONG_US           4000                    /* a wait for the GPU that a 120 Hz frame cannot spare */
#define COPY_LONG_US            3000                    /* ... and a copy that cannot */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_FENCE_MS           20                      /* the swap's own fence (a submission of anybody's before it) */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and iOS knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);
/* fb_ws_trace=1: every externalMethod call with its IOReturn, so the last thing the window server
 * asked for (and what it was told) is in the log even when the call itself is traced only once. */
static TUNABLE(uint32_t, gWSTrace, "fb_ws_trace", 0);
/* fb_test=1: every swap paints a checkerboard into the panel instead of the surfaces, so the
 * window server -> IOMobileFramebuffer -> panel path can be proven without any compositor. */
static TUNABLE(uint32_t, gFBTest, "fb_test", 0);
/* surf_test=1: paint the swap's own surfaces before they are copied, proving that the pixels the
 * window server hands to IOMobileFramebuffer are the ones that reach the panel. */
static TUNABLE(uint32_t, gSurfTest, "surf_test", 0);
/* swap_watch=1: publish the fact that a frame reached the panel as an IORegistry property
 * (hakiosSwapSeen), so a userland tracer can start only after the first real SwapEnd. */
static TUNABLE(uint32_t, gSwapWatch, "swap_watch", 0);
/*
 * macos_landscape=1 (with macos_abi=1): the display macOS is told about is the panel turned a quarter
 * turn, 2400 x 1080 -- the phone held with its top to the left -- and every frame is turned back onto
 * the 1080 x 2400 panel as it is copied (drawLayerTurned). macos_scale=N: that display N times smaller
 * each way (2: 1200 x 540), enlarged onto the panel: everything N times larger, so that a menu bar and
 * a Dock made for a desk are big enough for a finger on 6.67 inches. Nearest pixel, one thread: a
 * picture for bringing macOS up, not a fast one. Without macos_landscape the display is the
 * iPhone's 1125 x 2436 upright, as the lab's macOS runs had it.
 */
static TUNABLE(uint32_t, gMacLandscape, "macos_landscape", 0);
static TUNABLE(uint32_t, gMacScale, "macos_scale", 1);
/*
 * macos_panel_native=1 (with macos_abi=1; default 0: the display is as above): the display macOS is told about is the
 * panel as it is -- vayu's 1080 x 2400 upright, the boot framebuffer's size, whatever fbwidth/fbheight/fbscale say --
 * and a frame is the panel's own picture: no turn, no scale, no crop (rows copied, fb_threads; fb_zero_native=1 below:
 * not even that). Wins over macos_landscape=1. Landscape is then macOS's own display rotation, the angle System
 * Settings > Displays > Rotation keeps as the Rotation of the display's entry in /Library/Preferences/
 * com.apple.windowserver.displays.plist (DisplayAnyUserSets): SkyLight hands it to CoreAnimation as the display's
 * orientation ([CAWindowServerDisplay setOrientation:], 90 = kCAWindowServerOrientation_LandscapeLeft, 270 =
 * ..._LandscapeRight; 22F66 SkyLight 0x18532f744-0x18532f810), and CoreAnimation composites the desktop turned in its
 * own last pass and swaps a portrait surface of the display's size, as for no rotation. That is because this driver
 * says nothing of "SupportsRotation": CoreAnimation asks IOMobileFramebuffer for that property (QuartzCore
 * 0x187c8ec10) and only with it true would a layer go to the display with a turn left for it to do (0x187a8a5d4),
 * which the panel's display controller here cannot. The display's UUID there does not depend on its size: it is the
 * MD5 of uname's machine ("iPhone10,3": A59A8CA4-05D5-6284-2C77-73D44D2025BD, QuartzCore 0x187c84088, as there is no
 * "IOMFBUUID"). The HiDPI override (DisplayVendorID-610/DisplayProductID-756e6b6e) is not tied to a size either: its
 * 2x mode is 540 x 1200, 1200 x 540 turned. The touch pointer is told the turn by macos_hid_rot (0: upright).
 */
static TUNABLE(uint32_t, gMacPanelNative, "macos_panel_native", 0);
/*
 * macos_display_area=1 (with macos_abi=1; default 0: as before): selector 29, IOMobileFramebufferGetDisplayArea, answers
 * what its callers read -- two IEEE-754 float32, the display's physical width and height in inches -- instead of the
 * pixel counts as uint32. QuartzCore takes them as floats (0x187c8628c: fcvtl v0.2d, v0.2s) into CADisplay's
 * panelPhysicalSize, and SkyLight divides pixels by them for the DPI (0x185118e90): 1080 and 2400 read as floats are
 * 1.5e-42 and 3.4e-42 inches, the DPI saturates to INT_MAX, and ControlCenter's bucketizeDisplayModes never ends
 * (reports/cc-dpi). The size is the panel's 70 x 154 mm (its EDID's): 70 / 25.4 = 0x403060c2, 154 / 25.4 = 0x40c20408,
 * written as bits (no floating point in the kernel), swapped when this driver itself turns the display (fTurned);
 * with macos_panel_native=1 macOS turns it (Rotation 90) and the display stays the upright panel.
 */
static TUNABLE(uint32_t, gMacDisplayArea, "macos_display_area", 0);
/*
 * macos_display_fix=1 (with macos_abi=1; default 0: not one of the four things below is done): the display macOS is
 * told about is a display that says what it is, how big it is, at what rate it runs and when its refresh comes --
 * the four things ControlCenter's -[MPDisplay bucketizeDisplayModes] and WindowServer's clock were missing.
 *
 *  1. selector 29 (IOMobileFramebufferGetDisplayArea) answers the panel's physical size as two float32 inches, exactly
 *     as macos_display_area=1 above: the proven fix of reports/cc-dpi -- 70 and 154 mm of the panel, written as bits.
 *  2. selector 28 (IOMobileFramebufferGetDotPitch) answers the panel's own dots per inch (392 for its 1080 pixels over
 *     70 mm) instead of the iPhone X's 458 scaled by the picture's width.
 *  3. the display's attributes carry its physical size, MaxHorizontalImageSize/MaxVerticalImageSize in centimetres as
 *     CoreDisplay reads them (22F66 QuartzCore 0x187c83f44: centimetres over 2.54, pixels over that), and the timing
 *     the driver tells macOS has the panel's vertical total (2465 lines, bsd/dev/vayu_vsync.c:24-32): a mode with
 *     Total == Active has no blanking at all, so its vblank is zero, not 8.33 ms.
 *  4. the framebuffer's refresh is the panel's own frame (vayu_vsync_arm, bsd/dev/vayu_vsync.c): WindowServer never
 *     asks this driver for iOS's refresh notification (kFBMethodNotifications, selector 72; reports: 119 windows of
 *     aq64, "nobody is listening"), so what the driver can do for a macOS compositor is to make every clock it does
 *     answer -- GetCurrentAbsoluteTime, a swap's pacing, the page flip's flush -- run on the panel's frame counter
 *     instead of a timer that beats against it (MAC-NEXT sample 6).
 *
 * The panel's 70 x 154 mm are the phone's own: vayu's dtbo, qcom,mdss-pan-physical-width/height-dimension of panels
 * j20s 36 02 0a and 42 02 0b (the same numbers the EDID of macos_display_edid=1 in the b-mac-kernel branch carries).
 *
 * macos_display_fix=2: and the display below the framebuffer with its EDID (publishDisplay), as macos_display_edid=1
 * does in the other branch -- an IODisplay that conforms to the class CoreDisplay looks for, with IODisplayEDID,
 * DisplayVendorID 0x2173 and DisplayProductID 0x7679. It is the second step because it changes which display macOS
 * thinks it has: the Data volume's HiDPI override and com.apple.windowserver.displays.plist's Rotation are filed under
 * that pair, so a run with it starts as a display macOS has never seen (the A/B of the draft macos_display_product in
 * reports/queue-handoff/controlcenter-neon.md was never passed). The proof of 1 is one run of reports/cc-dpi's
 * qm-modes with macos_display_fix=1.
 */
static TUNABLE(uint32_t, gMacDisplayFix, "macos_display_fix", 0);
static TUNABLE(uint32_t, gMacHiDPI, "macos_hidpi", 0);            /* F44_05_IOMFB_TUNABLES: 2x HiDPI mode (default 0) */
static TUNABLE(uint32_t, gMacWledSlider, "macos_wled_slider", 0); /* IODisplayParameters -> vayu_wled_set (default 0) */
/*
 * Boot-arg macos_gpu_hw=1 (with macos_abi=1; default 0: none of this is done): the GPU draws with the phone's own
 * Adreno 640 through its interrupt and a restart of a core that stopped answering (bsd/dev/vayu_adreno.c,
 * iokit/Kernel/hakios.gpu.cpp), and this driver's half of a present at the panel's own rate follows from it:
 *
 *  1. the panel's frame counter is armed, so the beat below is the panel's real frame start and not the fb_hz
 *     timer, which beats against a 120 Hz panel (vayu_vsync_arm, bsd/dev/vayu_vsync.c; idempotent, so it is safe
 *     beside macos_display_fix=1, which arms it too);
 *  2. a frame whose GPU fence this driver had to wait for is put on the panel at the next frame start, whatever
 *     fb_beat says: with the core's interrupt the wait ends within microseconds of the fence word landing, and a
 *     copy that starts anywhere but at a frame start is cut in two by the scan-out -- the tearing. It costs up to
 *     one refresh (8.33 ms) and never a frame: the picture is whole.
 *
 * The rate the display is said to run at stays fb_120's (120 Hz, the default in this tree) or macos_display_120hz=1;
 * this boot-arg does not publish a mode.
 */
static TUNABLE(uint32_t, gMacGpuHw, "macos_gpu_hw", 0);
#define kVayuDisplayVendor      0x2173          /* EDID maker "HKS" (HakiOS: no maker's code borrowed) */
#define kVayuDisplayProduct     0x7679
#define kVayuPanelWidthMM       70              /* dtbo: qcom,mdss-pan-physical-width-dimension */
#define kVayuPanelHeightMM      154             /* dtbo: qcom,mdss-pan-physical-height-dimension */
#define kVayuPanelVTotal        2465            /* 2400 + 2 + 30 + 33: dsi-panel-j20s-42-02-0b-lcd-dsc-vid.dtsi:65-75 */

/* (macos_display_fix) the two inches selector 29 answers, as bits: no floating point in the kernel. */
#define kVayuPanelWidthIn       0x403060c2U     /* 70 / 25.4 = 2.7559055 */
#define kVayuPanelHeightIn      0x40c20408U     /* 154 / 25.4 = 6.0629921 */

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("xl recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had iOS killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_rf=1 (default 0: nothing is published and every dictionary below is exactly as it was):
 * the timing dictionary is marked IsPreferred and an IOMFBDisplayRefresh dictionary is published
 * beside it -- the display's refresh interval as a 32.32 reciprocal (inv32 = 2^32 / Hz) and in
 * mach-absolute ticks, with a zero refresh step. That is the shape ControlCenter's
 * -[MPDisplay bucketizeDisplayModes] and CoreDisplay's nominal-refresh read want; iOS 16.5's
 * IOMobileFramebuffer.framework never asks for it, macOS 13.4's CoreDisplay does.
 */
static TUNABLE(uint32_t, gFbRefreshProps, "fb_rf", 0);
/*
 * Boot-arg fb_dup=1: is the window server really giving a new picture every refresh? A fingerprint of
 * every frame's surface (every 32nd row, every 16th pixel: 5 400 reads, no copy slowed) is compared
 * with the one before; the window says how many frames were the same picture again. 120 refreshes a
 * second of 60 different pictures looks exactly like 60 Hz to the eye, and nothing in the frame count
 * says so -- this does.
 */
static TUNABLE(uint32_t, gDup, "fb_dup", 0);
/*
 * Boot-arg fb_swap_stats=N (default 0): what the bottom layer of a swap holds, swaps 1 to N and every 64th after
 * them -- does the window server hand the panel pixels at all? A grid of every 8th pixel of every 8th row: how
 * many are 0x00000000, how many are transparent (alpha 0), how many opaque, the mean of B, G, R, five pixels
 * (the corners' insides and the middle) and a CRC-32 of the grid. First as the copy to the panel reads it
 * ("copy"), then once more after MiniIOSurfaceToCpu (clean and invalidate: "mem"), which tells a frame the GPU
 * did not draw from one this processor's cache hid. A screenshot of nothing but (0,0,0,0) (phone run aq5,
 * 2026-11-20) could be either, or the screenshot's own path.
 */
static TUNABLE(uint32_t, gSwapStats, "fb_swap_stats", 0);

static void
swapStats(const char * what, uint32_t swapId, uint32_t sid, const uint32_t * pixels, uint32_t width, uint32_t height,
    uint32_t stride)
{
	uint32_t zero = 0, clear = 0, opaque = 0, n = 0, crc = 0, lit = 0, maxb = 0, maxg = 0, maxr = 0;
	uint32_t x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0, seen = 0, seenAt[3] = { 0 }, seenPixel[3] = { 0 };
	uint64_t b = 0, g = 0, r = 0;
	uint32_t at[5];

	for (uint32_t y = 4; y < height; y += 8) {
		const uint32_t * row = pixels + (size_t) y * stride;
		uint32_t line[160];
		uint32_t k = 0;

		for (uint32_t x = 4; x < width; x += 8) {
			uint32_t p = row[x];

			zero += p == 0;
			clear += (p >> 24) == 0;
			opaque += (p >> 24) == 0xff;
			b += p & 0xff;
			g += (p >> 8) & 0xff;
			r += (p >> 16) & 0xff;
			/* (aq8) anything not black: how much, where, how bright, and the first three different such pixels */
			if ((p & 0x00ffffff) != 0) {
				lit++;
				x0 = x < x0 ? x : x0;
				y0 = y < y0 ? y : y0;
				x1 = x > x1 ? x : x1;
				y1 = y > y1 ? y : y1;
				maxb = (p & 0xff) > maxb ? (p & 0xff) : maxb;
				maxg = ((p >> 8) & 0xff) > maxg ? ((p >> 8) & 0xff) : maxg;
				maxr = ((p >> 16) & 0xff) > maxr ? ((p >> 16) & 0xff) : maxr;
				if (seen < 3 && (seen == 0 || seenPixel[seen - 1] != p)) {
					seenPixel[seen] = p;
					seenAt[seen] = y << 16 | x;
					seen++;
				}
			}
			n++;
			line[k++] = p;
			if (k == 160) {
				crc = crc32(crc, line, sizeof(line));
				k = 0;
			}
		}
		if (k != 0) {
			crc = crc32(crc, line, k * sizeof(uint32_t));
		}
	}
	at[0] = pixels[(size_t) (height / 8) * stride + width / 8];
	at[1] = pixels[(size_t) (height / 8) * stride + width * 7 / 8];
	at[2] = pixels[(size_t) (height / 2) * stride + width / 2];
	at[3] = pixels[(size_t) (height * 7 / 8) * stride + width / 8];
	at[4] = pixels[(size_t) (height * 7 / 8) * stride + width * 7 / 8];
	if (n == 0) {
		return;
	}
	if (lit != 0) {
		IOLog("MiniIOMobileFramebuffer: fb_swap_stats: swap %u surface %u %s: %u of %u sampled not black, in x %u..%u y %u..%u, "
		    "brightest B %u G %u R %u; e.g. %08x at %u,%u %08x at %u,%u %08x at %u,%u\n", swapId, sid, what, lit, n, x0, x1, y0, y1,
		    maxb, maxg, maxr, seenPixel[0], seenAt[0] & 0xffff, seenAt[0] >> 16, seenPixel[1], seenAt[1] & 0xffff, seenAt[1] >> 16,
		    seenPixel[2], seenAt[2] & 0xffff, seenAt[2] >> 16);
	}
	IOLog("MiniIOMobileFramebuffer: fb_swap_stats: swap %u surface %u %s: %u of %u sampled 0x00000000, %u alpha 0, %u opaque; "
	    "mean B %llu G %llu R %llu; pixels %08x %08x %08x %08x %08x; crc %08x\n", swapId, sid, what, zero, n, clear, opaque,
	    b / n, g / n, r / n, at[0], at[1], at[2], at[3], at[4], crc);
}
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 1);
/*
 * Boot-arg fb_fit=1: the picture is not scaled to the panel but put on it pixel for pixel, its middle
 * 1080 x 2400 of 1125 x 2436 (22 columns cut on the left, 23 on the right, 18 rows top and bottom). A
 * frame is then rows copied, not every pixel worked out from four (5.5-7.9 ms a frame scaled, run 194827:
 * too slow for 120 a second). Touches are mapped to match (hakios_display_crop, hakios.input.c).
 */
static TUNABLE(uint32_t, gFit, "fb_fit", 0);
/*
 * Boot-arg fb_crop=1 (default 0: unchanged): a picture larger than the panel by no more than 64
 * pixels each way is put on the panel pixel for pixel from its middle -- iOS's 1125x2436 surface on
 * the 1080x2400 panel, 22 columns and 18 rows cropped -- instead of being scaled. drawRows() then
 * takes its "unscaled" path: rows memcpy'd, not a blend and a column lookup for every pixel. This
 * is fb_fit's crop without changing the size the display reports (fb_fit needs fbwidth/fbheight for
 * that); touch stays 1:1 with the panel, as the shown picture is.
 *
 * S8: on by default. iOS's 1125x2436 surface scaled down to 1080x2400 is the 5.5-7.9 ms a frame path
 * measured in run 194827 -- too slow for 120; the crop is the same picture at 1.0-2.2 ms. `fb_crop=0`
 * goes back to the scale.
 */
static TUNABLE(uint32_t, gCrop, "fb_crop", 1);
/*
 * fb_zero=1 (vayu, with vayu_mdp=1 and the loader's fb_spare=N): a frame that is one 1125x2436 BGRA surface of
 * MiniIOSurface's scanout pool is not copied: the display controller's VIG0 is pointed at it (its centre 1080x2400,
 * vayu_mdp_scanout) and the flip is taken at the panel's next frame start. Anything else is copied as before, after
 * VIG0 is put back on the boot framebuffer. The surface shown is held until the next flip has been taken.
 */
static TUNABLE(uint32_t, gFbZero, "fb_zero", 0);
/*
 * fb_zero_native=1 (with fb_zero=1, and a display of the panel's own size upright: macos_panel_native=1; default 0: the
 * pool's surfaces are the 1125x2436 ones above): the display's own surfaces are of the panel's size -- 1080x2400 BGRA,
 * one plane (some 10.4 MB of a frame's 12 MiB) -- and VIG0 fetches them from 0,0, the whole of each. macOS's
 * frames, turned by its compositor or not, then reach the panel with no copy at all.
 */
static TUNABLE(uint32_t, gFbZeroNative, "fb_zero_native", 0);
/*
 * Boot-arg fb_skip_rows=1 (default 0: every row is copied, as before): in the unscaled copy a row whose
 * four bytes per pixel already equal the panel's at that row is not written. The comparison is byte
 * exact over the same span the memcpy would cover, so a skipped row is a row whose pixels are already
 * what they would have been -- this cannot change the picture, only the time (and the DDR traffic) it
 * takes to put it there. Counted for the five-second line.
 */
static TUNABLE(uint32_t, gSkipRows, "fb_skip_rows", 0);
static uint64_t gSkippedRows;
static uint64_t gSkippedBytes;
static TUNABLE(uint32_t, gSteal, "fb_steal", 0);
static uint32_t gRowCursor;
static TUNABLE(uint32_t, gOffQuiet, "fb_off_quiet", 0);
static uint64_t gOffSkippedFrames;
static uint64_t gOffSkippedVSyncs;
static inline bool displayIsOn(void) { return gOffQuiet == 0 || os_atomic_load(&gDisplayOnFlag, relaxed) != 0; }
static TUNABLE(uint32_t, gFpsFix2, "vayu_fps_fix2", 0);
static TUNABLE(uint32_t, gFpsFix2NoBeat, "fb_fps_fix2_nobeat", 0);
extern "C" bool vayu_mdp_scanout(uint64_t phys, uint32_t stride, uint32_t x, uint32_t y);
extern "C" void vayu_mdp_unscanout(void);
/* for the touch screen with fb_fit=1: { left, top, picture width, picture height, panel width, panel height } */
extern "C" { uint32_t hakios_display_crop[6] = { 0, 0, 0, 0, 0, 0 }; }
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/*
 * With the panel's timing (vayu_vsync=2): refreshes told to iOS every N panel frames. 0 = by the drawing:
 * the framebuffer's own copy takes 5.5-7.9 ms a frame here (run 194827: 49-56 frames a second, gaps of 10
 * to 35 ms), so at 120 Hz frames land on every first or second refresh at random -- the jitter the owner
 * sees. A steady 60 is smoother than a ragged 55: every second frame while the copy takes more than 60%
 * of a frame, back to every frame below 45%. fb_120=1 forces 1 (a refresh every panel frame).
 */
static TUNABLE(uint32_t, gVsyncDivisor, "fb_vsync_div", 0);
/*
 * Boot-arg fb_120=1: iOS is told the display is the panel's 120 Hz one -- the mode's SyncRate, the
 * refresh timer and the refreshes themselves (see the top of this file).
 *
 * S8: on by default. The owner's normal boot (no selftest=1, no s5_..., t120=1 on the command line)
 * had the display as an iPhone X's 60 to iOS, so UIScreen.maximumFramesPerSecond, the refresh
 * timer and every CADisplayLink of UIKit's were built around 60, and no userland switch could make
 * a finger-driven scroll faster than the clock behind it. The software renderer's cost is the one
 * reason the flag used to be off; the phone now runs the window server on the GPU (gpu=1
 * vayu_gpu=1, src/eagl.c), and TEST24 measured 105-121 frames a second during a scroll with this
 * default on. `fb_120=0` gives the old 60 Hz identity back.
 */
static TUNABLE(uint32_t, gFb120, "fb_120", 1);
/*
 * Boot-arg fb_swap_fence_ms=N (default 20): how long a swap waits for the GPU's last submission as of
 * the SwapEnd that handed it over. The surfaces of a swap have fences of their own (the last submission
 * that named them, MiniIOSurfaceDrawn) -- but the submission that ended the frame need not name the
 * surface the frame is in (the GPU's blit into a mirror texture, freedreno's merged batches:
 * userland/src/eagl.c), and the surface's fence then belongs to the frame before: the copy would read
 * pixels the core is drawing into. Short, because a frame given to the GPU after the swap is not this
 * frame's to wait for; it is a floor under the per-surface wait (SWAP_GPU_MS), not a wait for everything.
 */
static TUNABLE(uint32_t, gSwapFenceMs, "fb_swap_fence_ms", SWAP_FENCE_MS);
/*
 * Boot-arg fb_surface_wait_ms=N: how long each of a swap's surfaces waits for the GPU's last
 * submission that named it (MiniIOSurfaceDrawn). The default is the constant this driver has always
 * used, so the value is unchanged until a run asks for another: a frame that is not done in N ms is
 * copied as it is and the line says so.
 */
static TUNABLE(uint32_t, gSurfaceWaitMs, "fb_surface_wait_ms", SWAP_GPU_MS);
/*
 * Boot-arg fb_surface_wait_l0=1 (default 0: every surface is waited for, as before): only layer 0's
 * fence is waited for. On a macOS swap layer 0 is the display's own surface and layers 1..3 are
 * mirrors and the cursor, drawn by the same submission; a mirror whose fence belongs to the frame
 * before is a wait for a frame that is not this one.
 */
static TUNABLE(uint32_t, gSurfaceWaitL0, "fb_surface_wait_l0", 0);
static TUNABLE(uint32_t, gSurfaceFenceOnly, "fb_surface_fence_only", 0);
/*
 * Boot-arg fb_budget=0: no per-frame accounting of the frame's own three times (see frameBudget()).
 * It is a few adds a frame, and on by default: "the frames come late -- whose?" is the question this
 * driver kept being asked by its own log and could not answer. The five-second line it feeds says,
 * of the frames that came later than FRAME_LATE_US after the one before, how many waited over
 * FENCE_LONG_US for the GPU's fence and how many spent over COPY_LONG_US in the copy: a late frame
 * with neither is one nothing asked for (the window server's own cadence), and no change here can
 * make it come sooner.
 */
static TUNABLE(uint32_t, gBudget, "fb_budget", 1);
/*
 * Boot-arg fb_gpu_read=1 (default 0): before a surface is copied to the panel, its pixels are taken into
 * this processor's view (MiniIOSurfaceToCpu: clean and invalidate, 11 MB of a 1125x2436 frame, some 1 to
 * 2 ms). The GPU's submission path does that before the core is given a surface (hakios.gpu.cpp submit),
 * which is enough when one submission a frame names it; this is for when that one was skipped (the 4 ms
 * GPU_PUSH_AGAIN_MS of the same file) and the copy reads the frame before out of the cache.
 */
static TUNABLE(uint32_t, gGpuRead, "fb_gpu_read", 0);
/*
 * Boot-arg fb_120_idle=1 (with fb_120=1): 120 Hz only while the screen is touched. The refreshes told to iOS come
 * every panel frame (120 a second) while a finger is down or was within fb_120_idle_ms (default 1000) ms, and every
 * second panel frame (60 a second) after that: CoreAnimation's frames follow the refreshes, so the window server
 * draws 60 where nothing is being touched (video, clock, an animation that runs on by itself) and the heat of the
 * doubled frame work is spent only where the eye can see it. The mode iOS is told stays 120 (no mode switch).
 */
static TUNABLE(uint32_t, gFb120Idle, "fb_120_idle", 0);
static TUNABLE(uint32_t, gFb120IdleMs, "fb_120_idle_ms", 1000);
static bool gFb120Slow;                         /* the refreshes are now every 2nd panel frame (fb_120_idle) */
static uint32_t gFb120Changes;                  /* ... and how often that changed, for the log */
extern "C" uint64_t hakios_touch_idle_abs(void);       /* bsd/dev/hakios.input.c */
extern "C" void hakios_touch_synthetic(uint32_t *samples, uint32_t *down);     /* ... and what a program posted */
extern "C" void hakios_touch_driver(uint32_t *samples, uint32_t *down);        /* ... and what the screen's own driver posted */
extern "C" void hakios_touch_driver_total(uint64_t *samples, uint32_t *down);  /* ... counted since the machine started */
extern "C" void hakios_nvt_stats(uint64_t *fresh, uint64_t *repeats, uint64_t *max_gap_abs);  /* bsd/dev/vayu_nvt.c */
extern "C" void vayu_display_power_state(bool on); /* bsd/dev/vayu_display_power.c: display_off_intf, touch_off_hz, wake_on_touch */
extern "C" void vayu_cpufreq_rows(uint32_t row[3], uint32_t mhz[3]);           /* bsd/dev/vayu_cpufreq.c: the rows now */
static uint32_t gModeHz;                        /* the refresh the display is said to run at (fb_120: 120) */
static bool gPictureFit;                        /* rows copied, not scaled: fb_fit, or a 120 Hz frame's cost */
static uint32_t gVSyncsTold;                    /* refreshes told to user space since the last 5 s line (atomic) */
static uint64_t gVSyncsToldTotal;               /* ... and since the machine started, for the finger line */
static uint64_t gFramesShownTotal;              /* frames put on the panel since the machine started (atomic) */
static uint64_t gPrevFrameAbs;                  /* when the frame before the last one was shown */
static uint64_t gMaxFrameGapAbs;                /* the longest gap between two frames of the current second */
static uint64_t gFBDrawAbs;                     /* the copy's time per frame, a running average */
static uint32_t gFBDivisor = 1;
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors copy a frame onto the panel together (see
 * drawRows()). Six by default since S8: every 120 Hz run (TEST9 to TEST25) used six, and the copy
 * measured 1.0-2.2 ms a frame with them -- half the 8.33 ms the panel gives a frame. Three (the old
 * default) was enough at 60; `fb_threads=3` gives it back.
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 6);
/*
 * Boot-arg fb_queue=N (1 to SWAP_QUEUE, default 3 since S8): how many swaps may wait for the panel
 * besides the one being put there. A swap that comes when the queue is full is held in SwapEnd, and
 * a window server held past its next refresh makes that refresh late (the five-second "waited for
 * the frame before" says how often: 62 times in the 5 s of the 69 fps window, 0 in the 119 fps one).
 * The 120 Hz runs (TEST24/25) used 3; `fb_queue=2` is the old default.
 */
#define SWAP_QUEUE              4                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 3);
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg fb_early=1: the swap at the head of the queue is let go of in show() *before* the waits
 * for the GPU's fence and for the beat, not after them: whoever draws gets its next swap in without
 * waiting for the one before to be drawn (one more frame in flight than there are queue places).
 * The surface of the swap stays held here until it is on the panel, whatever the queue says -- so
 * the window server must have that many display surfaces: the five-second line now says how many
 * it came in ("the frames came in N different surfaces"), and N must be above fb_queue + 1 for this.
 */
static TUNABLE(uint32_t, gEarly, "fb_early", 0);
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: bsd/dev/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);
/*
 * Boot-arg s5_fps=MS (default 1000, on; 0 turns it off): the frame-rate window. The five-second line
 * below is printed every MS milliseconds instead (100 to 5000), preceded by one compact line that has
 * what a scroll's frame rate is read from: frames a second, refreshes told to user space a second, the
 * mode iOS is told in Hz (beside fb_hz, fb_120 and the divisor it comes from), how many of the touch
 * samples in the window came from a program -- the self-test's synthetic swipe -- and whether such a
 * finger is down. During a swipe: "frames" is the answer, "refreshes told" the ceiling this driver
 * offers, "synthetic samples" whether the swipe reached the queue at all. A window of 240 samples a
 * second and 60 frames is the window server's own policy, not this driver: the budget line beside it
 * says how many of the late frames waited for neither the GPU's fence nor the copy.
 *
 * S8: it used to be off, so a normal boot (no selftest=1) had no line to read a finger's scroll
 * from. It is now a one-second window by default -- one line a second, and only in a window in
 * which a frame was drawn -- with the finger's own samples beside the synthetic ones (`screen
 * samples`, `screen finger`), so the owner's scroll can be measured the way TEST24's synthetic
 * one was. `s5_fps=0` turns it off.
 */
static TUNABLE(uint32_t, gS5Fps, "s5_fps", 1000);
/*
 * Boot-arg fbfps=1 (default 1; 0 turns it off): the scroll line.
 *
 * S5FPS says what the window in general did; a scroll is the one window that has to be read with the
 * finger beside it, because everything below -- the touch driver's report rate, backboardd's input
 * thread, the application's event delivery and the window server's frame rate -- is one chain whose
 * weakest link is invisible from a total. So, in a window in which the screen's own driver posted
 * samples (a real finger) or a program posted them (the self-test's synthetic finger), one line:
 *
 *   MiniIOMobileFramebuffer: fbfps: scroll 1003 ms: 118 frames (117 a second), 236 screen touch
 *   samples (235 a second), screen finger 1, 0 synthetic touch samples, synthetic finger 0, 120
 *   refreshes told (119 a second), mode 120 Hz; 1400 us a frame in the copy, 200 us waiting for
 *   the GPU's fence (0 swaps with one), 0 waited for the frame before, 1 came a refresh late
 *
 * frames a second against screen samples a second is the answer to "does a finger-driven scroll run
 * at the panel's rate, and if not, which end is short"; the copy and fence times beside it say
 * whether this driver was the reason. `s5_fps=0` (or `fbfps=0`) turns it off.
 */
static TUNABLE(uint32_t, gFbfps, "fbfps", 1);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

static inline uint32_t
refreshHz(void)
{
	uint32_t hz = gModeHz != 0 ? gModeHz : gRefreshHz;

	return hz >= 1 && hz <= 240 ? hz : kFBRefreshHz;
}

/* (macos_display_fix) the dots per inch of a display of `pixels` across `mm`, rounded; 0 if either is unknown. */
static inline uint32_t
dotsPerInch(uint32_t pixels, uint32_t mm)
{
	return mm != 0 ? (pixels * 254 + mm * 5) / (mm * 10) : 0;
}

/* macos_display_fix=1 or 2, and only for macOS's user space (see gMacDisplayFix). */
static inline bool
macosDisplayFix(void)
{
	return hakios_macos_abi != 0 && gMacDisplayFix != 0;
}

/* F44_05_IOMFB_HELPERS_DECL */
static inline bool
macosHiDPI(void)
{
	return vayu_f44_should_publish_hidpi(hakios_macos_abi, gMacHiDPI);
}

static inline bool
macosWledSlider(void)
{
	return vayu_f44_should_enable_wled_slider(hakios_macos_abi, gMacDisplayFix, gMacWledSlider);
}

class IOBacklightDisplay : public IODisplay
{
	OSDeclareDefaultStructors(IOBacklightDisplay);
public:
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};

static IOBacklightDisplay * gF44BacklightDisplay;
static void f44PublishDisplayParamsOn(IOService * target, uint32_t raw12);
static bool f44HandleDisplayBrightnessProp(const char * who, const OSSymbol * key, OSObject * value);

/* macos_gpu_hw=1, and only for macOS's user space (see gMacGpuHw). */
static inline bool
macosGpuHw(void)
{
	return hakios_macos_abi != 0 && gMacGpuHw != 0;
}

/*
 * scroll120: one line a second while a real finger is on the screen, printed from the touch
 * driver's thread (bsd/dev/vayu_nvt.c) rather than from show(). The S5FPS/fbfps windows are
 * closed by the next frame, so a scroll in which the window server stops drawing altogether has
 * no line at all -- exactly the case worth seeing. This one counts what arrived in the last
 * second, whatever it was:
 *
 *   MiniIOMobileFramebuffer: finger 1001 ms: 121 commits (120 a second), 238 screen touch samples
 *   (237 a second), screen finger 1, 121 chip samples, 119 repeats, the longest chip gap 11 ms,
 *   121 refreshes told (120 a second), last commit 2 ms ago, the longest gap 11 ms; cpufreq rows
 *   0/0/0 at 1785/2419/2956 MHz
 *
 * `commits` is every swap that put a frame on the panel (the same number fbfps calls frames);
 * `last commit` is how long before this line the last one came, so a stalled compositor reads as
 * "0 commits, last commit 843 ms ago". `cpufreq rows` is the group's row and MHz at that moment.
 */
extern "C" void
hakios_fb_finger_tick(void)
{
	static uint64_t last_abs, last_frames, last_samples, last_vsyncs, last_chip, last_repeats;
	static uint32_t was_down;
	uint64_t now = mach_absolute_time(), ns, samples = 0, frames, vsyncs, dframes, dsamples, dvsyncs, ms;
	uint64_t last_commit_ms = 0, max_gap_ms = 0, gap;
	uint64_t chip = 0, repeats = 0, chip_gap_abs = 0, dchip = 0, drepeats = 0, chip_gap_ms = 0;
	uint32_t down = 0, rows[3], mhz[3];
	int32_t row0, row1, row2;

	hakios_touch_driver_total(&samples, &down);
	hakios_nvt_stats(&chip, &repeats, &chip_gap_abs);
	frames = os_atomic_load(&gFramesShownTotal, relaxed);
	vsyncs = os_atomic_load(&gVSyncsToldTotal, relaxed);
	if (last_abs == 0) {
		last_abs = now;
		last_frames = frames;
		last_samples = samples;
		last_vsyncs = vsyncs;
		last_chip = chip;
		last_repeats = repeats;
		was_down = down;
		return;
	}
	absolutetime_to_nanoseconds(now - last_abs, &ns);
	ms = ns / NSEC_PER_MSEC;
	if (ms < 500) {
		return;                         /* the caller ticks faster than once a second */
	}
	dframes = frames - last_frames;
	dsamples = samples - last_samples;
	dvsyncs = vsyncs - last_vsyncs;
	dchip = chip - last_chip;
	drepeats = repeats - last_repeats;
	absolutetime_to_nanoseconds(chip_gap_abs, &gap);
	chip_gap_ms = gap / NSEC_PER_MSEC;
	if (down != 0 || was_down != 0 || dsamples != 0 || dframes != 0) {
		if (gPrevFrameAbs != 0 && now > gPrevFrameAbs) {
			absolutetime_to_nanoseconds(now - gPrevFrameAbs, &gap);
			last_commit_ms = gap / NSEC_PER_MSEC;
		}
		absolutetime_to_nanoseconds(gMaxFrameGapAbs, &gap);
		max_gap_ms = gap / NSEC_PER_MSEC;
		vayu_cpufreq_rows(rows, mhz);
		row0 = rows[0] == UINT32_MAX ? -1 : (int32_t) rows[0];
		row1 = rows[1] == UINT32_MAX ? -1 : (int32_t) rows[1];
		row2 = rows[2] == UINT32_MAX ? -1 : (int32_t) rows[2];
		IOLog("MiniIOMobileFramebuffer: finger %llu ms: %llu commits (%llu a second), %llu screen touch samples "
		    "(%llu a second), screen finger %u, %llu chip samples (%llu a second), %llu repeats, "
		    "the longest chip gap %llu ms, %llu refreshes told (%llu a second), last commit %llu ms ago, "
		    "the longest gap %llu ms; cpufreq rows %d/%d/%d at %u/%u/%u MHz\n", ms,
		    (unsigned long long) dframes, (unsigned long long) (ms != 0 ? dframes * 1000 / ms : 0),
		    (unsigned long long) dsamples, (unsigned long long) (ms != 0 ? dsamples * 1000 / ms : 0), down,
		    (unsigned long long) dchip, (unsigned long long) (ms != 0 ? dchip * 1000 / ms : 0),
		    (unsigned long long) drepeats, (unsigned long long) chip_gap_ms,
		    (unsigned long long) dvsyncs, (unsigned long long) (ms != 0 ? dvsyncs * 1000 / ms : 0),
		    last_commit_ms, max_gap_ms, row0, row1, row2, mhz[0], mhz[1], mhz[2]);
	}
	last_abs = now;
	last_frames = frames;
	last_samples = samples;
	last_vsyncs = vsyncs;
	last_chip = chip;
	last_repeats = repeats;
	was_down = down;
	gMaxFrameGapAbs = 0;
	if (down == 0 && dsamples == 0) {
		gPrevFrameAbs = 0;              /* the next frame after an idle second is not a gap */
	}
}
/*
 * Is a frame being put on the panel just now? bsd/dev/vayu_adreno.c asks this (hakios_display_frames)
 * before it votes the GPU down: the vote is a round trip to the GMU, the first frames after it are
 * drawn at the lower speed, and its own messages go to the serial console from the middle of a
 * submission (hfi_send). A frame shown in the last 100 ms says that something is moving on the screen.
 */
extern "C" uint32_t (*hakios_display_frames)(void);
static uint64_t gFBLastFrameShown;              /* mach_absolute_time of the last frame copied to the panel */
/*
 * macos_gpu_hw=1: the frames put on the panel that had their GPU fence waited for, and the reader
 * bsd/dev/vayu_adreno.c takes them and the frames of the panel with (its DIAG line and its sysctls ask). Like
 * hakios_display_frames, the reader is a pointer this driver fills in when it starts.
 */
extern "C" void (*hakios_panel_frames)(uint64_t * frames, uint64_t * gpu_frames);
static uint64_t gGPUFencedFrames;

static void
fbPanelFrames(uint64_t * frames, uint64_t * gpu_frames)
{
	*frames = os_atomic_load(&gFramesShownTotal, relaxed);
	*gpu_frames = gGPUFencedFrames;
}

static uint32_t
fbFramesNow(void)
{
	uint64_t last = os_atomic_load(&gFBLastFrameShown, relaxed), limit, now = mach_absolute_time();

	if (last == 0) {
		return 0;
	}
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &limit);
	return now - last < limit ? 1 : 0;
}

/* vayu_fps_fix2: the panel's next frame start and one frame, from the hooks this driver armed. */
extern "C" bool hakios_fb_vsync_grid(uint64_t * next_abs, uint64_t * period_abs);

extern "C" bool
hakios_fb_vsync_grid(uint64_t * next_abs, uint64_t * period_abs)
{
	uint64_t (*panel_next)(uint64_t) = os_atomic_load(&hakios_vsync_next, acquire);
	uint64_t (*panel_frame)(void) = os_atomic_load(&hakios_vsync_frame, acquire);
	uint64_t period, at;

	if (!gFpsFix2 || panel_next == NULL || panel_frame == NULL) {
		return false;
	}
	if ((period = panel_frame()) == 0) {
		return false;
	}
	if ((at = panel_next(mach_absolute_time())) == 0) {
		return false;
	}
	if (next_abs != NULL) {
		*next_abs = at;
	}
	if (period_abs != NULL) {
		*period_abs = period;
	}
	return true;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	MiniIOSurface * fScanoutShown;          /* fb_zero: the pool surface VIG0 fetches now (held), or NULL */
	uint32_t        fScanoutFlips, fScanoutFails, fScanoutCopies;   /* fb_zero: frames flipped, flips not taken, frames copied */
	uint32_t        fZeroWidth, fZeroHeight;        /* fb_zero: the size of the pool's surfaces (fb_zero_native: the panel's) */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 * fb_queue=3 or 4 leaves more room for a GPU that answers late; fb_early=1 lets the swap go
	 * before the waits, which is one more frame in flight without another queue place.
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	uint32_t        fSwapFence[SWAP_QUEUE]; /* ... and the GPU's last submission when each came in (MiniIOSurfaceFenceNow) */
	unsigned        fSwapFirst, fSwapsWaiting;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint32_t        fStatMidFrame;           /* frames whose copy started in the middle of a panel frame (over the scan-out) */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* the swap's own fence, and the surfaces it copied while the GPU was given them again */
	uint32_t        fStatSwapFence;         /* swaps that waited for the fence of the last submission before them */
	uint32_t        fStatSwapFenceLate;     /* ... that one was not done in fb_swap_fence_ms */
	uint64_t        fStatSwapWait;          /* how long those waits took together */
	uint64_t        fStatSurfaceWait;       /* how long the surfaces' own fences took together (MiniIOSurfaceDrawn) */
	uint32_t        fStatRedrawn;           /* surfaces given to the GPU again while they were copied */
	uint32_t        fStatSeedChanged;       /* surfaces locked for drawing while they were copied (no GPU needed) */
	uint32_t        fStatToCpu;             /* surfaces taken into this processor's view before the copy */
	/* boot-arg fb_budget (frameBudget()): the frames that came late, and whether the driver was the reason */
	uint32_t        fBudgetFrames;          /* frames counted (those with one before them) */
	uint32_t        fBudgetLate;            /* ... that came over FRAME_LATE_US after the one before */
	uint32_t        fBudgetLateFence;       /* ... and waited over FENCE_LONG_US for the GPU's fence */
	uint32_t        fBudgetLateCopy;        /* ... and spent over COPY_LONG_US in the copy */
	uint32_t        fBudgetLateNeither;     /* ... and neither: nothing asked for this frame on time */
	uint32_t        fBudgetFence[6];        /* every frame's fence wait: under 0.5, 1, 2, 4, 8 ms, and longer */
	uint32_t        fBudgetCopy[6];         /* ... and its copy the same */
	uint32_t        fBudgetFenceLongest, fBudgetCopyLongest;
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint64_t        fDiffFrames, fDiffSame;  /* frames looked at, and those that changed no pixel at all (the one before, shown again) */
	uint64_t        fDupFrames, fDupSame;    /* fb_dup: frames fingerprinted, and those the same picture as the one before */
	uint64_t        fDupHash;                /* ... the fingerprint of the last one */
	bool            fDupValid;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	void publishDisplay(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces, uint32_t swapFence);
	void swapTaken(void);
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	void reportFrameBudget(void);
	void frameBudget(uint32_t intervalUs, uint32_t fenceUs, uint32_t copyUs);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawLayerTurned(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	bool            fTurned;                /* macos_landscape: the display is the panel turned a quarter turn */
	bool            fDisplayChild;          /* macos_display_fix=2: the IODisplay below this one is published */
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	static void helperMain(void * self, wait_result_t result);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N; fb_120=1: at 120), with one colour mode, 8-bit RGB. The
 * identifiers are what "the current mode" (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

void
IOMobileFramebuffer::publishModes(void)
{
	OSDictionary * timing = OSDictionary::withCapacity(8);
	OSDictionary * horizontal = OSDictionary::withCapacity(4);
	OSDictionary * vertical = OSDictionary::withCapacity(4);
	OSDictionary * color = OSDictionary::withCapacity(8);
	OSArray * timings = OSArray::withCapacity(2); /* F44_05_IOMFB_HIDPI_MODES */
	OSArray * colors = OSArray::withCapacity(1);
	const uint32_t rate = refreshHz() << 16;                /* 16.16 fixed point */

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || timings == NULL || colors == NULL) {
		return;
	}
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 1);
	setNumber(color, "EOTF", 1);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", fWidth);
	setNumber(horizontal, "SyncRate", rate);
	setNumber(horizontal, "PreciseSyncRate", rate);
	setNumber(vertical, "Active", fHeight);
	/*
	 * (macos_display_fix=1) the panel's own vertical total: 2465 lines against 2400 active ones is the 65 lines of
	 * blanking a compositor plans its frame inside. Only when the display is the panel as it is (macos_panel_native=1
	 * or no landscape), since a turned or scaled display is not this timing. The horizontal total stays the active
	 * width: with DSC the INTF's horizontal numbers are in compressed pixels (bsd/dev/vayu_vsync.c:24-32), so they
	 * are not this display's htotal in pixels.
	 */
	if (macosDisplayFix() && !fTurned && fWidth == fPanelWidth && fHeight == fPanelHeight && fPanelHeight < kVayuPanelVTotal) {
		setNumber(vertical, "Total", kVayuPanelVTotal);
	} else {
		setNumber(vertical, "Total", fHeight);
	}
	setNumber(vertical, "SyncRate", rate);
	setNumber(vertical, "PreciseSyncRate", rate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	if (gFbRefreshProps != 0) {
		/* (fb_rf=1: see the declaration above) */
		OSDictionary * refresh = OSDictionary::withCapacity(8);

		timing->setObject("IsPreferred", kOSBooleanTrue);
		if (refresh != NULL) {
			const uint32_t hz = refreshHz() != 0 ? refreshHz() : 60;
			const uint32_t inv32 = (uint32_t)((1ULL << 32) / hz);
			uint64_t frameTicks = 0;

			nanoseconds_to_absolutetime(1000000000ULL / hz, &frameTicks);
			setNumber(refresh, "displayMinRefreshInterval", inv32);
			setNumber(refresh, "displayMaxRefreshInterval", inv32);
			setNumber(refresh, "displayMinRefreshIntervalMachTime", (uint32_t)frameTicks);
			setNumber(refresh, "displayMaxRefreshIntervalMachTime", (uint32_t)frameTicks);
			setNumber(refresh, "displayRefreshStep", 0);
			setNumber(refresh, "displayRefreshStepMachTime", (uint32_t)frameTicks);
			setProperty("IOMFBDisplayRefresh", refresh);
			OSSafeReleaseNULL(refresh);
			IOLog("MiniIOMobileFramebuffer: fb_rf=1: published IOMFBDisplayRefresh (%u Hz, inv32=%u, stepTicks=%llu)\n",
			    hz, inv32, (unsigned long long)frameTicks);
		}
	}
	timings->setObject(timing);
	/* F44_05_IOMFB_HIDPI_TIMING2: opt-in 2x HiDPI mode alongside native 1x */
	OSArray * scaleRes = NULL;
	if (macosHiDPI()) {
		struct vayu_f44_hidpi_mode hm;
		if (vayu_f44_compute_hidpi_mode(fWidth, fHeight, fTurned, &hm)) {
			OSDictionary * timing2 = OSDictionary::withCapacity(10);
			OSDictionary * h2 = OSDictionary::withCapacity(6);
			OSDictionary * v2 = OSDictionary::withCapacity(6);
			if (timing2 != NULL && h2 != NULL && v2 != NULL) {
				uint32_t vtotal2 = (macosDisplayFix() && !fTurned && fWidth == fPanelWidth && fHeight == fPanelHeight && fPanelHeight < kVayuPanelVTotal) ? kVayuPanelVTotal : fHeight;
				setNumber(h2, "Active", hm.logical_w);
				setNumber(h2, "Total", fWidth);
				setNumber(h2, "BackingActive", fWidth);
				setNumber(h2, "SyncRate", rate);
				setNumber(h2, "PreciseSyncRate", rate);
				setNumber(v2, "Active", hm.logical_h);
				setNumber(v2, "Total", vtotal2);
				setNumber(v2, "BackingActive", fHeight);
				setNumber(v2, "SyncRate", rate);
				setNumber(v2, "PreciseSyncRate", rate);
				setNumber(timing2, "ID", VAYU_F44_TIMING_HIDPI_ID);
				setNumber(timing2, "Score", 2);
				setNumber(timing2, "PixelScale", hm.scale);
				setNumber(timing2, "Scale", hm.scale);
				setNumber(timing2, "DisplayScale", hm.scale);
				timing2->setObject("IsVirtual", kOSBooleanTrue);
				timing2->setObject("IsOverscanned", kOSBooleanFalse);
				timing2->setObject("HorizontalAttributes", h2);
				timing2->setObject("VerticalAttributes", v2);
				timing2->setObject("ColorModes", colors);
				timings->setObject(timing2);
			}
			OSSafeReleaseNULL(timing2);
			OSSafeReleaseNULL(h2);
			OSSafeReleaseNULL(v2);
			scaleRes = OSArray::withCapacity(3);
			if (scaleRes != NULL) {
				uint8_t sr[16];
				size_t len;
				OSData * d;
				len = vayu_f44_encode_scale_res(sr, hm.logical_w, hm.logical_h, true);
				if (len != 0 && (d = OSData::withBytes(sr, (unsigned int)len)) != NULL) { scaleRes->setObject(d); d->release(); }
				if (hm.rot90_logical_w != hm.logical_w || hm.rot90_logical_h != hm.logical_h) {
					len = vayu_f44_encode_scale_res(sr, hm.rot90_logical_w, hm.rot90_logical_h, true);
					if (len != 0 && (d = OSData::withBytes(sr, (unsigned int)len)) != NULL) { scaleRes->setObject(d); d->release(); }
				}
				len = vayu_f44_encode_scale_res(sr, fWidth, fHeight, false);
				if (len != 0 && (d = OSData::withBytes(sr, (unsigned int)len)) != NULL) { scaleRes->setObject(d); d->release(); }
			}
			IOLog("MiniIOMobileFramebuffer: macos_hidpi=1: published 1x (%ux%u) + 2x HiDPI (%ux%u@2x / rot %ux%u@2x) modes\n",
			    fWidth, fHeight, hm.logical_w, hm.logical_h, hm.rot90_logical_w, hm.rot90_logical_h);
		}
	}

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	if (hakios_macos_abi != 0) {
		/* macOS's CoreDisplay asks for "DisplayAttributes" and builds the display's modes from it
		 * (the lab's WindowServer runs); the same two arrays go in it. */
		OSDictionary * attrs = OSDictionary::withCapacity(6);

		if (attrs != NULL) {
			attrs->setObject("TimingElements", timings);
			attrs->setObject("ColorElements", colors);
			setNumber(attrs, "Depth", 32);
			setNumber(attrs, "Refresh", rate);
			if (macosDisplayFix()) {
				/*
				 * The panel's size the way CoreDisplay reads a display's (22F66 QuartzCore 0x187c83f44: the
				 * two, in centimetres, over 2.54 -- reports/cc-dpi). Centimetres are EDID's unit and so is a
				 * whole number of them: 70 x 154 mm is 7 x 15 cm here, which reads as 391.9 and 406.4 dpi,
				 * 3.7 % apart -- still two finite DPIs of the same magnitude, which is all bucketize needs.
				 */
				setNumber(attrs, "MaxHorizontalImageSize", (kVayuPanelWidthMM + 5) / 10);
				setNumber(attrs, "MaxVerticalImageSize", (kVayuPanelHeightMM + 5) / 10);
			}
			if (scaleRes != NULL) { /* F44_05_IOMFB_ATTRS_HIDPI */
				setNumber(attrs, "DisplayScaleFactor", 2);
				attrs->setObject("HiDPI", kOSBooleanTrue);
				attrs->setObject("scale-resolutions", scaleRes);
				setProperty("scale-resolutions", scaleRes);
			}
			setProperty("DisplayAttributes", attrs);
			attrs->release();
		}
		if (macosDisplayFix() || macosGpuHw()) {
			/*
			 * macOS 13 WindowServer logs "kIOMFBSourceLimitsKey missing!" when the
			 * IOMobileFramebuffer service lacks source-rect/buffer limit dictionaries.
			 * Gated behind macos_display_fix / macos_gpu_hw (both default 0).
			 */
			OSDictionary * limits = OSDictionary::withCapacity(10);

			if (limits != NULL) {
				uint32_t maxDim = 4096;
				uint32_t maxBuf;
				uint32_t maxTotal;

				if (fWidth > maxDim) {
					maxDim = fWidth;
				}
				if (fHeight > maxDim) {
					maxDim = fHeight;
				}
				if (fPanelWidth > maxDim) {
					maxDim = fPanelWidth;
				}
				if (fPanelHeight > maxDim) {
					maxDim = fPanelHeight;
				}
				maxBuf = maxDim < 8192 ? 8192 : maxDim;
				maxTotal = maxDim * maxDim;

				setNumber(limits, "MaxSrcBufferWidth", maxBuf);
				setNumber(limits, "MaxSrcBufferHeight", maxBuf);
				setNumber(limits, "MaxSrcRectWidth", maxDim);
				setNumber(limits, "MaxSrcRectHeight", maxDim);
				setNumber(limits, "MaxSrcRectTotal", maxTotal);
				setNumber(limits, "MaxWidth", maxDim);
				setNumber(limits, "MaxHeight", maxDim);
				setNumber(limits, "MinWidth", 1);
				setNumber(limits, "MinHeight", 1);
				setProperty("IOMFBSourceLimits", limits);
				setProperty("SourceLimits", limits);
				setProperty("IOMFBMaxSrcPixels", limits);
				limits->release();
				IOLog("MiniIOMobileFramebuffer: published source limits (buf %ux%u, rect %ux%u, "
				    "total %u) [macos_display_fix=%u macos_gpu_hw=%u]\n",
				    maxBuf, maxBuf, maxDim, maxDim, maxTotal, gMacDisplayFix, gMacGpuHw);
			}
		}
		/* F44_05_IOMFB_PUBLISH_DISP_FIX1: publish IODisplay EDID under macos_display_fix>=1 or macos_wled_slider=1 */
		if (vayu_f44_should_publish_display(hakios_macos_abi, gMacDisplayFix, gMacWledSlider)) {
			publishDisplay();
		}
		if (macosWledSlider()) {
			uint32_t initRaw = vayu_wled_get();
			if (initRaw == 0u) initRaw = VAYU_F44_WLED_DEFAULT_RAW;
			setProperty("backlight-control", kOSBooleanTrue);
			f44PublishDisplayParamsOn(this, initRaw);
		}
	}
	OSSafeReleaseNULL(scaleRes); /* F44_05_IOMFB_RELEASE_SCALERES */
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

/*
 * (macos_display_fix=2) the panel's EDID 1.4, 128 bytes, as the b-mac-kernel branch's macos_display_edid=1 builds it:
 * maker "HKS", product 0x7679, made 2021, digital 8 bits a colour, 7 x 15 cm, sRGB primaries, one detailed timing --
 * the panel's width x height active, 70 x 154 mm, at `hz` -- and the name "vayu". The blanking in the detailed timing
 * is this driver's own (the panel's is the DSI controller's business: vayu_vsync.c:24-32); the checksum is made here.
 */
static void
vayuEDID(uint8_t e[128], uint32_t width, uint32_t height, uint32_t hz)
{
	static const uint8_t head[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	static const uint8_t srgb[10] = { 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54 };
	const uint32_t hblank = 160, vblank = 40, hmm = kVayuPanelWidthMM, vmm = kVayuPanelHeightMM;
	uint32_t clock = (uint32_t) (((uint64_t) (width + hblank) * (height + vblank) * hz) / 10000);    /* 10 kHz units */
	uint8_t * d = e + 54;
	uint8_t sum = 0;

	bzero(e, 128);
	memcpy(e, head, 8);
	e[8] = kVayuDisplayVendor >> 8;
	e[9] = kVayuDisplayVendor & 0xff;
	e[10] = kVayuDisplayProduct & 0xff;
	e[11] = kVayuDisplayProduct >> 8;
	e[17] = 2021 - 1990;
	e[18] = 1;
	e[19] = 4;
	e[20] = 0xa0;                           /* digital, 8 bits a colour */
	e[21] = (hmm + 5) / 10;                 /* cm */
	e[22] = (vmm + 5) / 10;
	e[23] = 120;                            /* gamma 2.2 */
	e[24] = 0x06;                           /* sRGB default, the preferred timing is the native one */
	memcpy(e + 25, srgb, 10);
	for (int i = 38; i < 54; i++) {
		e[i] = 0x01;                    /* no standard timings */
	}
	if (clock > 0xffff) {                   /* (a rate too high for one descriptor: 65535 x 10 kHz is the most) */
		clock = 0xffff;
	}
	d[0] = clock & 0xff;
	d[1] = (clock >> 8) & 0xff;
	d[2] = width & 0xff;
	d[3] = hblank & 0xff;
	d[4] = (uint8_t) (((width >> 8) << 4) | (hblank >> 8));
	d[5] = height & 0xff;
	d[6] = vblank & 0xff;
	d[7] = (uint8_t) (((height >> 8) << 4) | (vblank >> 8));
	d[8] = 40;                              /* h front porch */
	d[9] = 40;                              /* h sync */
	d[10] = (10 << 4) | 4;                  /* v front porch, v sync */
	d[12] = hmm & 0xff;                     /* image size, mm: the panel's own 70 x 154 */
	d[13] = vmm & 0xff;
	d[14] = (uint8_t) (((hmm >> 8) << 4) | (vmm >> 8));
	d[17] = 0x1e;                           /* digital separate sync, both positive */
	d = e + 72;                             /* the display's name */
	d[3] = 0xfc;
	memcpy(d + 5, "vayu\n        ", 13);       /* 13 bytes: the name, a line feed, spaces */
	for (int k = 90; k <= 108; k += 18) {
		e[k + 3] = 0x10;                /* dummy descriptors */
	}
	for (int i = 0; i < 127; i++) {
		sum += e[i];
	}
	e[127] = (uint8_t) (0x100 - sum);
}

/*
 * (macos_display_fix=2) the display below the framebuffer, as CoreDisplay looks for it: the first entry below that
 * conforms to IODisplay, with its EDID, DisplayVendorID and DisplayProductID (22F66 CoreDisplay 0x181f65ca4, and
 * 0x181f65f74-0x181f66010 for the three properties; 0x181f67a40 takes the image size from EDID bytes 21 and 22).
 */
void
IOMobileFramebuffer::publishDisplay(void)
{
	/* F44_05_IOMFB_PUBLISH_DISPLAY_RICH: IOBacklightDisplay (conforms to IODisplay) + ColorSync + WLED */
	IOBacklightDisplay * display;
	OSData * edid;
	uint8_t e[128];

	if (fDisplayChild) {
		return;
	}
	vayuEDID(e, fWidth, fHeight, refreshHz());
	edid = OSData::withBytes(e, sizeof(e));
	display = OSTypeAlloc(IOBacklightDisplay);
	if (edid != NULL && display != NULL && display->init() && display->attach(this)) {
		display->setName("display0");
		display->setProperty("IODisplayEDID", edid);
		display->setProperty("DisplayVendorID", (unsigned long long) kVayuDisplayVendor, 32);
		display->setProperty("DisplayProductID", (unsigned long long) kVayuDisplayProduct, 32);
		display->setProperty("IODisplayConnectFlags", (unsigned long long) VAYU_F44_CONNECT_FLAGS, 32);
		display->setProperty("DisplayYearManufacture", 2021ULL, 32);
		display->setProperty("DisplayWeekManufacture", 1ULL, 32);
		OSDictionary * names = OSDictionary::withCapacity(1);
		OSString * enName = OSString::withCString("vayu Pocket Display");
		if (names != NULL && enName != NULL) {
			names->setObject("en_US", enName);
			display->setProperty("DisplayProductName", names);
		}
		OSSafeReleaseNULL(names);
		OSSafeReleaseNULL(enName);
		if (macosHiDPI()) {
			struct vayu_f44_hidpi_mode hm;
			if (vayu_f44_compute_hidpi_mode(fWidth, fHeight, fTurned, &hm)) {
				OSArray * srArr = OSArray::withCapacity(3);
				if (srArr != NULL) {
					uint8_t sr[16];
					size_t len;
					OSData * d;
					len = vayu_f44_encode_scale_res(sr, hm.logical_w, hm.logical_h, true);
					if (len != 0 && (d = OSData::withBytes(sr, (unsigned int)len)) != NULL) { srArr->setObject(d); d->release(); }
					if (hm.rot90_logical_w != hm.logical_w || hm.rot90_logical_h != hm.logical_h) {
						len = vayu_f44_encode_scale_res(sr, hm.rot90_logical_w, hm.rot90_logical_h, true);
						if (len != 0 && (d = OSData::withBytes(sr, (unsigned int)len)) != NULL) { srArr->setObject(d); d->release(); }
					}
					len = vayu_f44_encode_scale_res(sr, fWidth, fHeight, false);
					if (len != 0 && (d = OSData::withBytes(sr, (unsigned int)len)) != NULL) { srArr->setObject(d); d->release(); }
					display->setProperty("scale-resolutions", srArr);
					srArr->release();
				}
				display->setProperty("DisplayScaleFactor", 2ULL, 32);
				display->setProperty("HiDPI", kOSBooleanTrue);
			}
		}
		if (macosWledSlider()) {
			uint32_t initRaw = vayu_wled_get();
			if (initRaw == 0u) initRaw = VAYU_F44_WLED_DEFAULT_RAW;
			display->setProperty("IODisplayHasBacklight", kOSBooleanTrue);
			display->setProperty("backlight-control", kOSBooleanTrue);
			f44PublishDisplayParamsOn(display, initRaw);
			gF44BacklightDisplay = display;
		}
		display->registerService();
		fDisplayChild = true;
		IOLog("MiniIOMobileFramebuffer: macos_display_fix=%u: IOBacklightDisplay display0, vendor %#x product %#x, "
		    "EDID %ux%u at %u Hz, %u x %u mm (%u x %u cm), wled_slider=%u hidpi=%u\n",
		    gMacDisplayFix, kVayuDisplayVendor, kVayuDisplayProduct, fWidth, fHeight, refreshHz(),
		    kVayuPanelWidthMM, kVayuPanelHeightMM, e[21], e[22], macosWledSlider() ? 1u : 0u, macosHiDPI() ? 1u : 0u);
	}
	OSSafeReleaseNULL(display);
	OSSafeReleaseNULL(edid);
}

/*
 * vayu_fbthumb (bsd/dev/vayu_fbthumb.c): the buffer on scanout, the panel's memory. With fb_zero=1 a frame flipped onto
 * the panel without a copy is not in it: the thumbnail is then of what was copied there last.
 */
static IOMobileFramebuffer * gThumbFB;
extern "C" void vayu_fbthumb_start(void);
extern "C" void vayu_eyes_start(void);
extern "C" int hakios_fb_scanned(uintptr_t * base, uint32_t * width, uint32_t * height, uint32_t * rowbytes, unsigned * index);
extern "C" int
hakios_fb_scanned(uintptr_t * base, uint32_t * width, uint32_t * height, uint32_t * rowbytes, unsigned * index)
{
	IOMobileFramebuffer * fb = gThumbFB;

	if (fb == NULL || fb->fBase == NULL) {
		return 0;
	}
	*base = (uintptr_t) fb->fBase;
	*width = fb->fPanelWidth;
	*height = fb->fPanelHeight;
	*rowbytes = fb->fRowBytes;
	*index = fb->fScanoutShown != NULL ? 1 : 0;
	return 1;
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (kernel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (kernel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	gThumbFB = this;
	vayu_fbthumb_start();   /* vayu_fbthumb=N: a thumbnail of the panel in the log every N seconds (bsd/dev/vayu_fbthumb.c) */
	vayu_eyes_start();      /* vayu_eyes=1: the bench's taps and pictures over TCP 5142 (bsd/dev/vayu_eyes.c) */
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		fWidth = kFBPointsWide * scale;
		fHeight = kFBPointsHigh * scale;
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	if (hakios_macos_abi != 0 && gMacPanelNative != 0) {
		fWidth = fPanelWidth;
		fHeight = fPanelHeight;
		IOLog("MiniIOMobileFramebuffer: macos_panel_native=1: the display is the %ux%u panel as it is%s; landscape is "
		    "macOS's own display rotation\n", fWidth, fHeight, gMacLandscape != 0 ? " (macos_landscape=1 not taken)" : "");
	} else if (hakios_macos_abi != 0 && gMacLandscape != 0) {
		uint32_t scale = gMacScale >= 1 && gMacScale <= 4 ? gMacScale : 1;

		fTurned = true;
		fWidth = fPanelHeight / scale;
		fHeight = fPanelWidth / scale;
		IOLog("MiniIOMobileFramebuffer: macos_landscape=1: the display is %ux%u (macos_scale=%u), turned onto the "
		    "%ux%u panel\n", fWidth, fHeight, scale, fPanelWidth, fPanelHeight);
	}
	fZeroWidth = 1125;
	fZeroHeight = 2436;
	if (gFbZero != 0 && gFbZeroNative != 0) {
		if (!fTurned && fWidth == fPanelWidth && fHeight == fPanelHeight) {
			fZeroWidth = fWidth;
			fZeroHeight = fHeight;
			MiniIOSurfaceScanoutSize(fZeroWidth, fZeroHeight);
			IOLog("MiniIOMobileFramebuffer: fb_zero_native=1: the scanout pool's surfaces are the display's %ux%u, "
			    "fetched whole from 0,0\n", fZeroWidth, fZeroHeight);
		} else {
			IOLog("MiniIOMobileFramebuffer: fb_zero_native=1 not taken: the display %ux%u%s is not the %ux%u panel as it "
			    "is (macos_panel_native=1)\n", fWidth, fHeight, fTurned ? " turned" : "", fPanelWidth, fPanelHeight);
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDisplayChild = false;
	fDiffLeft = fDiffTop = ~0u;
	fDiffFrames = fDiffSame = 0;
	fDupFrames = fDupSame = 0;
	fDupValid = false;
	fStatMidFrame = 0;
	/*
	 * A 120 Hz display: the mode (and the refresh timer) at 120, and a frame put on the panel as
	 * rows copied rather than scaled (a scaled frame does not fit in 8.33 ms). fb_fit=1 asks for
	 * the same picture; with fb_zero=1 the flip has no copy at all and the crop is its own.
	 */
	gModeHz = gFb120 != 0 ? 120 : gRefreshHz;
	gPictureFit = gFit != 0 || gFb120 != 0;
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);
	if (macosDisplayFix()) {
		/*
		 * What macOS is to be told about this display, and the clock its refreshes are to come on: the panel's own
		 * frame counter (vayu_vsync_arm, bsd/dev/vayu_vsync.c) instead of the fb_hz timer, which beats against the
		 * panel's 120 Hz and cannot say when a refresh is due.
		 */
		IOLog("MiniIOMobileFramebuffer: macos_display_fix=%u: the display is %u x %u mm (%u x %u dpi), %u Hz; its "
		    "refresh is to follow the panel's frame counter\n", gMacDisplayFix, kVayuPanelWidthMM, kVayuPanelHeightMM,
		    dotsPerInch(fPanelWidth, kVayuPanelWidthMM), dotsPerInch(fPanelHeight, kVayuPanelHeightMM), refreshHz());
		if (fWidth != fPanelWidth || fHeight != fPanelHeight) {
			IOLog("MiniIOMobileFramebuffer: macos_display_fix=%u: the display is not the panel as it is (%ux%u); "
			    "macos_panel_native=1 is what tells macOS the panel's own mode\n", gMacDisplayFix, fWidth, fHeight);
		}
		if (!vayu_vsync_panel_arm()) {
			IOLog("MiniIOMobileFramebuffer: macos_display_fix=%u: the panel's timing cannot be armed, the refresh stays "
			    "a timer's\n", gMacDisplayFix);
		}
	}
	if (macosGpuHw()) {
		/* (macos_gpu_hw=1) the frame start a GPU-fenced frame is put on the panel at, from the panel itself */
		if (!vayu_vsync_panel_arm()) {
			IOLog("MiniIOMobileFramebuffer: macos_gpu_hw=1: the panel's timing cannot be armed; a frame whose GPU fence "
			    "was waited for keeps fb_beat's pacing at %u Hz\n", refreshHz());
		} else {
			IOLog("MiniIOMobileFramebuffer: macos_gpu_hw=1: the GPU draws with the phone's Adreno 640 (its own interrupt, "
			    "a core that stopped answering restarted); a frame whose GPU fence was waited for is put on the panel at "
			    "the panel's next frame start\n");
		}
	}
	if (gFb120 != 0) {
		IOLog("MiniIOMobileFramebuffer: fb_120=1: the display is said to be %u Hz; a refresh every panel frame; "
		    "a frame copied as rows, not scaled%s\n", refreshHz(),
		    gFbZero != 0 ? " (fb_zero=1: a whole surface is flipped, no copy at all)" : "");
		if (!(fWidth >= fPanelWidth && fHeight >= fPanelHeight)) {
			IOLog("MiniIOMobileFramebuffer: fb_120=1: the picture %ux%u is smaller than the panel: it is scaled, and "
			    "120 frames a second are not to be expected\n", fWidth, fHeight);
		}
	}
	/*
	 * S8: one line at boot that says what a normal boot (no selftest=1, no fb_120/t120/s5_* on the
	 * command line) runs at, so a log of a finger's scroll can be read without guessing which
	 * defaults were in force. The values are the tunables' own; `fb_120=0`/`s5_fps=0` turn them off.
	 */
	IOLog("MiniIOMobileFramebuffer: s8: normal boot: display to iOS %u Hz (fb_120=%u, fb_hz=%u), a refresh every %u "
	    "panel frame(s), frame window %u ms with screen touch samples in it (s5_fps=%u); copy: fb_crop=%u, "
	    "fb_threads=%u, fb_queue=%u\n", refreshHz(), gFb120, gRefreshHz,
	    gFb120 != 0 ? 1u : (gVsyncDivisor != 0 ? gVsyncDivisor : gFBDivisor),
	    gS5Fps >= 100 && gS5Fps <= 5000 ? gS5Fps : 5000u, gS5Fps, gCrop, gThreads, gQueue);
	if (gPictureFit && fWidth >= fPanelWidth && fHeight >= fPanelHeight) {
		hakios_display_crop[0] = (fWidth - fPanelWidth) / 2;
		hakios_display_crop[1] = (fHeight - fPanelHeight) / 2;
		hakios_display_crop[2] = fWidth;
		hakios_display_crop[3] = fHeight;
		hakios_display_crop[4] = fPanelWidth;
		os_atomic_store(&hakios_display_crop[5], fPanelHeight, release);       /* (last: the touch screen reads it first) */
		IOLog("MiniIOMobileFramebuffer: %s: the picture's middle %ux%u, pixel for pixel (from %u, %u); no scaling\n",
		    gFit != 0 ? "fb_fit=1" : "fb_120=1", fPanelWidth, fPanelHeight, hakios_display_crop[0], hakios_display_crop[1]);
	}

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	/* ... and for who votes the GPU down (bsd/dev/vayu_adreno.c): not while frames are going to the panel */
	hakios_display_frames = fbFramesNow;
	/* ... and for what that file's macos_gpu_hw=1 diagnostics say the panel has been given */
	if (gMacGpuHw != 0) {
		hakios_panel_frames = fbPanelFrames;
	}
	publishModes();
	setName("disp0");
	registerService();
	return true;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	frame->nanoseconds = since_start;
	to = (uint8_t *) (frame + 1);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	bool            filter, unscaled;
};

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) (fBase + (size_t) y * fRowBytes);
		if (job->unscaled) {
			/* not scaled at all: the columns on the panel, cx0 to cx1 */
			const uint8_t * src = pixels + (size_t) (sy + y - py0) * stride + (size_t) (sx + cx0 - px0) * 4;
			size_t bytes = (size_t) (cx1 - cx0) * 4;

			if (gSkipRows != 0 && memcmp(to + cx0, src, bytes) == 0) {
				os_atomic_inc(&gSkippedRows, relaxed);
				os_atomic_add(&gSkippedBytes, (uint64_t) bytes, relaxed);
				continue;
			}
			memcpy(to + cx0, src, bytes);
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				for (uint32_t c = first; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			for (uint32_t i = 0, n = (uint32_t) (cx1 - cx0); i < n; i++) {
				uint32_t c = column[i], w = weights[i], a = from[c];

				out[i] = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);
			}
		} else {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = from[fColumn[x]];
			}
		}
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		int32_t rows, y0, y1;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		/* share index + 1 of fThreads (the presenter takes share 0) */
		blend = fb->fHelperBlend[index];
		if (gSteal != 0) {
			const int32_t chunk = 16;
			int32_t at;

			while ((at = (int32_t)(os_atomic_add(&gRowCursor, (uint32_t)chunk, relaxed) - (uint32_t)chunk)) < job->py1) {
				int32_t end = at + chunk;

				if (end > job->py1) end = job->py1;
				if (at < job->py0) at = job->py0;
				if (end > at) fb->drawRows(job, at, end, blend);
			}
		} else {
			rows = job->py1 - job->py0;
			y0 = job->py0 + (int32_t) ((int64_t) rows * (index + 1) / fb->fThreads);
			y1 = job->py0 + (int32_t) ((int64_t) rows * (index + 2) / fb->fThreads);
			fb->drawRows(job, y0, y1, blend);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
/*
 * drawLayer() for macos_landscape=1: the display (fWidth x fHeight, landscape) is the panel turned a
 * quarter turn, the phone's top to the left -- display x runs down the panel, display y from the
 * panel's right edge to its left: panel (px, py) shows display (py * fWidth / fPanelHeight,
 * (fPanelWidth - 1 - px) * fHeight / fPanelWidth). Nearest pixel. A panel row is one display column,
 * so the surface is read down its columns; fColumn holds, for every panel column, the surface row.
 */
void
IOMobileFramebuffer::drawLayerTurned(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	const uint8_t * pixels = s->pixels();
	uint32_t stride = s->info.bytesPerRow;
	int32_t px0, px1, py0, py1;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the display rectangle on the panel, kept on it */
	py0 = (int32_t) ((int64_t) dx * fPanelHeight / fWidth);
	py1 = (int32_t) ((int64_t) (dx + dw) * fPanelHeight / fWidth);
	px0 = (int32_t) fPanelWidth - (int32_t) ((int64_t) (dy + dh) * fPanelWidth / fHeight);
	px1 = (int32_t) fPanelWidth - (int32_t) ((int64_t) dy * fPanelWidth / fHeight);
	py0 = py0 < 0 ? 0 : py0;
	py1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	px0 = px0 < 0 ? 0 : px0;
	px1 = px1 > (int32_t) fPanelWidth ? (int32_t) fPanelWidth : px1;
	if (px1 <= px0 || py1 <= py0) {
		return;
	}
	for (int32_t x = px0; x < px1; x++) {
		int64_t y = (int64_t) (fPanelWidth - 1 - (uint32_t) x) * fHeight / fPanelWidth - dy;   /* in the layer */
		int64_t row = sy + y * sh / dh;

		fColumn[x] = (uint32_t) (row < sy ? sy : row >= sy + sh ? sy + sh - 1 : row);
	}
	for (int32_t y = py0; y < py1; y++) {
		int64_t x = (int64_t) y * fWidth / fPanelHeight - dx;
		int64_t column = sx + x * sw / dw;
		const uint8_t * from;
		uint32_t * to = (uint32_t *) (fBase + (size_t) y * fRowBytes);

		column = column < sx ? sx : column >= sx + sw ? sx + sw - 1 : column;
		from = pixels + (size_t) column * 4;
		for (int32_t px = px0; px < px1; px++) {
			to[px] = *(const uint32_t *) (from + (size_t) fColumn[px] * stride);
		}
	}
}

void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = gFilter != 0;
	RowJob job;

	if (fTurned) {
		drawLayerTurned(s, src, dst);
		return;
	}

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the rectangle on the panel */
	if (gCrop && sx == 0 && sy == 0 && sw == (int32_t) s->info.width && sh == (int32_t) s->info.height &&
	    dx <= 0 && dy <= 0 && dx + dw >= fWidth && dy + dh >= fHeight &&
	    sw >= (int32_t) fPanelWidth && sh >= (int32_t) fPanelHeight &&
	    sw - (int32_t) fPanelWidth <= 64 && sh - (int32_t) fPanelHeight <= 64) {
		static bool logged;
		int32_t left = (sw - (int32_t) fPanelWidth) / 2, top = (sh - (int32_t) fPanelHeight) / 2;

		px0 = sx - left;
		py0 = sy - top;
		px1 = px0 + sw;
		py1 = py0 + sh;
		if (!logged) {
			logged = true;
			IOLog("MiniIOMobileFramebuffer: fb_crop=1: the middle %ux%u of a %dx%d picture, pixel for pixel "
			    "(%d columns and %d rows cropped)\n", fPanelWidth, fPanelHeight, sw, sh, left, top);
		}
	} else if (gPictureFit && fWidth >= fPanelWidth && fHeight >= fPanelHeight) {
		int32_t left = (int32_t) (fWidth - fPanelWidth) / 2, top = (int32_t) (fHeight - fPanelHeight) / 2;

		px0 = dx - left;
		py0 = dy - top;
		px1 = dx + dw - left;
		py1 = dy + dh - top;
	} else {
		px0 = (int32_t) ((int64_t) dx * fPanelWidth / fWidth);
		py0 = (int32_t) ((int64_t) dy * fPanelHeight / fHeight);
		px1 = (int32_t) ((int64_t) (dx + dw) * fPanelWidth / fWidth);
		py1 = (int32_t) ((int64_t) (dy + dh) * fPanelHeight / fHeight);
	}
	if (px1 <= px0 || py1 <= py0) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			if (fHelperBlend[i] == NULL && fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
		}
		if (fBlendRow == NULL) {
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && cx1 > cx0;   /* (clipped to the panel in drawRows) */
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, py0, py1, fBlendRow);
		return;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	os_atomic_store(&gRowCursor, (uint32_t)py0, relaxed);
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	if (gSteal != 0) {
		const int32_t chunk = 16;
		int32_t at;

		while ((at = (int32_t)(os_atomic_add(&gRowCursor, (uint32_t)chunk, relaxed) - (uint32_t)chunk)) < py1) {
			int32_t end = at + chunk;

			if (end > py1) end = py1;
			if (at < py0) at = py0;
			if (end > at) drawRows(&job, at, end, fBlendRow);
		}
	} else {
		drawRows(&job, py0, py0 + (int32_t) ((int64_t) (py1 - py0) / fThreads), fBlendRow);
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

/* The bucket of a time in microseconds: under 0.5, 1, 2, 4, 8 ms, and longer (6). */
static unsigned
timeBucket(uint32_t us)
{
	static const uint32_t limits[] = { 500, 1000, 2000, 4000, 8000 };

	for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
		if (us < limits[i]) {
			return i;
		}
	}
	return sizeof(limits) / sizeof(limits[0]);
}

/*
 * One frame's three times, for the five-second line (fb_budget=0: not called). `intervalUs` is 0 for
 * the first frame after a pause or the driver's start: it has no frame before it to be late after.
 * Called with fLock held.
 */
void
IOMobileFramebuffer::frameBudget(uint32_t intervalUs, uint32_t fenceUs, uint32_t copyUs)
{
	bool fenceLong = fenceUs > FENCE_LONG_US;
	bool copyLong = copyUs > COPY_LONG_US;

	fBudgetFence[timeBucket(fenceUs)]++;
	fBudgetCopy[timeBucket(copyUs)]++;
	fBudgetFenceLongest = fenceUs > fBudgetFenceLongest ? fenceUs : fBudgetFenceLongest;
	fBudgetCopyLongest = copyUs > fBudgetCopyLongest ? copyUs : fBudgetCopyLongest;
	if (intervalUs == 0) {
		return;
	}
	fBudgetFrames++;
	if (intervalUs > FRAME_LATE_US) {
		fBudgetLate++;
		fBudgetLateFence += fenceLong;
		fBudgetLateCopy += copyLong;
		fBudgetLateNeither += !fenceLong && !copyLong;
	}
}

/*
 * What the last five seconds' late frames were waiting for. The line to read first when a display
 * that should run at 120 runs at 60: "of those %u neither" counts the frames that nothing in this
 * driver and nothing in the GPU held up -- the window server simply did not ask for them on time.
 */
void
IOMobileFramebuffer::reportFrameBudget(void)
{
	const uint32_t * f = fBudgetFence;
	const uint32_t * c = fBudgetCopy;

	if (gBudget == 0 || fBudgetFrames == 0) {
		return;
	}
	IOLog("MiniIOMobileFramebuffer: the frames that came late: %u of %u over %u ms; of those, %u waited over %u ms for "
	    "the GPU's fence, %u spent over %u ms in the copy, %u neither\n", fBudgetLate, fBudgetFrames, FRAME_LATE_US / 1000,
	    fBudgetLateFence, FENCE_LONG_US / 1000, fBudgetLateCopy, COPY_LONG_US / 1000, fBudgetLateNeither);
	IOLog("MiniIOMobileFramebuffer: the fence wait: %u %u %u %u %u %u frames under 0.5/1/2/4/8 ms and longer (the longest "
	    "%u us); the copy: %u %u %u %u %u %u (the longest %u us); the surfaces' own fences: %llu us a frame\n", f[0], f[1],
	    f[2], f[3], f[4], f[5], fBudgetFenceLongest, c[0], c[1], c[2], c[3], c[4], c[5], fBudgetCopyLongest,
	    fStatFrames != 0 ? fStatSurfaceWait / fStatFrames / NSEC_PER_USEC : 0);
	bzero(fBudgetFence, sizeof(fBudgetFence));
	bzero(fBudgetCopy, sizeof(fBudgetCopy));
	fBudgetFrames = fBudgetLate = fBudgetLateFence = fBudgetLateCopy = fBudgetLateNeither = 0;
	fBudgetFenceLongest = fBudgetCopyLongest = 0;
	fStatSurfaceWait = 0;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
	}
	/*
	 * The GPU's last submission as of this swap: the frame is presented no sooner than that, whatever
	 * the submission named. Taken here, in SwapEnd's own order with the submissions of the program that
	 * made the frame, and not later on the presenter's thread, where a submission of the next frame
	 * would be in it too.
	 */
	{
		uint32_t fence = MiniIOSurfaceFenceNow();
		if (gSurfaceFenceOnly != 0 && fSwapSurfaces[slot][0] != NULL &&
		    MiniIOSurfaceFence(fSwapSurfaces[slot][0]) != 0) {
			fence = 0;
		}
		fSwapFence[slot] = fence;
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS];

	for (;;) {
		uint32_t swapFence;

		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
		}
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		swapFence = fSwapFence[fSwapFirst];
		IOLockUnlock(fSwapLock);
		show(swap, surfaces, swapFence);
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
			}
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

/* The swap at the head of the queue is the presenter's own now: the one after it may be handed over. */
void
IOMobileFramebuffer::swapTaken(void)
{
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces, uint32_t swapFence)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, drawn;
	uint32_t layers = 0;
	MiniIOSurface * recorded = NULL;
	uint32_t fenceUs = 0, copyUs = 0, intervalUs = 0;
	bool gpuWaited = swapFence != 0;        /* (macos_gpu_hw=1: a frame of the GPU's, to start at a frame start) */
	bool early = gEarly != 0;
	bool report;

	if (!displayIsOn()) {
		/* (fb_off_quiet=1: nothing is copied for a display that is dark) */
		if (fScanoutShown != NULL) {
			vayu_mdp_unscanout();
			fScanoutShown->release();
			fScanoutShown = NULL;
		}
		os_atomic_inc(&gOffSkippedFrames, relaxed);
		swapTaken();
		return;
	}
	if (early) {
		/* (fb_early=1: SwapEnd is not held behind the waits below) */
		swapTaken();
	}
	if (hakios_macos_abi != 0) {
		/* what the lab's macOS runs were read by: is anybody drawing the surfaces the window server shows? */
		static uint32_t nlog;

		for (unsigned layer = 0; nlog < 6 && layer < SWAP_LAYERS; layer++) {
			MiniIOSurface * sp = surfaces[layer];

			if (sp != NULL) {
				IOLog("MiniIOMobileFramebuffer: show: swap %u layer %u surface %u drawn %u holders %u %ux%u rb %u\n",
				    swapWord(swap, SWAP_ID), layer, sp->sid, sp->drawn, sp->holders, sp->info.width,
				    sp->info.height, sp->info.bytesPerRow);
			}
		}
		nlog++;
	}
	if (gSwapWatch) {
		static bool published;

		if (!published) {
			published = true;
			setProperty("hakiosSwapSeen", kOSBooleanTrue);
			IOLog("MiniIOMobileFramebuffer: swap_watch: first frame presented, property set\n");
		}
	}
	if (gFBTest) {
		static uint32_t frames;

		if (!early) {
			swapTaken();
		}
		for (uint32_t y = 0; y < fPanelHeight; y++) {
			uint32_t * to = (uint32_t *) (fBase + (size_t) y * fRowBytes);

			for (uint32_t x = 0; x < fPanelWidth; x++) {
				to[x] = (((x / 64) ^ (y / 64)) & 1) ? 0xffff0000u : 0xff00ff00u;
			}
		}
		if ((frames++ % 60) == 0) {
			IOLog("MiniIOMobileFramebuffer: fb_test: checkerboard into the panel, swap %u\n", swapWord(swap, SWAP_ID));
		}
		return;
	}

	/*
	 * The swap's own fence first: the GPU's last submission when the swap came in. A frame is not to be
	 * copied before the core has finished what the program that made it had given the core by then --
	 * whether the submission named the surface or not (MiniIOSurfaceFenceNow). Then, surface by surface,
	 * the fence of the last submission that named that surface, which is the longer wait of the two when
	 * a frame was drawn in more than one submission.
	 */
	if (swapFence != 0) {
		uint64_t fenceBegan = mach_absolute_time(), fenceDone;
		bool done = MiniIOSurfaceFenceDone(swapFence, gSwapFenceMs);

		fenceDone = mach_absolute_time();
		fStatSwapWait += fenceDone - fenceBegan;
		fenceUs = (uint32_t) micros(fenceDone - fenceBegan);
		if (!done) {
			fStatSwapFenceLate++;
			if (fStatSwapFenceLate <= 4) {
				IOLog("MiniIOMobileFramebuffer: swap %u: submission %u, the GPU's last when it came, is not done "
				    "after %u ms; the frame is copied as it is\n", swapWord(swap, SWAP_ID), swapFence, gSwapFenceMs);
			}
		}
	}
	fStatSwapFence += swapFence != 0;       /* (how many swaps had a GPU fence at all: 0 = the GPU draws none of this) */
	{
		uint64_t surfacesBegan = mach_absolute_time();

		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] == NULL) continue;
			if (gSurfaceWaitL0 != 0 && layer != 0) continue;
			if (MiniIOSurfaceFence(surfaces[layer]) != 0) {
				gpuWaited = true;
			}
			if (!MiniIOSurfaceDrawn(surfaces[layer], gSurfaceWaitMs)) {
				IOLog("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; shown as it is\n",
				    swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), gSurfaceWaitMs);
			}
		}
		fStatSurfaceWait += mach_absolute_time() - surfacesBegan;
	}
	fStatWaiting += mach_absolute_time() - began;
	if (gSurfTest) {
		static uint32_t frames;

		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			MiniIOSurface * sp = surfaces[layer];

			if (sp == NULL || sp->info.bytesPerElement != 4 || sp->info.planeCount != 0) {
				continue;
			}
			for (uint32_t y = 0; y < sp->info.height; y++) {
				uint32_t * row = (uint32_t *) (sp->pixels() + (size_t) y * sp->info.bytesPerRow);

				for (uint32_t x = 0; x < sp->info.width; x++) {
					row[x] = (((x / 64) ^ (y / 64)) & 1) ? 0xffff0000u : 0xff00ff00u;
				}
			}
			if ((frames % 30) == 0) {
				IOLog("MiniIOMobileFramebuffer: surf_test: painted surface %u (%ux%u, rb %u)\n",
				    sp->sid, sp->info.width, sp->info.height, sp->info.bytesPerRow);
			}
		}
		frames++;
	}
	began = ready = mach_absolute_time();
	/* fb_zero: one surface of the scanout pool, the whole of it, in layer 0 alone */
	uint64_t zero_phys = 0;
	uint32_t zero_stride = 0;
	bool zero = gFbZero && surfaces[0] != NULL && swapWord(swap, SWAP_SURFACE(1)) == 0 && swapWord(swap, SWAP_SURFACE(2)) == 0 &&
	    swapWord(swap, SWAP_SURFACE(3)) == 0 && surfaces[0]->info.width == fZeroWidth && surfaces[0]->info.height == fZeroHeight &&
	    MiniIOSurfaceScanout(surfaces[0], &zero_phys, &zero_stride);
	uint64_t (*panel_next)(uint64_t) = os_atomic_load(&hakios_vsync_next, acquire);

	uint64_t (*panel_frame)(void) = os_atomic_load(&hakios_vsync_frame, acquire);
	uint64_t panel_period = panel_frame != NULL ? panel_frame() : 0, panel_beat = 0;
	uint64_t diffBefore = fDiffPixels;      /* (fb_diff: what this frame's layers change, if anything) */

	/*
	 * vayu_fps_fix2: every copy starts as the panel starts a frame -- the phase of fb_beat=2 below,
	 * without fb_beat=2 on the command line -- because that is the one phase at which the copy cannot
	 * be overtaken by the scan-out. `fb_beat=0` still says "do not wait".
	 */
	uint32_t onBeat = gFpsFix2 != 0 && gOnTheBeat != 0 && gFpsFix2NoBeat == 0 ? 2 : gOnTheBeat;

	if (zero) {
		/* (no beat to wait for: the flush is taken at the panel's next frame start by itself) */
	} else if ((onBeat || macosGpuHw()) && panel_next != NULL && panel_period != 0 && (panel_beat = panel_next(began)) != 0) {
		/*
		 * The copy starts as the panel starts a frame when that is less than half a frame away; later
		 * than that it starts at once (a late frame is not held back a whole refresh, which would halve
		 * the rate when drawing takes most of a frame).
		 *
		 * macos_gpu_hw=1 and the frame is the GPU's (gpuWaited: the waits above were not for nothing): the
		 * copy always waits for the next frame start. That wait ended microseconds ago (the core's own
		 * interrupt, bsd/dev/vayu_adreno.c vayu_gpu_wait_tick), so the frame is whole on the glass; starting
		 * it mid-frame for the sake of the half-frame rule is what cuts a GPU-drawn frame in two.
		 */
		if (onBeat >= 2 || (macosGpuHw() && gpuWaited) || panel_beat - began < panel_period / 2) {
			/*
			 * fb_beat=2: every copy starts as the panel starts a frame, which is the one phase at
			 * which the copy can never be overtaken by the scan-out: the copy writes a row in
			 * 0.44 us, the scan-out reads it 3.47 us later, so the whole new frame is on the glass
			 * and nothing is torn. It costs up to one refresh of latency (8.33 ms) -- what fb_beat=1
			 * trades away for a copy that starts in the middle of a frame and cuts it in two.
			 */
			clock_delay_until(panel_beat);
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		} else {
			fStatMidFrame++;
		}
		fBeat = panel_beat;
	} else if (onBeat || macosGpuHw()) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/* its turn has come: the swap after it may be handed over (fb_early=1: it was, before the waits) */
	if (!early) {
		swapTaken();
	}
	IOLockLock(fLock);
	if (fLastFrame != 0) {
		uint64_t gap;

		absolutetime_to_nanoseconds(began - fLastFrame, &gap);
		intervalUs = (uint32_t) (gap / NSEC_PER_USEC);
		nanos = gap / NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics) {
				if (fScanoutShown != NULL) {
					vayu_mdp_unscanout();   /* (the black goes into the boot framebuffer: VIG0 must show it) */
					fScanoutShown->release();
					fScanoutShown = NULL;
				}
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					bzero(fBase + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if (zero && layer == 0) {
			if (!fGraphics) {
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			if (vayu_mdp_scanout(zero_phys, zero_stride, (fZeroWidth - fPanelWidth) / 2, (fZeroHeight - fPanelHeight) / 2)) {
				MiniIOSurface * was = fScanoutShown;

				s->retain();
				fScanoutShown = s;      /* held while VIG0 fetches it */
				if (was != NULL) {
					was->release(); /* (the flush is taken: VIG0 no longer reads it) */
				}
				if (fScanoutFlips++ == 0) {
					IOLog("MiniIOMobileFramebuffer: fb_zero: surface %u flipped onto the panel, no copy (phys 0x%llx, %u a row, "
					    "the centre %ux%u of %ux%u)\n", sid, zero_phys, zero_stride, fPanelWidth, fPanelHeight, fZeroWidth,
					    fZeroHeight);
				}
				continue;
			}
			if (fScanoutFails++ < 4) {
				IOLog("MiniIOMobileFramebuffer: fb_zero: the flip to surface %u was not taken; copied instead\n", sid);
			}
		}
		if (fScanoutShown != NULL) {
			vayu_mdp_unscanout();   /* VIG0 back on the boot framebuffer before it is drawn into */
			fScanoutShown->release();
			fScanoutShown = NULL;
		}
		if (gFbZero) {
			fScanoutCopies++;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			uint32_t drawnBefore = MiniIOSurfaceFence(s);
			uint32_t seedBefore = s->shared()->seed;

			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			if (gDup != 0 && layer == 0) {
				const uint32_t * pixels = (const uint32_t *) s->pixels();
				uint32_t stride = s->info.bytesPerRow / 4;
				uint64_t hash = 0xcbf29ce484222325ULL;

				for (uint32_t y = 0; y < s->info.height; y += 32) {
					for (uint32_t x = 0; x < s->info.width; x += 16) {
						hash = (hash ^ pixels[(size_t) y * stride + x]) * 0x100000001b3ULL;
					}
				}
				fDupFrames++;
				if (fDupValid && hash == fDupHash) {
					fDupSame++;
				}
				fDupHash = hash;
				fDupValid = true;
			}
			if (gGpuRead != 0) {
				/*
				 * The core wrote these pixels; this processor's cache may hold the frame before them.
				 * Asked for with fb_gpu_read=1: it costs 1 to 2 ms of a frame (MiniIOSurfaceToCpu).
				 */
				MiniIOSurfaceToCpu(s);
				fStatToCpu++;
			}
			bool stats = false;

			if (gSwapStats != 0 && layer == 0) {
				static uint32_t statSwaps;

				statSwaps++;
				stats = statSwaps <= gSwapStats || (statSwaps % 64) == 0;
			}
			if (stats) {
				swapStats("copy", swapWord(swap, SWAP_ID), sid, (const uint32_t *) s->pixels(), s->info.width,
				    s->info.height, s->info.bytesPerRow / 4);
			}
			drawLayer(s, src, dst);
			if (stats && gGpuRead == 0) {
				MiniIOSurfaceToCpu(s);
				swapStats("mem", swapWord(swap, SWAP_ID), sid, (const uint32_t *) s->pixels(), s->info.width,
				    s->info.height, s->info.bytesPerRow / 4);
			}
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
			}
			/*
			 * Was the surface being drawn into while it was copied? The seed changes when somebody locks it
			 * to write (MiniIOSurface.cpp), and the window server does that for every frame it draws: a seed
			 * taken before the copy and another value after it says the frame that was copied is part of the
			 * next one -- work of the processor's, which no fence of the GPU's covers (TEST5Q drew without
			 * the GPU: R6).
			 */
			if (s->shared()->seed != seedBefore) {
				fStatSeedChanged++;
				if (fStatSeedChanged <= 4) {
					IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u was locked for drawing while it "
					    "was copied (seed %u -> %u): the frame is part of the next\n", swapWord(swap, SWAP_ID), layer,
					    sid, seedBefore, s->shared()->seed);
				}
			}
			/*
			 * Was the surface given to the GPU again while it was copied? Then this frame is part of the
			 * next one: the swap came before the GPU had been given all of the frame, and the copy read
			 * pixels that were being drawn over. Says how a frame with parts of it missing happens --
			 * with the frame's surface, which is the one that matters (tools/latency.py, R6).
			 */
			if (MiniIOSurfaceRedrawn(s, drawnBefore)) {
				fStatRedrawn++;
				if (fStatRedrawn <= 4) {
					IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u was given to the GPU again "
					    "while it was copied (submission %u came after %u): the frame is part of the next\n",
					    swapWord(swap, SWAP_ID), layer, sid, MiniIOSurfaceFence(s), drawnBefore);
				}
			}
		}
	}
	if (fDiff) {
		/*
		 * The whole picture of this frame against the one before: not one pixel different means the
		 * window server handed the same picture again -- a 120 Hz stream of 60 different pictures.
		 */
		fDiffFrames++;
		if (fDiffPixels == diffBefore) {
			fDiffSame++;
		}
	}
	drawn = mach_absolute_time();
	os_atomic_store(&gFBLastFrameShown, drawn, relaxed);
	/* scroll120: the frame counters the once-a-second finger line reads */
	{
		uint64_t previous = gPrevFrameAbs;

		if (previous != 0 && drawn > previous) {
			uint64_t gap = drawn - previous;

			if (gap > gMaxFrameGapAbs) {
				gMaxFrameGapAbs = gap;
			}
		}
		gPrevFrameAbs = drawn;
		os_atomic_inc(&gFramesShownTotal, relaxed);
		if (gMacGpuHw != 0 && gpuWaited) {
			gGPUFencedFrames++;
		}
	}
	copyUs = (uint32_t) micros(drawn - began);
	if (gBudget != 0) {
		frameBudget(intervalUs, fenceUs, copyUs);
	}
	if (recorded != NULL) {
		record(recorded);
	}
	fSwapsShown++;
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu\n", swapWord(swap, SWAP_ID), micros(ready), micros(shown),
		    micros(drawn));
	}
	if (layers != fLayersShown) {
		IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	gFBDrawAbs = (gFBDrawAbs * 7 + (mach_absolute_time() - began)) / 8;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= (gS5Fps >= 100 && gS5Fps <= 5000 ? (uint64_t)gS5Fps * NSEC_PER_MSEC : 5 * NSEC_PER_SEC)) {
		uint64_t drawing, waiting, beat;
		unsigned different;
		const bool s5 = gS5Fps >= 100 && gS5Fps <= 5000;
		uint32_t told = (s5 || gFb120 != 0) ? os_atomic_xchg(&gVSyncsTold, 0, relaxed) : 0;
		uint32_t synthesized = 0, synth_down = 0, screened = 0, screen_down = 0;

		if (s5) {
			hakios_touch_synthetic(&synthesized, &synth_down);
			/* S8: the screen's own driver (bsd/dev/vayu_nvt.c), so a real finger's scroll reads
			 * the same way the self-test's synthetic one did. */
			hakios_touch_driver(&screened, &screen_down);
		}

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate);
		/*
		 * The frame-rate window (boot-arg s5_fps; one second and on by default since S8): one line
		 * with the answer, right after the line it is made of. `finger` is 1 while a synthetic
		 * finger is down, and `synthetic samples` is what the swipe posted in this window: 0 there
		 * with a finger down means the swipe's writer is not being read (nothing in backboardd's
		 * input thread), not that the window is idle. `screen samples`/`screen finger` are the same
		 * two numbers for the screen's own driver: a real finger.
		 */
		if (s5) {
			IOLog("MiniIOMobileFramebuffer: S5FPS: %llu ms: %u frames (%llu a second), %u refreshes told (%u a second), "
			    "mode %u Hz (fb_hz %u, fb_120 %u, every %u panel frame), %u synthetic touch samples, finger %u, "
			    "%u screen touch samples, screen finger %u; "
			    "%u waited for the frame before, %u came a refresh late, %u of %u late waited for neither the GPU's "
			    "fence nor the copy\n", nanos / NSEC_PER_MSEC, fStatFrames, fStatFrames * NSEC_PER_SEC / nanos, told,
			    (uint32_t)((uint64_t)told * NSEC_PER_SEC / nanos), refreshHz(), gRefreshHz, gFb120,
			    gFb120 != 0 ? 1u : (gVsyncDivisor != 0 ? gVsyncDivisor : gFBDivisor), synthesized, synth_down,
			    screened, screen_down,
			    fStatHeld, fStatSwapsLate, fBudgetLateNeither, fBudgetFrames);
		}
		/*
		 * The scroll line (boot-arg fbfps; on by default): only in a window in which a finger was
		 * moving -- the screen's driver's (a real finger) or a program's (the self-test's synthetic
		 * one) -- so a boot that is idle does not print it. Frames a second beside samples a second
		 * is the whole chain of a scroll in one line (see gFbfps).
		 */
		if (s5 && gFbfps != 0 && (screened > 0 || screen_down != 0 || synthesized > 0 || synth_down != 0)) {
			uint64_t fenceWait = fStatSwapWait;
			uint32_t rowsNow[3], mhzNow[3];
			int32_t row0, row1, row2;

			absolutetime_to_nanoseconds(fenceWait, &fenceWait);
			vayu_cpufreq_rows(rowsNow, mhzNow);
			row0 = rowsNow[0] == UINT32_MAX ? -1 : (int32_t) rowsNow[0];
			row1 = rowsNow[1] == UINT32_MAX ? -1 : (int32_t) rowsNow[1];
			row2 = rowsNow[2] == UINT32_MAX ? -1 : (int32_t) rowsNow[2];
			IOLog("MiniIOMobileFramebuffer: fbfps: scroll %llu ms: %u frames (%llu a second), %u screen touch samples "
			    "(%u a second), screen finger %u, %u synthetic touch samples, synthetic finger %u, %u refreshes told "
			    "(%u a second), mode %u Hz; %llu us a frame in the copy, %llu us waiting for the GPU's fence (%u swaps "
			    "with one), %u waited for the frame before, %u came a refresh late, the longest gap %u ms, "
			    "cpufreq rows %d/%d/%d at %u/%u/%u MHz\n", nanos / NSEC_PER_MSEC,
			    fStatFrames, fStatFrames * NSEC_PER_SEC / nanos, screened,
			    (uint32_t) ((uint64_t) screened * NSEC_PER_SEC / nanos), screen_down, synthesized, synth_down, told,
			    (uint32_t) ((uint64_t) told * NSEC_PER_SEC / nanos), refreshHz(),
			    fStatFrames != 0 ? drawing / fStatFrames / NSEC_PER_USEC : 0,
			    fStatSwapFence != 0 ? fenceWait / fStatSwapFence / NSEC_PER_USEC : 0, fStatSwapFence, fStatHeld,
			    fStatSwapsLate, (uint32_t) (fFrameLongest / NSEC_PER_MSEC), row0, row1, row2,
			    mhzNow[0], mhzNow[1], mhzNow[2]);
		}
		/*
		 * The fences of the frames: how many swaps came with a GPU submission to wait for at all (0: the
		 * GPU is not in the drawing of what is on the screen, and neither the idle vote nor a fence can
		 * be the reason a frame came out blank), and how many were copied while the core was given the
		 * same surface again (the frame was then copied before it was finished: R6).
		 */
		{
			uint64_t swapWait;

			absolutetime_to_nanoseconds(fStatSwapWait, &swapWait);
			IOLog("MiniIOMobileFramebuffer: fences: %u swaps came with a submission of the GPU's (the last was waited for: "
			    "%llu us of %u, %u of them %u ms or more); %u surfaces were given to the GPU again while they were copied; "
			    "%u were locked for drawing while they were copied; %u were taken into the processor's view before the copy "
			    "(fb_gpu_read)\n", fStatSwapFence, swapWait / NSEC_PER_USEC, fStatSwapFence, fStatSwapFenceLate, gSwapFenceMs,
			    fStatRedrawn, fStatSeedChanged, fStatToCpu);
			fStatSwapWait = 0;
		}
		fStatSwapFence = fStatSwapFenceLate = fStatRedrawn = fStatSeedChanged = fStatToCpu = 0;
		if (gFb120 != 0) {
			/*
			 * Whether the compositor is on this driver's clock at all: refreshes told to user space.
			 * A window server that takes them asks every panel frame (120 a second); one on its own
			 * timer never does, and this reads 0. With macos_display_fix the second half of the line
			 * says where the beat comes from: the panel's own frame counter, or a timer.
			 */
			uint64_t (*panel_frame)(void) = os_atomic_load(&hakios_vsync_frame, acquire);

			IOLog("MiniIOMobileFramebuffer: fb_120: %u refreshes told to user space in %llu ms (%u a second)%s%s\n",
			    told, nanos / NSEC_PER_MSEC, (uint32_t) ((uint64_t) told * NSEC_PER_SEC / nanos),
			    told == 0 ? ": nobody is listening, the compositor is on its own clock" : "",
			    panel_frame != NULL ? "; the beat is the panel's own frame counter (macos_display_fix)" :
			    macosDisplayFix() ? "; the beat is a timer's (the panel's timing was not armed)" : "");
		}
		if (gFbZero) {
			uint32_t slots = 0, used = 0;

			MiniIOSurfacePoolInfo(&slots, &used);
			IOLog("MiniIOMobileFramebuffer: fb_zero: %u frames flipped, %u copied, %u flips not taken (so far); pool %u of %u slots "
			    "in use\n", fScanoutFlips, fScanoutCopies, fScanoutFails, used, slots);
		}
		fStatSwapsLate = 0;
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/*
			 * How many display surfaces the bottom layer came in: two says double buffering, and then a
			 * frame the driver (or the GPU) is still holding is one the window server cannot draw into --
			 * the pipeline's latency, not its throughput, is what the frame rate is then made of.
			 */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in %u%s different surfaces%s; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", different, different == 8 ? " (or more)" : "",
			    different == 8 ? " -- none twice" : "", made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		if (fStatMidFrame + fStatOnBeat != 0) {
			/* (only when the panel's timing is what the copy waits for: nothing to say on a plain boot) */
			IOLog("MiniIOMobileFramebuffer: tear: %u of %u frames started in the middle of a panel frame (the copy cut "
			    "the scan-out in two), %u waited for the frame's start\n", fStatMidFrame, fStatMidFrame + fStatOnBeat,
			    fStatOnBeat);
		}
		fStatHeld = fStatLost = fStatOnBeat = fStatMidFrame = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		reportFrameBudget();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			IOLog("MiniIOMobileFramebuffer: fb_diff: %llu of %llu frames changed no pixel at all (%llu a second "
			    "of %llu): the same picture handed over again\n", fDiffSame, fDiffFrames,
			    fDiffFrames != 0 ? fDiffSame * NSEC_PER_SEC / nanos : 0,
			    fDiffFrames != 0 ? fDiffFrames * NSEC_PER_SEC / nanos : 0);
			fDiffFrames = fDiffSame = 0;
			fDiffPixels = 0;
		}
		if (gDup != 0) {
			IOLog("MiniIOMobileFramebuffer: fb_dup: %llu of %llu frames were the same picture as the one before "
			    "(%llu a second different of %llu a second): the window server handed the picture again\n",
			    fDupSame, fDupFrames, fDupFrames != 0 ? (fDupFrames - fDupSame) * NSEC_PER_SEC / nanos : 0,
			    fDupFrames != 0 ? fDupFrames * NSEC_PER_SEC / nanos : 0);
			fDupFrames = fDupSame = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	uint64_t                fVSyncPeriod;           /* interval to next refresh */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethodInner(uint32_t selector, IOExternalMethodArguments * args);
	bool macosMethod(uint32_t selector, IOExternalMethodArguments * args, IOReturn * result);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

/*
 * What the brightness system (backboardd's CoreBrightness) sets on the framebuffer. IOService's own
 * setProperties refuses everything, so until now each of these was turned away without a word. On an
 * iPhone "DisplayBrightnessFactor" (CoreBrightness: ...FactorZero, ...FactorWithFade) goes to 0 when the
 * display is to be dark and back up when it is lit: with a backlight driver (hakios_display_power) that
 * switches it. Every key is kept as a property and logged (the first 200 sets; brightness-factor changes
 * always), so the run shows what the slider sends.
 */
static unsigned gFBPropsLogged;
static int64_t gFBFactor = -1;

static void
fbLogProperty(const char * who, const OSSymbol * key, OSObject * value)
{
	OSNumber * number = OSDynamicCast(OSNumber, value);
	OSData * data = OSDynamicCast(OSData, value);

	if (number != NULL) {
		IOLog("MiniIOMobileFramebuffer: %s sets %s = %llu (%#llx)\n", who, key->getCStringNoCopy(),
		    number->unsigned64BitValue(), number->unsigned64BitValue());
	} else if (value == kOSBooleanTrue || value == kOSBooleanFalse) {
		IOLog("MiniIOMobileFramebuffer: %s sets %s = %s\n", who, key->getCStringNoCopy(), value == kOSBooleanTrue ? "true" : "false");
	} else if (data != NULL) {
		IOLog("MiniIOMobileFramebuffer: %s sets %s = data of %u bytes\n", who, key->getCStringNoCopy(), data->getLength());
	} else {
		IOLog("MiniIOMobileFramebuffer: %s sets %s = a %s\n", who, key->getCStringNoCopy(),
		    value != NULL ? value->getMetaClass()->getClassName() : "NULL");
	}
}

IOReturn
IOMobileFramebuffer::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator * keys;
	OSObject * next;
	char who[32] = "?";

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	keys = OSCollectionIterator::withCollection(dict);
	if (keys == NULL) {
		return kIOReturnNoMemory;
	}
	proc_selfname(who, sizeof(who));
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);
		OSObject * value = key != NULL ? dict->getObject(key) : NULL;
		OSNumber * number = OSDynamicCast(OSNumber, value);
		bool factor = key != NULL && key->isEqualTo("DisplayBrightnessFactor");

		if (key == NULL || value == NULL) {
			continue;
		}
		if (factor && number != NULL) {
			int64_t now = (int64_t)number->unsigned64BitValue();

			if ((now == 0) != (gFBFactor == 0) || gFBFactor < 0) {
				bool on = now != 0, done = hakios_display_ask(on);

				IOLog("MiniIOMobileFramebuffer: %s: DisplayBrightnessFactor %lld -> %lld: display %s%s\n", who, gFBFactor, now,
				    on ? "on" : "off", hakios_display_power == NULL ? " (no backlight driver)" : done ? "" : " (the backlight said no)");
			}
			gFBFactor = now;
		} else {
			if (gFBPropsLogged < 200) {
				gFBPropsLogged++;
				fbLogProperty(who, key, value);
			}
			if (macosWledSlider() && f44HandleDisplayBrightnessProp(who, key, value)) { /* F44_05_IOMFB_SETPROPS_WLED */
				continue;
			}
		}
		setProperty(key, value);
	}
	keys->release();
	return kIOReturnSuccess;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	if (hakios_macos_abi != 0) {
		/* asked of the connection by macOS's CoreDisplay (the lab's WindowServer runs) */
		OSNumber * n = OSNumber::withNumber(fOwner->fWidth, 32);

		if (n != NULL) {
			setProperty("canvas-width", n);
			n->release();
		}
		n = OSNumber::withNumber(fOwner->fHeight, 32);
		if (n != NULL) {
			setProperty("canvas-height", n);
			n->release();
		}
	}
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	uint64_t (*panel_next)(uint64_t) = os_atomic_load(&hakios_vsync_next, acquire);
	uint64_t (*panel_frame)(void) = os_atomic_load(&hakios_vsync_frame, acquire);

	if (panel_next != NULL && panel_frame != NULL && (period = panel_frame()) != 0) {
		/* the next frame start the panel itself will make; a quarter frame at least after the last one told */
		uint64_t next = panel_next(now);
		uint32_t div = gFb120 != 0 ? 1 : gVsyncDivisor;

		if (gFb120 != 0 && gFb120Idle != 0) {
			uint64_t limit, idle = hakios_touch_idle_abs();
			bool slow;

			nanoseconds_to_absolutetime((uint64_t)(gFb120IdleMs > 60000 ? 60000 : gFb120IdleMs) * NSEC_PER_MSEC, &limit);
			slow = idle > limit;
			if (slow != gFb120Slow) {
				gFb120Slow = slow;
				if (gFb120Changes++ < 40) {
					IOLog("MiniIOMobileFramebuffer: fb_120_idle: %s (%u changes)\n", slow ?
					    "nothing touched for a while: refreshes every 2nd panel frame (60 a second)" :
					    "touched: refreshes every panel frame (120 a second)", gFb120Changes);
				}
			}
			div = slow ? 2 : 1;
		}

		if (div == 0) {
			if (gFBDivisor == 1 && gFBDrawAbs * 10 > period * 6) {
				gFBDivisor = 2;
				IOLog("MiniIOMobileFramebuffer: the copy takes over 60%% of a panel frame: refreshes every 2nd frame\n");
			} else if (gFBDivisor == 2 && gFBDrawAbs * 100 < period * 45) {
				gFBDivisor = 1;
				IOLog("MiniIOMobileFramebuffer: the copy takes under 45%% of a panel frame: refreshes every frame\n");
			}
			div = gFBDivisor;
		}
		div = div < 1 ? 1 : div > 4 ? 4 : div;
		if (next != 0) {
			while (next < fVSyncTime + period * div - period / 4) {
				next += period;
			}
			fVSyncTime = next;
			thread_call_enter_delayed(fVSyncCall, fVSyncTime);
			return;
		}
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;
	bool send = false;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else if (!displayIsOn()) {
		/* (fb_off_quiet=1: the refresh is not told, and the timer is put off rather than spun) */
		os_atomic_inc(&gOffSkippedVSyncs, relaxed);
		nanoseconds_to_absolutetime(500 * NSEC_PER_MSEC, &fVSyncPeriod);
		fVSyncTime = mach_absolute_time() + fVSyncPeriod;
		armVSync();
	} else {
		fVSyncCount++;
		os_atomic_inc(&gVSyncsTold, relaxed);
		os_atomic_inc(&gVSyncsToldTotal, relaxed);
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		send = true;
		armVSync();
	}
	IOLockUnlock(fLock);
	if (send) {
		sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
	}
}

/*
 * macos_abi=1: the calls macOS 13.4 makes that are answered otherwise than iOS 16.5's (see the second enum
 * at the top). True when this was one of them, its answer in *result.
 */
bool
IOMobileFramebufferUserClient::macosMethod(uint32_t selector, IOExternalMethodArguments * args, IOReturn * result)
{
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	switch (selector) {
	case kFBMacMethodCopyLayerDisplayedSurface:     /* in: layer; out: a send right for the surface on the panel */
		if (args->scalarOutputCount < 1) {
			*result = kIOReturnBadArgument;
			return true;
		}
		s = fOwner->defaultSurface();
		out[0] = s != NULL ? MiniIOSurfaceMakeSendRight(fTask, s) : 0;
		args->scalarOutputCount = 1;
		*result = kIOReturnSuccess;
		return true;

	case kFBMethodGetDisplayArea:                   /* out: struct { u32 width, height } */
		if (args->structureOutputSize < 8 || args->structureOutput == NULL) {
			*result = kIOReturnBadArgument;
			return true;
		}
		if (gMacDisplayArea != 0 || gMacDisplayFix != 0) {
			/* (macos_display_area=1 / macos_display_fix) struct { float width, height } in inches: see gMacDisplayArea */
			uint32_t * area = (uint32_t *) args->structureOutput;

			area[0] = fOwner->fTurned ? kVayuPanelHeightIn : kVayuPanelWidthIn;
			area[1] = fOwner->fTurned ? kVayuPanelWidthIn : kVayuPanelHeightIn;
			args->structureOutputSize = 8;
			*result = kIOReturnSuccess;
			return true;
		}
		((uint32_t *) args->structureOutput)[0] = fOwner->fWidth;
		((uint32_t *) args->structureOutput)[1] = fOwner->fHeight;
		*result = kIOReturnSuccess;
		return true;

	case kFBMethodGetColorRemapMode:                /* out: mode, 0 = none */
		if (args->scalarOutputCount < 1) {
			*result = kIOReturnBadArgument;
			return true;
		}
		out[0] = 0;
		args->scalarOutputCount = 1;
		*result = kIOReturnSuccess;
		return true;

	case kFBMacMethodSetDebugFlags:
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		*result = kIOReturnSuccess;
		return true;

	case kFBMacMethodSetDisplayDevice:
	case kFBMacMethodEnableDisableVideoPowerSavings:
		*result = kIOReturnSuccess;
		return true;

	case kFBMethodSwapEnd: {
		/*
		 * macOS 13.4 sends 0x468 bytes (0x46c - 4): everything read of a swap is well inside that, so a
		 * request that reaches the last field read is taken, the rest of it zeros. Refusing the short
		 * request was why "swap_end returned error" and nothing reached the panel (the lab's 3a6940bf).
		 */
		uint32_t got = args->structureInputSize;
		uint8_t padded[SWAP_SIZE];

		if (args->structureInput == NULL || got >= SWAP_SIZE) {
			return false;                   /* (iOS's own answer) */
		}
		if (got < SWAP_LAYERS_CLEARED + 4) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, too short\n", got);
			*result = kIOReturnBadArgument;
			return true;
		}
		bzero(padded, sizeof(padded));
		memcpy(padded, args->structureInput, got);
		fOwner->present(padded);
		*result = kIOReturnSuccess;
		return true;
	}
	default:
		return false;
	}
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch __unused, OSObject * target __unused, void * reference __unused)
{
	IOReturn kr = externalMethodInner(selector, args);

	if (gWSTrace) {
		static uint32_t calls;

		calls++;
		IOLog("MiniIOMobileFramebuffer: ws trace %u: selector %u -> %#x (scalars %u in, %u out; structures %u in, %u out)\n",
		    calls, selector, kr, args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
		    args->structureOutputSize);
	}
	return kr;
}

IOReturn
IOMobileFramebufferUserClient::externalMethodInner(uint32_t selector, IOExternalMethodArguments * args)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;
	IOReturn macResult;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	if (hakios_macos_abi != 0 && macosMethod(selector, args, &macResult)) {
		return macResult;
	}
	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		/*
		 * (macos_display_fix) the panel's own dots per inch (392 across its 1080 pixels over 70 mm, 396 down its
		 * 2400 over 154) instead of the iPhone X's 458 scaled by the picture's width, which is what this display
		 * is not. macOS's WindowServer asks for it (selector 28 of its own table) beside the display's area.
		 */
		if (macosDisplayFix()) {
			out[0] = dotsPerInch(fOwner->fPanelWidth, kVayuPanelWidthMM);
		} else {
			out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		}
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodRequestPowerChange: {        /* in[0]: 0 = display off (backboardd's screen-off), else on */
		bool on = args->scalarInputCount < 1 || in[0] != 0;
		bool done = hakios_display_ask(on);

		os_atomic_store(&gDisplayOnFlag, on ? 1u : 0u, relaxed);   /* (fb_off_quiet=1 reads it) */
		vayu_display_power_state(on);           /* (nothing there without display_off_intf=1, touch_off_hz=N or wake_on_touch=1) */
		vayu_cpufreq_display(on);               /* (cpufreq_screen_off=1: only noted; see bsd/dev/vayu_cpufreq.c) */

		IOLog("MiniIOMobileFramebuffer: power change asked (scalars %u in [0x%llx 0x%llx]): display %s%s (off-saved %llu f / %llu vs)\n",
		    args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    on ? "on" : "off", hakios_display_power == NULL ? " (no backlight driver)" : done ? "" : " (the backlight said no)",
		    (unsigned long long)os_atomic_xchg(&gOffSkippedFrames, 0, relaxed),
		    (unsigned long long)os_atomic_xchg(&gOffSkippedVSyncs, 0, relaxed));
		return kIOReturnSuccess;
	}
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. CoreAnimation waits half a minute for a service of this class to
 * appear before it looks for a GPU at all (once per process). An accelerator without the
 * properties that name its Metal and OpenGL ES drivers is passed over by both; the window
 * server then draws through our OpenGL ES (userland/src/eagl.c, gpu=1) or in software.
 *
 * Boot-arg metal=N (default 0: no properties, as before): the accelerator names Metal's plug-in
 * (vayu-dev docs/metal-roadmap.md, task 8). Metal.framework's MTLRegisterDevices reads these two
 * properties, opens /System/Library/Extensions/HakiosMetal.bundle (init binds it there from the
 * boot image when metal is set) and sends -initWithAcceleratorPort: this service to the class.
 * Which processes are then given a device is the plug-in's choice, by the same N
 * (userland/src/HakiosMetalCA.m, hm_shown_to_this_process: 1 metal_test only, 2 all but
 * backboardd, 3 backboardd and metal_test, 4 all). Never by default: the window server tries
 * Metal first, and until the device draws, GL is the working screen.
 */
OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);     /* (the class: MiniDrivers.h) */

/*
 * The same service under the name macOS's Metal asks for (macos_abi=1). iOS 16.5's MTLRegisterDevices
 * matches IOServiceMatching("IOAcceleratorES"); macOS 13.4's matches "IOAccelerator" (the lab's macOS
 * kernel, from Metal.framework 22F66 at 0x187d2dac0, the string at 0x187d9416d; not traced at run time),
 * so the service above is invisible to it. Same two properties with metal=N; only the class differs.
 * Which processes then get a device, and what the macOS plug-in is, is the plug-in's business.
 */
OSDefineMetaClassAndStructors(IOAccelerator, IOAcceleratorES);

/* (macos_display_fix=2) the display's own class, published below the framebuffer by publishDisplay(): no behaviour. */
OSDefineMetaClassAndStructors(IODisplay, IOService);
OSDefineMetaClassAndStructors(IOBacklightDisplay, IODisplay); /* F44_05_IOBACKLIGHTDISPLAY_META */

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);
	uint32_t metal = 0, macosGPU = 0;

	(void) PE_parse_boot_argn("metal", &metal, sizeof(metal));
	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		accelerator->setName("sgx");
		if (metal != 0) {
			accelerator->setProperty("MetalPluginName", "HakiosMetal");
			accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			IOLog("MiniIOMobileFramebuffer: metal=%u: the accelerator names HakiosMetal as its Metal plug-in\n", metal);
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);

	/* (with macos_gpu=1 hakios.macgpu.cpp's AGXAccelerator is macOS's one accelerator, plug-in and GPU; a second
	 * IOAccelerator would have Metal load the plug-in for each) */
	(void) PE_parse_boot_argn("macos_gpu", &macosGPU, sizeof(macosGPU));
	if (hakios_macos_abi != 0 && macosGPU == 0) {
		IOAccelerator * macos = OSTypeAlloc(IOAccelerator);

		if (macos != NULL && macos->init() && macos->attach(provider)) {
			macos->setName("accel0");
			if (metal != 0) {
				macos->setProperty("MetalPluginName", "HakiosMetal");
				macos->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			}
			macos->registerService();
			IOLog("MiniIOMobileFramebuffer: macos_abi=1: IOAccelerator accel0 published%s\n",
			    metal != 0 ? ", Metal plug-in HakiosMetal" : "");
		}
		OSSafeReleaseNULL(macos);
	}
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

/* ---- AppleARMBacklight: what iOS's brightness system drives ------------------------------------------ */

/*
 * backboardd's BrightnessSystem (CoreBrightness) finds the built-in display's backlight by matching an
 * IOService of the class AppleARMBacklight (strings of the iOS 16.5 dyld cache, 20F66: CBDisplayContaineriOS
 * "AppleARMBacklight" next to "IOHIDDevice"; PLDisplayAgent IOServiceMatched "AppleARMBacklight",
 * "IODisplayParameters", "backlight-control"). With none, it had no display to set: the mgr8 run logged
 * "Set BrightnessSystem property:DisplayBrightnessFactor to:0" on the lock button and nothing reached the
 * kernel. This service gives it one: the parameters an iPhone's has (brightness 0..65536, rawBrightness
 * 0..4095, BrightnessMilliNits), every property set on it logged (the first 300) and kept, and what can be
 * read as a level goes to the panel (hakios_display_brightness), 0 (or DisplayBrightnessFactor 0) turning
 * the backlight off and anything else on (hakios_display_power). HYPOTHESIS until the log shows which
 * keys CoreBrightness really sends.
 */
class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);
public:
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
	void publishParameters(uint32_t brightness);
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static unsigned gBacklightLogged;
static int gBacklightOn = -1;
static AppleARMBacklight * gF44AppleBacklight; /* F44_05_BL_GLOBALS */
static uint32_t gF44CurrentRaw = VAYU_F44_WLED_DEFAULT_RAW;

static OSDictionary *
backlightParameter(uint32_t min, uint32_t max, uint32_t value)
{
	OSDictionary * d = OSDictionary::withCapacity(3);
	OSNumber * n;

	if (d == NULL) {
		return NULL;
	}
	if ((n = OSNumber::withNumber(min, 32)) != NULL) {
		d->setObject("min", n);
		n->release();
	}
	if ((n = OSNumber::withNumber(max, 32)) != NULL) {
		d->setObject("max", n);
		n->release();
	}
	if ((n = OSNumber::withNumber(value, 32)) != NULL) {
		d->setObject("value", n);
		n->release();
	}
	return d;
}

void
AppleARMBacklight::publishParameters(uint32_t brightness)
{
	OSDictionary * params = OSDictionary::withCapacity(3), * d;

	if (params == NULL) {
		return;
	}
	if ((d = backlightParameter(0, 65536, brightness)) != NULL) {
		params->setObject("brightness", d);
		d->release();
	}
	uint32_t raw12 = (uint32_t)((uint64_t)brightness * VAYU_F44_WLED_MAX_RAW / VAYU_F44_WLED_NORM_MAX);
	if ((d = backlightParameter(0, VAYU_F44_WLED_MAX_RAW, raw12)) != NULL) { /* F44_05_BL_LINEAR_READBACK */
		params->setObject("linear-brightness", d);
		d->release();
	}
	if ((d = backlightParameter(0, VAYU_F44_WLED_MAX_RAW, raw12)) != NULL) {
		params->setObject("rawBrightness", d);
		d->release();
	}
	if ((d = backlightParameter(0, VAYU_F44_WLED_MILLINITS_MAX, (uint32_t)((uint64_t)brightness * VAYU_F44_WLED_MILLINITS_MAX / VAYU_F44_WLED_NORM_MAX))) != NULL) {
		params->setObject("BrightnessMilliNits", d);
		d->release();
	}
	OSDictionary * commit = OSDictionary::withCapacity(1);
	if (commit != NULL) {
		setNumber(commit, "reg", 0);
		params->setObject("commit", commit);
		commit->release();
	}
	setProperty("IODisplayParameters", params);
	params->release();
}

static void
f44PublishDisplayParamsOn(IOService * target, uint32_t raw12)
{
	if (target == NULL) {
		return;
	}
	if (raw12 > VAYU_F44_WLED_MAX_RAW) {
		raw12 = VAYU_F44_WLED_MAX_RAW;
	}
	uint32_t norm16 = vayu_f44_wled_raw_to_norm16(raw12);
	uint32_t mnits = vayu_f44_wled_raw_to_millinits(raw12);
	OSDictionary * params = OSDictionary::withCapacity(5), * d;
	if (params == NULL) {
		return;
	}
	if ((d = backlightParameter(0, VAYU_F44_WLED_NORM_MAX, norm16)) != NULL) {
		params->setObject("brightness", d);
		d->release();
	}
	if ((d = backlightParameter(0, VAYU_F44_WLED_MAX_RAW, raw12)) != NULL) {
		params->setObject("linear-brightness", d);
		d->release();
	}
	if ((d = backlightParameter(0, VAYU_F44_WLED_MAX_RAW, raw12)) != NULL) {
		params->setObject("rawBrightness", d);
		d->release();
	}
	if ((d = backlightParameter(0, VAYU_F44_WLED_MILLINITS_MAX, mnits)) != NULL) {
		params->setObject("BrightnessMilliNits", d);
		d->release();
	}
	OSDictionary * commit = OSDictionary::withCapacity(1);
	if (commit != NULL) {
		setNumber(commit, "reg", 0);
		params->setObject("commit", commit);
		commit->release();
	}
	target->setProperty("IODisplayParameters", params);
	params->release();
}

static void
f44RefreshAllBacklightParams(uint32_t raw12)
{
	os_atomic_store(&gF44CurrentRaw, raw12, release);
	if (gF44BacklightDisplay != NULL) {
		f44PublishDisplayParamsOn(gF44BacklightDisplay, raw12);
	}
	if (gThumbFB != NULL && macosWledSlider()) {
		f44PublishDisplayParamsOn(gThumbFB, raw12);
	}
	if (gF44AppleBacklight != NULL) {
		f44PublishDisplayParamsOn(gF44AppleBacklight, raw12);
	}
}

/* a number, or a parameter dictionary's "value"; false if neither */
static bool
backlightNumber(OSObject * o, uint64_t * value, uint64_t * max)
{
	OSNumber * n = OSDynamicCast(OSNumber, o);
	OSDictionary * d = OSDynamicCast(OSDictionary, o);

	if (d != NULL) {
		OSNumber * m = OSDynamicCast(OSNumber, d->getObject("max"));

		n = OSDynamicCast(OSNumber, d->getObject("value"));
		if (m != NULL && max != NULL) {
			*max = m->unsigned64BitValue();
		}
	}
	if (n == NULL) {
		return false;
	}
	*value = n->unsigned64BitValue();
	return true;
}

static void
backlightApply(const char * who, const char * key, uint64_t value, uint64_t max)
{
	bool (*level)(uint32_t) = hakios_display_brightness;
	uint32_t permille = max != 0 ? (uint32_t)(value * 1000 / max) : 0;
	bool on = value != 0;

	if (on != (gBacklightOn == 1)) {
		bool done = hakios_display_ask(on);

		IOLog("AppleARMBacklight: %s: %s %llu: backlight %s%s\n", who, key, value, on ? "on" : "off",
		    hakios_display_power == NULL ? " (no backlight driver)" : done ? "" : " (the backlight said no)");
		gBacklightOn = on;
	}
	if (on && max != 0 && level != NULL) {
		level(permille < 1 ? 1 : permille > 1000 ? 1000 : permille);
	}
}

/* F44_05_BL_APPLY_BRIDGE: unified macOS IODisplayParameters -> vayu_wled_set() + readback refresh */
static bool
f44ApplyBrightnessKey(const char * who, const char * label, enum vayu_f44_bl_key kind, uint64_t value, uint64_t max)
{
	struct vayu_f44_bl_conversion conv;
	if (!vayu_f44_bl_convert(kind, value, max, &conv) || !conv.valid) {
		return false;
	}
	if (!conv.power_on) {
		if (gBacklightOn != 0) {
			bool done = hakios_display_ask(false);
			IOLog("MiniIOMobileFramebuffer: %s: %s 0 -> backlight off%s\n", who, label,
			    hakios_display_power == NULL ? " (no backlight driver)" : done ? "" : " (not done)");
			gBacklightOn = 0;
		}
		f44RefreshAllBacklightParams(0u);
		return true;
	}
	if (gBacklightOn != 1) {
		(void)hakios_display_ask(true);
		gBacklightOn = 1;
	}
	bool ok = vayu_wled_set(conv.raw_12bit);
	if (!ok && hakios_display_brightness != NULL) {
		ok = hakios_display_brightness(conv.permille);
	}
	f44RefreshAllBacklightParams(conv.raw_12bit);
	IOLog("MiniIOMobileFramebuffer: %s: %s=%llu -> WLED raw=%u/4095 norm=%u/65536 (%s)\n",
	    who, label, (unsigned long long)value, conv.raw_12bit, conv.norm_16bit, ok ? "ok" : "no-hw");
	return true;
}

static bool
f44HandleDisplayBrightnessProp(const char * who, const OSSymbol * key, OSObject * value)
{
	uint64_t v = 0, max = 0;
	if (key == NULL || value == NULL) {
		return false;
	}
	if (key->isEqualTo("brightness") && backlightNumber(value, &v, &max)) {
		return f44ApplyBrightnessKey(who, "brightness", VAYU_F44_BL_KEY_BRIGHTNESS, v, max);
	}
	if (key->isEqualTo("linear-brightness") && backlightNumber(value, &v, &max)) {
		return f44ApplyBrightnessKey(who, "linear-brightness", VAYU_F44_BL_KEY_LINEAR_BRIGHTNESS, v, max);
	}
	if (key->isEqualTo("rawBrightness") && backlightNumber(value, &v, &max)) {
		return f44ApplyBrightnessKey(who, "rawBrightness", VAYU_F44_BL_KEY_RAW_BRIGHTNESS, v, max);
	}
	if (key->isEqualTo("commit")) {
		uint32_t cur = os_atomic_load(&gF44CurrentRaw, acquire);
		f44RefreshAllBacklightParams(cur);
		return true;
	}
	if (key->isEqualTo("IODisplayParameters")) {
		OSDictionary * p2 = OSDynamicCast(OSDictionary, value);
		bool handled = false;
		if (p2 != NULL) {
			if (backlightNumber(p2->getObject("linear-brightness"), &v, &max)) {
				handled = f44ApplyBrightnessKey(who, "IODisplayParameters.linear-brightness", VAYU_F44_BL_KEY_LINEAR_BRIGHTNESS, v, max);
			} else if ((max = 0, backlightNumber(p2->getObject("brightness"), &v, &max))) {
				handled = f44ApplyBrightnessKey(who, "IODisplayParameters.brightness", VAYU_F44_BL_KEY_BRIGHTNESS, v, max);
			} else if ((max = 0, backlightNumber(p2->getObject("rawBrightness"), &v, &max))) {
				handled = f44ApplyBrightnessKey(who, "IODisplayParameters.rawBrightness", VAYU_F44_BL_KEY_RAW_BRIGHTNESS, v, max);
			}
			if (p2->getObject("commit") != NULL) {
				uint32_t cur = os_atomic_load(&gF44CurrentRaw, acquire);
				f44RefreshAllBacklightParams(cur);
				handled = true;
			}
		}
		return handled;
	}
	return false;
}

IOReturn
IOBacklightDisplay::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator * keys;
	OSObject * next;
	char who[32] = "?";

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	keys = OSCollectionIterator::withCollection(dict);
	if (keys == NULL) {
		return kIOReturnNoMemory;
	}
	proc_selfname(who, sizeof(who));
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);
		OSObject * value = key != NULL ? dict->getObject(key) : NULL;
		if (key == NULL || value == NULL) {
			continue;
		}
		if (macosWledSlider() && f44HandleDisplayBrightnessProp(who, key, value)) {
			continue;
		}
		setProperty(key, value);
	}
	keys->release();
	return kIOReturnSuccess;
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator * keys;
	OSObject * next;
	char who[32] = "?";

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	keys = OSCollectionIterator::withCollection(dict);
	if (keys == NULL) {
		return kIOReturnNoMemory;
	}
	proc_selfname(who, sizeof(who));
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);
		OSObject * value = key != NULL ? dict->getObject(key) : NULL;
		uint64_t v = 0, max = 0;

		if (key == NULL || value == NULL) {
			continue;
		}
		if (gBacklightLogged < 300) {
			gBacklightLogged++;
			fbLogProperty(who, key, value);
			if (OSDictionary * inner = OSDynamicCast(OSDictionary, value)) {
				OSCollectionIterator * ik = OSCollectionIterator::withCollection(inner);
				OSObject * in;

				while (ik != NULL && (in = ik->getNextObject()) != NULL) {
					const OSSymbol * k2 = OSDynamicCast(OSSymbol, in);

					if (k2 != NULL) {
						IOLog("AppleARMBacklight:   %s.", key->getCStringNoCopy());
						fbLogProperty("", k2, inner->getObject(k2));
					}
				}
				OSSafeReleaseNULL(ik);
			}
		}
		if (macosWledSlider() && f44HandleDisplayBrightnessProp(who, key, value)) { /* F44_05_APPLEBL_SETPROPS */
			continue;
		}
		if (key->isEqualTo("DisplayBrightnessFactor") || key->isEqualTo("DisplayBrightnessFactorWithFade")) {
			if (backlightNumber(value, &v, NULL)) {
				backlightApply(who, key->getCStringNoCopy(), v, 0);
			}
		} else if (key->isEqualTo("brightness") && backlightNumber(value, &v, &max)) {
			backlightApply(who, "brightness", v, max ? max : 65536);
		} else if (key->isEqualTo("rawBrightness") && backlightNumber(value, &v, &max)) {
			backlightApply(who, "rawBrightness", v, max ? max : 4095);
		} else if (key->isEqualTo("IODisplayParameters")) {
			OSDictionary * p2 = OSDynamicCast(OSDictionary, value);

			if (p2 != NULL && backlightNumber(p2->getObject("brightness"), &v, &max)) {
				backlightApply(who, "IODisplayParameters.brightness", v, max ? max : 65536);
			} else if (p2 != NULL && backlightNumber(p2->getObject("rawBrightness"), &v, &max)) {
				backlightApply(who, "IODisplayParameters.rawBrightness", v, max ? max : 4095);
			}
			continue;               /* (our published parameters stay as they are) */
		}
		setProperty(key, value);
	}
	keys->release();
	return kIOReturnSuccess;
}

static TUNABLE(uint32_t, gPublishBacklight, "fb_backlight", 1);      /* fb_backlight=0: no AppleARMBacklight */

static void
publishBacklight(IOService * provider)
{
	AppleARMBacklight * bl;

	if (!gPublishBacklight) {
		return;
	}
	bl = OSTypeAlloc(AppleARMBacklight);

	if (bl != NULL && bl->init() && bl->attach(provider)) {
		bl->setName("backlight");
		bl->setProperty("backlight-control", kOSBooleanTrue);
		uint32_t initNorm = macosWledSlider() ? vayu_f44_wled_raw_to_norm16(vayu_wled_get()) : 32768u; /* F44_05_APPLEBL_SAVE_PTR */
		if (initNorm == 0u) initNorm = 32768u;
		bl->publishParameters(initNorm);
		gF44AppleBacklight = bl;
		bl->registerService();
		IOLog("AppleARMBacklight: published for the brightness system (%s)\n",
		    hakios_display_power != NULL ? "a backlight driver is there" : "no backlight driver yet");
	}
	OSSafeReleaseNULL(bl);
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
		publishBacklight(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
