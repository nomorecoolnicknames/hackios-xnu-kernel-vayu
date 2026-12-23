/*
 * vayu_libcam05x_i27_f47.m: HakiOS F47-07 dedicated iOS 27 (24A446) Camera.app [0.5x | 1x]
 * DualWide Zoom Pill + cameracaptured FigCaptureSource injection dylib.
 *
 * Build target:  libvayu-cam05x-i27.f47.dylib
 * Install name:  /private/bootstrap/lib/libvayu-cam05x-i27.dylib
 * Arch/PAC gate: arm64e, pac_ret=0, pac_call=0 (-fno-ptrauth-returns -fno-ptrauth-calls
 *                -fno-ptrauth-intrinsics), ad-hoc codesigned (flags=0x2, SHA-256, 16K pages).
 *
 * Strictly opt-in behind boot-arg `vayu_cam27_05x=1` (default 0; kill-switch `vayu_cam27_05x=0`).
 * Inside Seatbelt-sandboxed Camera.app where sysctlbyname("kern.bootargs") returns EPERM,
 * falls back strictly to the opt-in marker plist written by root vayu-preboot ONLY when
 * `vayu_cam27_05x=1` was set:
 *   - /System/Library/PrivateFrameworks/CMCapture.framework/VayuCam27DualWide.plist
 *   - /private/var/tmp/com.hakios.cam27_05x.plist
 *
 * Process roles (injected via kern.exec_inject by vayu-preboot Action CAM05X; 0 B cmdline):
 *   1. Camera:
 *        - CAMCaptureCapabilities (+capabilities, -initWithHostProcess: ivars + iOS 27 24A446
 *          selectors including 5-arg defaultZoomFactorForGraphConfiguration:... and 13-arg
 *          defaultZoomFactorForMode:..., DualWide=YES, UltraWide=YES, Telephoto=NO)
 *        - CAMZoomControlUtilities (iOS 27 7-arg +shouldApplyContinuousZoomForMode:...
 *          frontRearSimultaneousVideoEnabled:zoomFactors:displayZoomFactors: + 6-arg fallback)
 *        - CAMZoomControl (iOS 27 5-arg -configureForContinuousZoomWithZoomFactor:zoomPoints:
 *          createButtonForMaxZoomFactor:compactPlatterLayout:animated:, 9-arg internal
 *          -_configureForControlMode:..., 2-arg toggle, 5-arg single-camera toggle, 7-arg dual)
 *          enforcing 3-point DualWide [0.5 | 1x] with createButtonForMaxZoomFactor=NO
 *        - CAMViewfinderViewController delegate hooks (-zoomControl:didChangeSelectedButtonIndex:...,
 *          -zoomControl:didChangeZoomFactor:interactionType:) publishing lens IPC
 *        - AVCaptureFigVideoDevice & AVCaptureDeviceDiscoverySession DualWide properties
 *   2. cameracaptured:
 *        - FigCaptureSourceBackingsProvider (iOS 27 renamed class, -initWithSourceInfoDictionaries:
 *          commonSettings:) + legacy FigCaptureSourceBackings (-sourceInfoDictionaries) patching
 *          built-in_video:6 with DeviceType=8, BravoSwitchOverVideoZoomFactors=@[@2],
 *          ConstituentDeviceTypes=@[@7, @2], DisplayVideoZoomFactorMultiplier=@(0.5), + flash/torch
 *        - BWFigCaptureStream (-setProperty:value:) DualWide ZoomFactor (<1.95 OV8856 / >=1.95 IMX582)
 */
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "vayu_cam27_05x_f47_logic.h"

/* ---- Logging & State --------------------------------------------------------------------- */

static struct vayu_cam27_05x_cfg g_cfg;
static enum vayu_cam27_05x_role  g_role;
static const char               *g_proc_name = "?";
static bool                      g_has_torch;

static void
cam05x_logf(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
	(void)write(STDERR_FILENO, buf, len);
	int fd = open("/dev/console", O_WRONLY | O_NONBLOCK);
	if (fd >= 0) {
		(void)write(fd, buf, len);
		close(fd);
	}
}

static size_t
cam05x_read_file_small(const char *path, uint8_t *buf, size_t cap)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) return 0u;
	size_t total = 0u;
	while (total < cap) {
		ssize_t nr = read(fd, buf + total, cap - total);
		if (nr <= 0) break;
		total += (size_t)nr;
	}
	close(fd);
	return total;
}

static void
cam05x_write_lens_ipc(uint32_t hw_sensor_id, float digital_zoom)
{
	char payload[32];
	size_t len = vayu_cam27_05x_format_lens_ipc(hw_sensor_id, digital_zoom, payload, sizeof(payload));
	if (len == 0u) return;

	char tmp_path[128];
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", VAYU_C27_LENS_IPC_PATH, (int)getpid());
	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return;
	ssize_t nw = write(fd, payload, len);
	close(fd);
	if (nw == (ssize_t)len) {
		(void)rename(tmp_path, VAYU_C27_LENS_IPC_PATH);
	} else {
		(void)unlink(tmp_path);
	}
}

/* ---- Runtime swizzle helpers (zero-PAC safe, strict encoding verification) --------------- */

static unsigned
cam05x_hook_inst(Class cls, const char *sel_name, char ret0, char ret1, IMP imp, IMP *orig_out)
{
	if (cls == Nil || sel_name == NULL) return 0u;
	Method m = class_getInstanceMethod(cls, sel_registerName(sel_name));
	if (m == NULL) {
		if (g_cfg.diag) {
			cam05x_logf("vayu_cam27_05x: MISS -[%s %s]\n", class_getName(cls), sel_name);
		}
		return 0u;
	}
	const char *enc = method_getTypeEncoding(m);
	if (enc == NULL || (enc[0] != ret0 && enc[0] != ret1)) {
		cam05x_logf("vayu_cam27_05x: SKIP -[%s %s] (enc=%s want=%c/%c)\n",
		    class_getName(cls), sel_name, enc ? enc : "null", ret0, ret1);
		return 0u;
	}
	IMP prev = method_setImplementation(m, imp);
	if (orig_out != NULL && *orig_out == NULL) {
		*orig_out = prev;
	}
	cam05x_logf("vayu_cam27_05x: HIT  -[%s %s] (%s)\n", class_getName(cls), sel_name, enc);
	return 1u;
}

static unsigned
cam05x_hook_cls(Class cls, const char *sel_name, char ret0, char ret1, IMP imp, IMP *orig_out)
{
	if (cls == Nil || sel_name == NULL) return 0u;
	Method m = class_getClassMethod(cls, sel_registerName(sel_name));
	if (m == NULL) {
		if (g_cfg.diag) {
			cam05x_logf("vayu_cam27_05x: MISS +[%s %s]\n", class_getName(cls), sel_name);
		}
		return 0u;
	}
	const char *enc = method_getTypeEncoding(m);
	if (enc == NULL || (enc[0] != ret0 && enc[0] != ret1)) {
		cam05x_logf("vayu_cam27_05x: SKIP +[%s %s] (enc=%s want=%c/%c)\n",
		    class_getName(cls), sel_name, enc ? enc : "null", ret0, ret1);
		return 0u;
	}
	IMP prev = method_setImplementation(m, imp);
	if (orig_out != NULL && *orig_out == NULL) {
		*orig_out = prev;
	}
	cam05x_logf("vayu_cam27_05x: HIT  +[%s %s] (%s)\n", class_getName(cls), sel_name, enc);
	return 1u;
}

static void
cam05x_set_bool_ivar(id obj, const char *ivar_name, bool val)
{
	if (obj == nil || ivar_name == NULL) return;
	Ivar iv = class_getInstanceVariable(object_getClass(obj), ivar_name);
	if (iv == NULL) return;
	const char *t = ivar_getTypeEncoding(iv);
	if (t == NULL || (t[0] != 'B' && t[0] != 'c')) return;
	uint8_t *ptr = ((uint8_t *)(__bridge void *)obj) + ivar_getOffset(iv);
	*ptr = val ? 1u : 0u;
}

static void
cam05x_set_double_ivar(id obj, const char *ivar_name, double val)
{
	if (obj == nil || ivar_name == NULL) return;
	Ivar iv = class_getInstanceVariable(object_getClass(obj), ivar_name);
	if (iv == NULL) return;
	const char *t = ivar_getTypeEncoding(iv);
	if (t == NULL || t[0] != 'd') return;
	double *ptr = (double *)(void *)(((uint8_t *)(__bridge void *)obj) + ivar_getOffset(iv));
	*ptr = val;
}

/* ========================================================================================== */
/* ROLE 1: Camera.app (iOS 27 24A446 CameraUI + AVFCapture DualWide [0.5x | 1x] Platter)      */
/* ========================================================================================== */

/* ---- 1A. CAMCaptureCapabilities (iOS 27 24A446 verified ivars & selectors) --------------- */

static IMP g_orig_cap_shared;
static IMP g_orig_cap_init_host;
static IMP g_orig_cap_vcfg3;
static IMP g_orig_cap_vcfg5;

static void
cam05x_patch_cap_ivars(id cap)
{
	if (cap == nil) return;
	struct vayu_cam27_05x_caps c = vayu_cam27_05x_get_caps();

	cam05x_set_bool_ivar(cap, "_backCameraSupported", true);
	cam05x_set_bool_ivar(cap, "_frontCameraSupported", true);
	cam05x_set_bool_ivar(cap, "_backWideDualSupported", c.dual_wide);
	cam05x_set_bool_ivar(cap, "_backSuperWideSupported", c.ultra_wide);
	cam05x_set_bool_ivar(cap, "_zoomPlatterSupported", c.zoom_platter);
	cam05x_set_bool_ivar(cap, "_backTelephotoSupported", c.telephoto);
	cam05x_set_bool_ivar(cap, "_backDualSupported", c.dual_tele);
	cam05x_set_bool_ivar(cap, "_backTripleCameraSupported", c.triple_camera);
	cam05x_set_bool_ivar(cap, "_frontWideDualSupported", false);
	cam05x_set_bool_ivar(cap, "_frontDualSupported", false);
	cam05x_set_bool_ivar(cap, "_frontTripleCameraSupported", false);
	cam05x_set_bool_ivar(cap, "_frontSuperWideSupported", false);
	if (g_has_torch) {
		cam05x_set_bool_ivar(cap, "_backFlashSupported", true);
		cam05x_set_bool_ivar(cap, "_backTorchSupported", true);
	}

	cam05x_set_double_ivar(cap, "_superWideDisplayZoomFactor", c.super_wide_display_zoom);
	cam05x_set_double_ivar(cap, "_wideDisplayZoomFactor", c.wide_display_zoom);
	cam05x_set_double_ivar(cap, "__backWideDualCameraSwitchOverZoomFactor", c.switchover_zoom);
	cam05x_set_double_ivar(cap, "__backWideDualPhotoModeMaximumZoomFactor", c.max_zoom_photo);
	cam05x_set_double_ivar(cap, "__backWideDualVideoModeMaximumZoomFactor", c.max_zoom_video);
	cam05x_set_double_ivar(cap, "__backPhotoModeMaximumZoomFactor", c.max_zoom_photo);
	cam05x_set_double_ivar(cap, "__backVideoModeMaximumZoomFactor", c.max_zoom_video);
}

static id
cam05x_cap_shared(id self, SEL _cmd)
{
	id cap = g_orig_cap_shared != NULL ?
	    ((id (*)(id, SEL))g_orig_cap_shared)(self, _cmd) : nil;
	if (cap != nil && g_cfg.enabled) {
		cam05x_patch_cap_ivars(cap);
	}
	return cap;
}

static id
cam05x_cap_init_host(id self, SEL _cmd, long host_proc)
{
	id cap = g_orig_cap_init_host != NULL ?
	    ((id (*)(id, SEL, long))g_orig_cap_init_host)(self, _cmd, host_proc) : self;
	if (cap != nil && g_cfg.enabled) {
		cam05x_patch_cap_ivars(cap);
	}
	return cap;
}

static BOOL cam05x_cap_ret_yes(id _s, SEL _c) { (void)_s; (void)_c; return YES; }
static BOOL cam05x_cap_ret_no(id _s, SEL _c)  { (void)_s; (void)_c; return NO; }

static BOOL
cam05x_cap_ret_back_only(id _s, SEL _c, long pos)
{
	(void)_s; (void)_c;
	return pos == VAYU_C27_CAMPOS_BACK ? YES : NO;
}

static BOOL
cam05x_cap_ret_no_1(id _s, SEL _c, long a0)
{
	(void)_s; (void)_c; (void)a0;
	return NO;
}

static BOOL
cam05x_cap_ret_no_3(id _s, SEL _c, long a0, long a1, long a2)
{
	(void)_s; (void)_c; (void)a0; (void)a1; (void)a2;
	return NO;
}

static BOOL
cam05x_cap_ret_no_4(id _s, SEL _c, long a0, long a1, long a2, long a3)
{
	(void)_s; (void)_c; (void)a0; (void)a1; (void)a2; (void)a3;
	return NO;
}

static BOOL
cam05x_cap_ret_no_5(id _s, SEL _c, long a0, long a1, long a2, long a3, BOOL a4)
{
	(void)_s; (void)_c; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4;
	return NO;
}

static BOOL
cam05x_cap_cam_supported_dev(id _s, SEL _c, long dev)
{
	(void)_s; (void)_c;
	return vayu_cam27_05x_is_camera_supported_for_device(dev) ? YES : NO;
}

static BOOL
cam05x_cap_cam_supported_pos(id _s, SEL _c, long pos)
{
	(void)_s; (void)_c;
	return (pos == VAYU_C27_CAMPOS_BACK || pos == VAYU_C27_CAMPOS_FRONT) ? YES : NO;
}

static BOOL
cam05x_cap_widedual_mode_pos(id _s, SEL _c, long mode, long pos, long vcfg, long stab)
{
	(void)_s; (void)_c; (void)vcfg; (void)stab;
	return (pos == VAYU_C27_CAMPOS_BACK && vayu_cam27_05x_is_dualwide_ui_mode(mode)) ? YES : NO;
}

static BOOL
cam05x_cap_superwide_mode_pos(id _s, SEL _c, long mode, long pos, long vcfg)
{
	(void)_s; (void)_c; (void)vcfg;
	return (pos == VAYU_C27_CAMPOS_BACK && vayu_cam27_05x_is_dualwide_ui_mode(mode)) ? YES : NO;
}

static BOOL
cam05x_cap_platter_mode_pos(id _s, SEL _c, long mode, long pos, long vcfg)
{
	(void)_s; (void)_c; (void)vcfg;
	return (pos == VAYU_C27_CAMPOS_BACK && vayu_cam27_05x_is_dualwide_ui_mode(mode)) ? YES : NO;
}

static double
cam05x_cap_sw_disp_zoom(id _s, SEL _c)
{
	(void)_s; (void)_c;
	return VAYU_C27_DISPLAY_MULTIPLIER; /* 0.5 */
}

static double
cam05x_cap_wide_disp_zoom(id _s, SEL _c)
{
	(void)_s; (void)_c;
	return VAYU_C27_LAUNCH_DISPLAY_ZOOM; /* 1.0 */
}

static double
cam05x_cap_widedual_switchover_pos(id _s, SEL _c, long pos)
{
	(void)_s; (void)_c;
	return pos == VAYU_C27_CAMPOS_BACK ? VAYU_C27_SWITCHOVER_ZOOM : 1.0;
}

static BOOL
cam05x_cap_zoom_allowed_3(id _s, SEL _c, long mode, long dev, long vcfg)
{
	(void)_s; (void)_c; (void)vcfg;
	return vayu_cam27_05x_is_zoom_allowed(mode, dev) ? YES : NO;
}

static BOOL
cam05x_cap_zoom_allowed_4(id _s, SEL _c, long mode, long dev, long vcfg, long stab)
{
	(void)_s; (void)_c; (void)vcfg; (void)stab;
	return vayu_cam27_05x_is_zoom_allowed(mode, dev) ? YES : NO;
}

static double
cam05x_cap_max_zoom_3(id _s, SEL _c, long mode, long dev, long vcfg)
{
	(void)_s; (void)_c; (void)vcfg;
	return vayu_cam27_05x_max_zoom_for_mode_device(mode, dev);
}

static double
cam05x_cap_max_zoom_4(id _s, SEL _c, long mode, long dev, long vcfg, long stab)
{
	(void)_s; (void)_c; (void)vcfg; (void)stab;
	return vayu_cam27_05x_max_zoom_for_mode_device(mode, dev);
}

static double
cam05x_cap_max_zoom_5(id _s, SEL _c, long mode, long dev, long vcfg, long stab, BOOL resolve)
{
	(void)_s; (void)_c; (void)vcfg; (void)stab; (void)resolve;
	return vayu_cam27_05x_max_zoom_for_mode_device(mode, dev);
}

static double
cam05x_cap_def_zoom_4(id _s, SEL _c, long mode, long dev, long vcfg, long orient)
{
	(void)_s; (void)_c; (void)vcfg; (void)orient;
	return vayu_cam27_05x_default_zoom_for_mode_device(mode, dev);
}

/* iOS 27 (24A446) 5-arg defaultZoomFactorForGraphConfiguration:... */
static double
cam05x_cap_def_zoom_graph_i27(id _s, SEL _c, id gcfg, long orient, long custom_lens,
    BOOL ext_storage, BOOL *forced)
{
	(void)_s; (void)_c; (void)orient; (void)custom_lens; (void)ext_storage;
	long mode = VAYU_C27_UI_MODE_PHOTO;
	long dev = VAYU_C27_UI_DEV_BACK_WIDEDUAL;
	if (gcfg != nil) {
		SEL ms = sel_registerName("mode");
		SEL ds = sel_registerName("device");
		if ([gcfg respondsToSelector:ms]) {
			mode = ((long (*)(id, SEL))objc_msgSend)(gcfg, ms);
		}
		if ([gcfg respondsToSelector:ds]) {
			dev = ((long (*)(id, SEL))objc_msgSend)(gcfg, ds);
		}
	}
	if (forced != NULL) *forced = NO;
	return vayu_cam27_05x_default_zoom_for_mode_device(mode, dev);
}

/* iOS 27 (24A446) 13-arg defaultZoomFactorForMode:... */
static double
cam05x_cap_def_zoom_mode_i27(id _s, SEL _c, long mode, long dev, long vcfg, long orient,
    long stab, long enc, long custom_lens, BOOL ext_storage, BOOL is_true_video,
    BOOL front_rear_sim, BOOL hdr10, long smart_fov, BOOL *forced)
{
	(void)_s; (void)_c; (void)vcfg; (void)orient; (void)stab; (void)enc;
	(void)custom_lens; (void)ext_storage; (void)is_true_video; (void)front_rear_sim;
	(void)hdr10; (void)smart_fov;
	if (forced != NULL) *forced = NO;
	return vayu_cam27_05x_default_zoom_for_mode_device(mode, dev);
}

static BOOL
cam05x_cap_vcfg3(id self, SEL _cmd, long vcfg, long mode, long dev)
{
	long qdev = (dev == VAYU_C27_UI_DEV_BACK_WIDEDUAL || dev == VAYU_C27_UI_DEV_BACK_SUPERWIDE) ?
	    VAYU_C27_UI_DEV_BACK_WIDE : dev;
	if (g_orig_cap_vcfg3 != NULL) {
		return ((BOOL (*)(id, SEL, long, long, long))g_orig_cap_vcfg3)(self, _cmd, vcfg, mode, qdev);
	}
	return YES;
}

static BOOL
cam05x_cap_vcfg5(id self, SEL _cmd, long vcfg, long mode, long dev, BOOL true_vid, BOOL front_rear)
{
	long qdev = (dev == VAYU_C27_UI_DEV_BACK_WIDEDUAL || dev == VAYU_C27_UI_DEV_BACK_SUPERWIDE) ?
	    VAYU_C27_UI_DEV_BACK_WIDE : dev;
	if (g_orig_cap_vcfg5 != NULL) {
		return ((BOOL (*)(id, SEL, long, long, long, BOOL, BOOL))g_orig_cap_vcfg5)(
		    self, _cmd, vcfg, mode, qdev, true_vid, front_rear);
	}
	return YES;
}

/* ---- 1B. CAMZoomControlUtilities & CAMZoomControl (iOS 27 24A446 verified) --------------- */

static IMP g_orig_zcu_should_cont_i27;
static IMP g_orig_zcu_should_cont_i16;
static IMP g_orig_zc_cfg_cont_i27;
static IMP g_orig_zc_cfg_internal_i27;
static IMP g_orig_zc_cfg_toggle2;
static IMP g_orig_zc_cfg_single_toggle;
static IMP g_orig_zc_cfg_dual;
static IMP g_orig_vf_sel_btn;
static IMP g_orig_vf_chg_zoom;

static NSArray<NSNumber *> *
cam05x_make_nsnum_array(const double *vals, unsigned count)
{
	if (vals == NULL || count == 0u || count > 4u) return nil;
	NSMutableArray<NSNumber *> *arr = [NSMutableArray arrayWithCapacity:count];
	for (unsigned i = 0u; i < count; i++) {
		[arr addObject:@(vals[i])];
	}
	return [arr copy];
}

/* Uses iOS 27 3-arg +[CAMZoomPoint zoomPointsWithFactors:displayZoomFactors:customLensGroup:] */
static NSArray *
cam05x_make_zoom_points_i27(const struct vayu_cam27_05x_platter_plan *plan,
    NSArray<NSNumber *> * __autoreleasing *zf_out,
    NSArray<NSNumber *> * __autoreleasing *dzf_out)
{
	if (plan == NULL || plan->point_count != 3u) return nil;
	NSArray<NSNumber *> *zf = cam05x_make_nsnum_array(plan->zoom_factors, 3u);
	NSArray<NSNumber *> *dzf = cam05x_make_nsnum_array(plan->display_factors, 3u);
	if (zf_out != NULL) *zf_out = zf;
	if (dzf_out != NULL) *dzf_out = dzf;

	Class zpc = objc_getClass("CAMZoomPoint");
	if (zpc == Nil || zf == nil || dzf == nil) return nil;

	SEL sel3 = sel_registerName("zoomPointsWithFactors:displayZoomFactors:customLensGroup:");
	if ([(id)zpc respondsToSelector:sel3]) {
		return ((id (*)(id, SEL, id, id, id))objc_msgSend)((id)zpc, sel3, zf, dzf, nil);
	}
	SEL sel2 = sel_registerName("zoomPointsWithFactors:displayZoomFactors:");
	if ([(id)zpc respondsToSelector:sel2]) {
		return ((id (*)(id, SEL, id, id))objc_msgSend)((id)zpc, sel2, zf, dzf);
	}
	SEL sel1 = sel_registerName("zoomPointWithFactor:displayed:");
	if ([(id)zpc respondsToSelector:sel1]) {
		NSMutableArray *pts = [NSMutableArray arrayWithCapacity:3u];
		for (unsigned i = 0u; i < 3u; i++) {
			id pt = ((id (*)(id, SEL, double, double))objc_msgSend)(
			    (id)zpc, sel1, plan->zoom_factors[i], plan->display_factors[i]);
			if (pt != nil) [pts addObject:pt];
		}
		return [pts count] == 3u ? [pts copy] : nil;
	}
	return nil;
}

static bool
cam05x_zoom_ctrl_is_front(id zc)
{
	if (zc == nil) return false;
	SEL dsel = sel_registerName("delegate");
	if (![zc respondsToSelector:dsel]) return false;
	id del = ((id (*)(id, SEL))objc_msgSend)(zc, dsel);
	if (del == nil) return false;
	SEL psel = sel_registerName("currentDevicePosition");
	if ([del respondsToSelector:psel]) {
		long pos = ((long (*)(id, SEL))objc_msgSend)(del, psel);
		return pos == VAYU_C27_CAMPOS_FRONT;
	}
	SEL csel = sel_registerName("_currentDevice");
	if ([del respondsToSelector:csel]) {
		long dev = ((long (*)(id, SEL))objc_msgSend)(del, csel);
		return vayu_cam27_05x_is_front_ui_device(dev);
	}
	return false;
}

static void
cam05x_inspect_zoom_points(NSArray *zpts, unsigned *cnt_out,
    double *d0_out, double *d1_out, double *zmax_out)
{
	unsigned cnt = 0u;
	double d0 = 1.0, d1 = 1.0, zmax = VAYU_C27_MAX_ZOOM_PHOTO;
	if (zpts != nil) {
		NSUInteger n = [zpts count];
		cnt = (n > 16u) ? 16u : (unsigned)n;
		SEL dsel = sel_registerName("displayZoomFactor");
		SEL zsel = sel_registerName("zoomFactor");
		if (cnt > 0u) {
			id p0 = zpts[0];
			if (p0 != nil && [p0 respondsToSelector:dsel]) {
				d0 = ((double (*)(id, SEL))objc_msgSend)(p0, dsel);
			}
		}
		if (cnt > 1u) {
			id p1 = zpts[1];
			if (p1 != nil && [p1 respondsToSelector:dsel]) {
				d1 = ((double (*)(id, SEL))objc_msgSend)(p1, dsel);
			}
			id pl = zpts[cnt - 1u];
			if (pl != nil && [pl respondsToSelector:zsel]) {
				zmax = ((double (*)(id, SEL))objc_msgSend)(pl, zsel);
			}
		}
	}
	*cnt_out = cnt;
	*d0_out = d0;
	*d1_out = d1;
	*zmax_out = zmax;
}

/* iOS 27 (24A446) 7-arg +[CAMZoomControlUtilities shouldApplyContinuousZoomForMode:...] */
static BOOL
cam05x_zcu_should_cont_i27(id self, SEL _cmd, long mode, long device, long vcfg, long stab,
    BOOL front_rear_sim, id __autoreleasing *zoom_factors_out, id __autoreleasing *display_zoom_factors_out)
{
	static unsigned logged;
	struct vayu_cam27_05x_platter_plan plan;
	if (g_cfg.enabled && !front_rear_sim &&
	    vayu_cam27_05x_build_platter_plan(mode, device, &plan)) {
		NSArray<NSNumber *> *zf = cam05x_make_nsnum_array(plan.zoom_factors, plan.point_count);
		NSArray<NSNumber *> *dzf = cam05x_make_nsnum_array(plan.display_factors, plan.point_count);
		if (zf != nil && dzf != nil) {
			if (zoom_factors_out != NULL) *zoom_factors_out = zf;
			if (display_zoom_factors_out != NULL) *display_zoom_factors_out = dzf;
			if (logged < 8u) {
				logged++;
				cam05x_logf("vayu_cam27_05x: shouldApplyContinuousZoom(mode=%ld dev=%ld) -> YES 3pt [%.1f,%.1f,%.1f]/[%.1f,%.1f,%.1f]\n",
				    mode, device, plan.zoom_factors[0], plan.zoom_factors[1], plan.zoom_factors[2],
				    plan.display_factors[0], plan.display_factors[1], plan.display_factors[2]);
			}
			return YES;
		}
	}
	if (g_orig_zcu_should_cont_i27 != NULL) {
		return ((BOOL (*)(id, SEL, long, long, long, long, BOOL, id __autoreleasing *, id __autoreleasing *))
		    g_orig_zcu_should_cont_i27)(self, _cmd, mode, device, vcfg, stab, front_rear_sim,
		    zoom_factors_out, display_zoom_factors_out);
	}
	return NO;
}

/* Defensive 6-arg fallback if ever present */
static BOOL
cam05x_zcu_should_cont_i16(id self, SEL _cmd, long mode, long device, long vcfg, long stab,
    id __autoreleasing *zoom_factors_out, id __autoreleasing *display_zoom_factors_out)
{
	struct vayu_cam27_05x_platter_plan plan;
	if (g_cfg.enabled && vayu_cam27_05x_build_platter_plan(mode, device, &plan)) {
		NSArray<NSNumber *> *zf = cam05x_make_nsnum_array(plan.zoom_factors, plan.point_count);
		NSArray<NSNumber *> *dzf = cam05x_make_nsnum_array(plan.display_factors, plan.point_count);
		if (zf != nil && dzf != nil) {
			if (zoom_factors_out != NULL) *zoom_factors_out = zf;
			if (display_zoom_factors_out != NULL) *display_zoom_factors_out = dzf;
			return YES;
		}
	}
	if (g_orig_zcu_should_cont_i16 != NULL) {
		return ((BOOL (*)(id, SEL, long, long, long, long, id __autoreleasing *, id __autoreleasing *))
		    g_orig_zcu_should_cont_i16)(self, _cmd, mode, device, vcfg, stab,
		    zoom_factors_out, display_zoom_factors_out);
	}
	return NO;
}

/* iOS 27 (24A446) 5-arg -[CAMZoomControl configureForContinuousZoomWithZoomFactor:...] */
static BOOL
cam05x_zc_cfg_cont_i27(id self, SEL _cmd, double zoom_f, NSArray *zoom_pts,
    BOOL create_btn_max, BOOL compact_platter, BOOL anim)
{
	static unsigned logged;
	bool is_front = cam05x_zoom_ctrl_is_front(self);
	unsigned cnt = 0u;
	double d0 = 1.0, d1 = 1.0, zmax = VAYU_C27_MAX_ZOOM_PHOTO;
	cam05x_inspect_zoom_points(zoom_pts, &cnt, &d0, &d1, &zmax);

	struct vayu_cam27_05x_platter_plan plan;
	double fixed_z = zoom_f;
	if (g_cfg.enabled && vayu_cam27_05x_should_promote_zoom_points(
	    is_front, cnt, d0, d1, zmax, create_btn_max ? true : false, zoom_f, &plan, &fixed_z)) {
		NSArray *new_pts = cam05x_make_zoom_points_i27(&plan, NULL, NULL);
		if (new_pts != nil) {
			if (logged < 8u) {
				logged++;
				cam05x_logf("vayu_cam27_05x: configureForContinuousZoom promoted cnt=%u d0=%.2f d1=%.2f maxBtn=%d z=%.2f -> 3pt [0.5|1x] maxBtn=0 z=%.2f\n",
				    cnt, d0, d1, create_btn_max ? 1 : 0, zoom_f, fixed_z);
			}
			zoom_pts = new_pts;
			zoom_f = fixed_z;
			create_btn_max = NO; /* 3 - 1 = 2 pills [0.5 | 1x] */
		}
	}
	if (g_orig_zc_cfg_cont_i27 != NULL) {
		return ((BOOL (*)(id, SEL, double, id, BOOL, BOOL, BOOL))g_orig_zc_cfg_cont_i27)(
		    self, _cmd, zoom_f, zoom_pts, create_btn_max, compact_platter, anim);
	}
	return NO;
}

/* iOS 27 (24A446) 9-arg -[CAMZoomControl _configureForControlMode:...] */
static void
cam05x_zc_cfg_internal_i27(id self, SEL _cmd, long mode, double zoom_f, NSArray *zoom_pts,
    NSArray<NSNumber *> *zoom_factors, NSArray<NSNumber *> *display_zoom_factors,
    BOOL create_btn_max, long content_type, BOOL compact_platter, BOOL anim)
{
	static unsigned logged;
	bool is_front = cam05x_zoom_ctrl_is_front(self);
	unsigned cnt = 0u;
	double d0 = 1.0, d1 = 1.0, zmax = VAYU_C27_MAX_ZOOM_PHOTO;

	if (display_zoom_factors != nil) {
		NSUInteger n = [display_zoom_factors count];
		cnt = (n > 16u) ? 16u : (unsigned)n;
		if (cnt > 0u) d0 = [display_zoom_factors[0] doubleValue];
		if (cnt > 1u) d1 = [display_zoom_factors[1] doubleValue];
	}
	if (zoom_factors != nil && [zoom_factors count] > 0u) {
		zmax = [[zoom_factors lastObject] doubleValue];
	}

	struct vayu_cam27_05x_platter_plan plan;
	double fixed_z = zoom_f;
	if (g_cfg.enabled && !is_front) {
		if (vayu_cam27_05x_should_promote_zoom_points(false, cnt, d0, d1, zmax,
		    create_btn_max ? true : false, zoom_f, &plan, &fixed_z)) {
			NSArray<NSNumber *> *new_zf = nil;
			NSArray<NSNumber *> *new_dzf = nil;
			NSArray *new_pts = cam05x_make_zoom_points_i27(&plan, &new_zf, &new_dzf);
			if (new_pts != nil && new_zf != nil && new_dzf != nil) {
				if (logged < 8u) {
					logged++;
					cam05x_logf("vayu_cam27_05x: _configureForControlMode(%ld->0) cnt=%u d0=%.2f d1=%.2f z=%.2f->%.2f [0.5|1x]\n",
					    mode, cnt, d0, d1, zoom_f, fixed_z);
				}
				mode = VAYU_C27_ZC_MODE_CONTINUOUS;
				zoom_f = fixed_z;
				zoom_pts = new_pts;
				zoom_factors = new_zf;
				display_zoom_factors = new_dzf;
				create_btn_max = NO;
			}
		} else if (mode != VAYU_C27_ZC_MODE_CONTINUOUS && cnt == 3u) {
			mode = VAYU_C27_ZC_MODE_CONTINUOUS;
			create_btn_max = NO;
		}
	}
	if (g_orig_zc_cfg_internal_i27 != NULL) {
		((void (*)(id, SEL, long, double, id, id, id, BOOL, long, BOOL, BOOL))g_orig_zc_cfg_internal_i27)(
		    self, _cmd, mode, zoom_f, zoom_pts, zoom_factors, display_zoom_factors,
		    create_btn_max, content_type, compact_platter, anim);
	}
}

static bool
cam05x_promote_zc_to_dualwide(id self, double max_hint)
{
	if (!g_cfg.enabled || cam05x_zoom_ctrl_is_front(self) || g_orig_zc_cfg_cont_i27 == NULL) {
		return false;
	}
	long mode = (vayu_c27_is_finite(max_hint) && max_hint >= 5.5 && max_hint <= 6.5) ?
	    VAYU_C27_UI_MODE_VIDEO : VAYU_C27_UI_MODE_PHOTO;
	struct vayu_cam27_05x_platter_plan plan;
	if (!vayu_cam27_05x_build_platter_plan(mode, VAYU_C27_UI_DEV_BACK_WIDEDUAL, &plan)) {
		return false;
	}
	NSArray *new_pts = cam05x_make_zoom_points_i27(&plan, NULL, NULL);
	if (new_pts == nil) return false;
	(void)((BOOL (*)(id, SEL, double, id, BOOL, BOOL, BOOL))g_orig_zc_cfg_cont_i27)(
	    self,
	    sel_registerName("configureForContinuousZoomWithZoomFactor:zoomPoints:createButtonForMaxZoomFactor:compactPlatterLayout:animated:"),
	    plan.initial_zoom, new_pts, NO, NO, NO);
	return true;
}

static void
cam05x_zc_cfg_toggle2(id self, SEL _cmd, double zoom_f, double disp_f)
{
	if (cam05x_promote_zc_to_dualwide(self, VAYU_C27_MAX_ZOOM_PHOTO)) {
		cam05x_logf("vayu_cam27_05x: configureForToggleOnly(%.2f/%.2f) promoted -> 3pt DualWide [0.5|1x]\n",
		    zoom_f, disp_f);
		return;
	}
	if (g_orig_zc_cfg_toggle2 != NULL) {
		((void (*)(id, SEL, double, double))g_orig_zc_cfg_toggle2)(self, _cmd, zoom_f, disp_f);
	}
}

static void
cam05x_zc_cfg_single_toggle(id self, SEL _cmd, double zoom_f, double min_z, double disp_min,
    double max_z, double disp_max)
{
	if (cam05x_promote_zc_to_dualwide(self, max_z)) {
		cam05x_logf("vayu_cam27_05x: configureForSingleCameraToggleOnly(%.2f..%.2f) promoted -> 3pt DualWide [0.5|1x]\n",
		    min_z, max_z);
		return;
	}
	if (g_orig_zc_cfg_single_toggle != NULL) {
		((void (*)(id, SEL, double, double, double, double, double))g_orig_zc_cfg_single_toggle)(
		    self, _cmd, zoom_f, min_z, disp_min, max_z, disp_max);
	}
}

static void
cam05x_zc_cfg_dual(id self, SEL _cmd, double zoom_f, double min_z, double disp_min,
    double max_z, double disp_max, double sw_z, double disp_sw)
{
	if (cam05x_promote_zc_to_dualwide(self, max_z)) {
		cam05x_logf("vayu_cam27_05x: configureForDualDevice(%.2f/%.2f) promoted -> 3pt DualWide [0.5|1x]\n",
		    zoom_f, sw_z);
		return;
	}
	if (g_orig_zc_cfg_dual != NULL) {
		((void (*)(id, SEL, double, double, double, double, double, double, double))g_orig_zc_cfg_dual)(
		    self, _cmd, zoom_f, min_z, disp_min, max_z, disp_max, sw_z, disp_sw);
	}
}

/* ---- 1C. CAMViewfinderViewController Zoom Delegate Hooks -> Lens IPC --------------------- */

static void
cam05x_vf_sel_btn(id self, SEL _cmd, id zc, unsigned long idx, double disp_z)
{
	if (g_cfg.enabled && !cam05x_zoom_ctrl_is_front(zc)) {
		struct vayu_cam27_05x_sensor_switch sw =
		    vayu_cam27_05x_map_display_zoom(disp_z, VAYU_C27_MAX_ZOOM_PHOTO);
		cam05x_logf("vayu_cam27_05x: didChangeSelectedButtonIndex=%lu disp=%.2f -> sensor %u (role=%u dig=%.2f)\n",
		    idx, disp_z, sw.hw_sensor_id, sw.role_index, (double)sw.digital_zoom);
		cam05x_write_lens_ipc(sw.hw_sensor_id, sw.digital_zoom);
	}
	if (g_orig_vf_sel_btn != NULL) {
		((void (*)(id, SEL, id, unsigned long, double))g_orig_vf_sel_btn)(self, _cmd, zc, idx, disp_z);
	}
}

static void
cam05x_vf_chg_zoom(id self, SEL _cmd, id zc, double zoom_f, long itype)
{
	static uint32_t last_sensor = 0u;
	if (g_cfg.enabled && !cam05x_zoom_ctrl_is_front(zc)) {
		struct vayu_cam27_05x_sensor_switch sw;
		SEL dsel = sel_registerName("displayZoomValue");
		if (zc != nil && [zc respondsToSelector:dsel]) {
			double dz = ((double (*)(id, SEL))objc_msgSend)(zc, dsel);
			sw = (isfinite(dz) && dz > 0.1) ?
			    vayu_cam27_05x_map_display_zoom(dz, VAYU_C27_MAX_ZOOM_PHOTO) :
			    vayu_cam27_05x_map_logical_zoom(zoom_f, VAYU_C27_MAX_ZOOM_PHOTO);
		} else {
			sw = vayu_cam27_05x_map_logical_zoom(zoom_f, VAYU_C27_MAX_ZOOM_PHOTO);
		}
		if (sw.hw_sensor_id != last_sensor) {
			last_sensor = sw.hw_sensor_id;
			cam05x_logf("vayu_cam27_05x: didChangeZoomFactor=%.2f (disp=%.2f itype=%ld) -> sensor %u (role=%u dig=%.2f)\n",
			    zoom_f, sw.display_zoom, itype, sw.hw_sensor_id, sw.role_index, (double)sw.digital_zoom);
		}
		cam05x_write_lens_ipc(sw.hw_sensor_id, sw.digital_zoom);
	}
	if (g_orig_vf_chg_zoom != NULL) {
		((void (*)(id, SEL, id, double, long))g_orig_vf_chg_zoom)(self, _cmd, zc, zoom_f, itype);
	}
}

/* ---- 1D. AVCaptureFigVideoDevice & AVCaptureDeviceDiscoverySession ----------------------- */

static IMP g_orig_avdev_disp_mult;
static IMP g_orig_avdev_switchovers;
static IMP g_orig_avdev_dual_sw;
static IMP g_orig_avdev_set_zoom;
static IMP g_orig_avds_devices;

static bool
cam05x_avdev_is_rear_dualwide(id dev)
{
	if (dev == nil) return false;
	SEL psel = sel_registerName("position");
	if ([dev respondsToSelector:psel]) {
		long pos = ((long (*)(id, SEL))objc_msgSend)(dev, psel);
		if (pos == VAYU_C27_AVPOS_FRONT) return false;
	}
	SEL usel = sel_registerName("uniqueID");
	if ([dev respondsToSelector:usel]) {
		NSString *uid = ((id (*)(id, SEL))objc_msgSend)(dev, usel);
		if ([uid isKindOfClass:[NSString class]] && [uid containsString:@"built-in_video:6"]) {
			return true;
		}
	}
	SEL tsel = sel_registerName("deviceType");
	if ([dev respondsToSelector:tsel]) {
		NSString *dt = ((id (*)(id, SEL))objc_msgSend)(dev, tsel);
		if ([dt isKindOfClass:[NSString class]] &&
		    ([dt containsString:@"DualWide"] || [dt containsString:@"DualCamera"])) {
			return true;
		}
	}
	return false;
}

static double
cam05x_avdev_disp_mult(id self, SEL _cmd)
{
	if (g_cfg.enabled && cam05x_avdev_is_rear_dualwide(self)) {
		return VAYU_C27_DISPLAY_MULTIPLIER; /* 0.5 */
	}
	return g_orig_avdev_disp_mult != NULL ?
	    ((double (*)(id, SEL))g_orig_avdev_disp_mult)(self, _cmd) : 1.0;
}

static id
cam05x_avdev_switchovers(id self, SEL _cmd)
{
	if (g_cfg.enabled && cam05x_avdev_is_rear_dualwide(self)) {
		return @[ @(VAYU_C27_SWITCHOVER_INT) ];
	}
	return g_orig_avdev_switchovers != NULL ?
	    ((id (*)(id, SEL))g_orig_avdev_switchovers)(self, _cmd) : @[];
}

static double
cam05x_avdev_dual_sw(id self, SEL _cmd)
{
	if (g_cfg.enabled && cam05x_avdev_is_rear_dualwide(self)) {
		return VAYU_C27_SWITCHOVER_ZOOM; /* 2.0 */
	}
	return g_orig_avdev_dual_sw != NULL ?
	    ((double (*)(id, SEL))g_orig_avdev_dual_sw)(self, _cmd) : 1.0;
}

static void
cam05x_avdev_set_zoom(id self, SEL _cmd, double z)
{
	if (g_cfg.enabled && cam05x_avdev_is_rear_dualwide(self)) {
		struct vayu_cam27_05x_sensor_switch sw =
		    vayu_cam27_05x_map_logical_zoom(z, VAYU_C27_MAX_ZOOM_PHOTO);
		cam05x_write_lens_ipc(sw.hw_sensor_id, sw.digital_zoom);
	}
	if (g_orig_avdev_set_zoom != NULL) {
		((void (*)(id, SEL, double))g_orig_avdev_set_zoom)(self, _cmd, z);
	}
}

static id
cam05x_avds_devices(id self, SEL _cmd)
{
	NSArray *res = g_orig_avds_devices != NULL ?
	    ((id (*)(id, SEL))g_orig_avds_devices)(self, _cmd) : nil;
	if (!g_cfg.enabled || (res != nil && [res count] > 0u)) {
		return res;
	}
	/* If discovery session queried DualWide on Back and got empty, check allVideoDevices */
	Ivar iv_dt = class_getInstanceVariable(object_getClass(self), "_deviceTypes");
	Ivar iv_pos = class_getInstanceVariable(object_getClass(self), "_position");
	if (iv_dt == NULL) return res;
	long pos = VAYU_C27_AVPOS_UNSPECIFIED;
	if (iv_pos != NULL) {
		pos = *(long *)(void *)(((uint8_t *)(__bridge void *)self) + ivar_getOffset(iv_pos));
	}
	if (pos == VAYU_C27_AVPOS_FRONT) return res;

	id dts = object_getIvar(self, iv_dt);
	bool wants_dw = false;
	if ([dts isKindOfClass:[NSArray class]]) {
		for (id item in (NSArray *)dts) {
			if ([item isKindOfClass:[NSString class]] &&
			    [(NSString *)item containsString:@"DualWide"]) {
				wants_dw = true;
				break;
			}
		}
	}
	if (!wants_dw) return res;

	Class dsc = objc_getClass("AVCaptureDeviceDiscoverySession");
	SEL all_sel = sel_registerName("allVideoDevices");
	if (dsc != Nil && [(id)dsc respondsToSelector:all_sel]) {
		NSArray *all_v = ((id (*)(id, SEL))objc_msgSend)((id)dsc, all_sel);
		for (id d in all_v) {
			if (cam05x_avdev_is_rear_dualwide(d)) {
				return @[ d ];
			}
		}
	}
	return res;
}

static void
cam05x_install_camera_hooks(void)
{
	static bool cap_done, zc_done, av_done;
	unsigned hooked = 0u;

	if (!cap_done) {
		Class cc = objc_getClass("CAMCaptureCapabilities");
		if (cc != Nil) {
			cap_done = true;
			hooked += cam05x_hook_cls(cc, "capabilities", '@', '@', (IMP)cam05x_cap_shared, &g_orig_cap_shared);
			hooked += cam05x_hook_inst(cc, "initWithHostProcess:", '@', '@', (IMP)cam05x_cap_init_host, &g_orig_cap_init_host);
			hooked += cam05x_hook_inst(cc, "isCameraSupportedForDevice:", 'B', 'c', (IMP)cam05x_cap_cam_supported_dev, NULL);
			hooked += cam05x_hook_inst(cc, "isCameraSupportedForDevicePosition:", 'B', 'c', (IMP)cam05x_cap_cam_supported_pos, NULL);
			hooked += cam05x_hook_inst(cc, "isZoomPlatterSupported", 'B', 'c', (IMP)cam05x_cap_ret_yes, NULL);
			hooked += cam05x_hook_inst(cc, "isZoomPlatterSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)cam05x_cap_platter_mode_pos, NULL);
			hooked += cam05x_hook_inst(cc, "isWideDualSupported", 'B', 'c', (IMP)cam05x_cap_ret_yes, NULL);
			hooked += cam05x_hook_inst(cc, "isBackWideDualSupported", 'B', 'c', (IMP)cam05x_cap_ret_yes, NULL);
			hooked += cam05x_hook_inst(cc, "isWideDualSupportedForDevicePosition:", 'B', 'c', (IMP)cam05x_cap_ret_back_only, NULL);
			hooked += cam05x_hook_inst(cc, "isWideDualSupportedForMode:devicePosition:videoConfiguration:videoStabilizationStrength:", 'B', 'c', (IMP)cam05x_cap_widedual_mode_pos, NULL);
			hooked += cam05x_hook_inst(cc, "isSuperWideSupported", 'B', 'c', (IMP)cam05x_cap_ret_yes, NULL);
			hooked += cam05x_hook_inst(cc, "isBackSuperWideSupported", 'B', 'c', (IMP)cam05x_cap_ret_yes, NULL);
			hooked += cam05x_hook_inst(cc, "isSuperWideSupportedForDevicePosition:", 'B', 'c', (IMP)cam05x_cap_ret_back_only, NULL);
			hooked += cam05x_hook_inst(cc, "isSuperWideSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)cam05x_cap_superwide_mode_pos, NULL);
			hooked += cam05x_hook_inst(cc, "isTelephotoSupported", 'B', 'c', (IMP)cam05x_cap_ret_no, NULL);
			hooked += cam05x_hook_inst(cc, "isBackTelephotoSupported", 'B', 'c', (IMP)cam05x_cap_ret_no, NULL);
			hooked += cam05x_hook_inst(cc, "isTelephotoSupportedForDevicePosition:", 'B', 'c', (IMP)cam05x_cap_ret_no_1, NULL);
			hooked += cam05x_hook_inst(cc, "isTelephotoSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)cam05x_cap_ret_no_3, NULL);
			hooked += cam05x_hook_inst(cc, "isDualSupported", 'B', 'c', (IMP)cam05x_cap_ret_no, NULL);
			hooked += cam05x_hook_inst(cc, "isBackDualSupported", 'B', 'c', (IMP)cam05x_cap_ret_no, NULL);
			hooked += cam05x_hook_inst(cc, "isDualSupportedForDevicePosition:", 'B', 'c', (IMP)cam05x_cap_ret_no_1, NULL);
			hooked += cam05x_hook_inst(cc, "isDualSupportedForMode:devicePosition:videoConfiguration:videoStabilizationStrength:", 'B', 'c', (IMP)cam05x_cap_ret_no_4, NULL);
			hooked += cam05x_hook_inst(cc, "isTripleCameraSupported", 'B', 'c', (IMP)cam05x_cap_ret_no, NULL);
			hooked += cam05x_hook_inst(cc, "isBackTripleCameraSupported", 'B', 'c', (IMP)cam05x_cap_ret_no, NULL);
			hooked += cam05x_hook_inst(cc, "isTripleCameraSupportedForDevicePosition:", 'B', 'c', (IMP)cam05x_cap_ret_no_1, NULL);
			hooked += cam05x_hook_inst(cc, "isTripleCameraSupportedForMode:devicePosition:videoConfiguration:videoStabilizationStrength:frontRearSimultaneousVideoEnabled:", 'B', 'c', (IMP)cam05x_cap_ret_no_5, NULL);
			hooked += cam05x_hook_inst(cc, "superWideDisplayZoomFactor", 'd', 'd', (IMP)cam05x_cap_sw_disp_zoom, NULL);
			hooked += cam05x_hook_inst(cc, "wideDisplayZoomFactor", 'd', 'd', (IMP)cam05x_cap_wide_disp_zoom, NULL);
			hooked += cam05x_hook_inst(cc, "wideDualCameraSwitchOverZoomFactorForDevicePosition:", 'd', 'd', (IMP)cam05x_cap_widedual_switchover_pos, NULL);
			hooked += cam05x_hook_inst(cc, "isZoomAllowedForMode:device:videoConfiguration:", 'B', 'c', (IMP)cam05x_cap_zoom_allowed_3, NULL);
			hooked += cam05x_hook_inst(cc, "isZoomAllowedForMode:device:videoConfiguration:videoStabilizationStrength:", 'B', 'c', (IMP)cam05x_cap_zoom_allowed_4, NULL);
			hooked += cam05x_hook_inst(cc, "maximumZoomFactorForMode:device:videoConfiguration:", 'd', 'd', (IMP)cam05x_cap_max_zoom_3, NULL);
			hooked += cam05x_hook_inst(cc, "maximumZoomFactorForMode:device:videoConfiguration:videoStabilizationStrength:", 'd', 'd', (IMP)cam05x_cap_max_zoom_4, NULL);
			hooked += cam05x_hook_inst(cc, "maximumZoomFactorForMode:device:videoConfiguration:videoStabilizationStrength:shouldResolveDevice:", 'd', 'd', (IMP)cam05x_cap_max_zoom_5, NULL);
			hooked += cam05x_hook_inst(cc, "defaultZoomFactorForMode:device:videoConfiguration:captureOrientation:", 'd', 'd', (IMP)cam05x_cap_def_zoom_4, NULL);
			hooked += cam05x_hook_inst(cc, "defaultZoomFactorForGraphConfiguration:captureOrientation:customLens:outputToExternalStorage:overrodeWithForcedZoomValue:", 'd', 'd', (IMP)cam05x_cap_def_zoom_graph_i27, NULL);
			hooked += cam05x_hook_inst(cc, "defaultZoomFactorForMode:device:videoConfiguration:captureOrientation:videoStabilizationStrength:videoEncodingBehavior:customLens:outputToExternalStorage:isTrueVideo:frontRearSimultaneousVideoEnabled:prefersHDR10BitVideo:smartFramingFieldOfView:overrodeWithForcedZoomValue:", 'd', 'd', (IMP)cam05x_cap_def_zoom_mode_i27, NULL);
			hooked += cam05x_hook_inst(cc, "isSupportedVideoConfiguration:forMode:device:", 'B', 'c', (IMP)cam05x_cap_vcfg3, &g_orig_cap_vcfg3);
			hooked += cam05x_hook_inst(cc, "isSupportedVideoConfiguration:forMode:device:trueVideoEnabled:frontRearSimultaneousVideoEnabled:", 'B', 'c', (IMP)cam05x_cap_vcfg5, &g_orig_cap_vcfg5);
			cam05x_logf("vayu_cam27_05x: CAMCaptureCapabilities hooked=%u\n", hooked);
		}
	}

	if (!zc_done) {
		Class zc = objc_getClass("CAMZoomControl");
		if (zc != Nil) {
			unsigned zh = 0u;
			zc_done = true;
			Class zcu = objc_getClass("CAMZoomControlUtilities");
			if (zcu != Nil) {
				zh += cam05x_hook_cls(zcu,
				    "shouldApplyContinuousZoomForMode:device:videoConfiguration:videoStabilizationStrength:frontRearSimultaneousVideoEnabled:zoomFactors:displayZoomFactors:",
				    'B', 'c', (IMP)cam05x_zcu_should_cont_i27, &g_orig_zcu_should_cont_i27);
				zh += cam05x_hook_cls(zcu,
				    "shouldApplyContinuousZoomForMode:device:videoConfiguration:videoStabilizationStrength:zoomFactors:displayZoomFactors:",
				    'B', 'c', (IMP)cam05x_zcu_should_cont_i16, &g_orig_zcu_should_cont_i16);
			}
			zh += cam05x_hook_inst(zc,
			    "configureForContinuousZoomWithZoomFactor:zoomPoints:createButtonForMaxZoomFactor:compactPlatterLayout:animated:",
			    'B', 'c', (IMP)cam05x_zc_cfg_cont_i27, &g_orig_zc_cfg_cont_i27);
			zh += cam05x_hook_inst(zc,
			    "_configureForControlMode:zoomFactor:zoomPoints:zoomFactors:displayZoomFactors:createButtonForMaxZoomFactor:zoomButtonContentType:compactPlatterLayout:animated:",
			    'v', 'v', (IMP)cam05x_zc_cfg_internal_i27, &g_orig_zc_cfg_internal_i27);
			zh += cam05x_hook_inst(zc,
			    "configureForToggleOnlyWithZoomFactor:displayZoomFactor:",
			    'v', 'v', (IMP)cam05x_zc_cfg_toggle2, &g_orig_zc_cfg_toggle2);
			zh += cam05x_hook_inst(zc,
			    "configureForSingleCameraToggleOnlyWithZoomFactor:minimumZoomFactor:displayMinimumZoomFactor:maximumZoomFactor:displayMaximumZoomFactor:",
			    'v', 'v', (IMP)cam05x_zc_cfg_single_toggle, &g_orig_zc_cfg_single_toggle);
			zh += cam05x_hook_inst(zc,
			    "configureForDualDeviceWithZoomFactor:minimumZoomFactor:displayMinimumZoomFactor:maximumZoomFactor:displayMaximumZoomFactor:dualCameraSwitchOverZoomFactor:displayDualCameraSwitchOverZoomFactor:",
			    'v', 'v', (IMP)cam05x_zc_cfg_dual, &g_orig_zc_cfg_dual);

			Class vf = objc_getClass("CAMViewfinderViewController");
			if (vf != Nil) {
				zh += cam05x_hook_inst(vf,
				    "zoomControl:didChangeSelectedButtonIndex:displayZoomFactor:",
				    'v', 'v', (IMP)cam05x_vf_sel_btn, &g_orig_vf_sel_btn);
				zh += cam05x_hook_inst(vf,
				    "zoomControl:didChangeZoomFactor:interactionType:",
				    'v', 'v', (IMP)cam05x_vf_chg_zoom, &g_orig_vf_chg_zoom);
			}
			cam05x_logf("vayu_cam27_05x: CAMZoomControl/Viewfinder hooked=%u\n", zh);
		}
	}

	if (!av_done) {
		Class avd = objc_getClass("AVCaptureFigVideoDevice");
		if (avd != Nil) {
			unsigned ah = 0u;
			av_done = true;
			ah += cam05x_hook_inst(avd, "displayVideoZoomFactorMultiplier", 'd', 'd', (IMP)cam05x_avdev_disp_mult, &g_orig_avdev_disp_mult);
			ah += cam05x_hook_inst(avd, "virtualDeviceSwitchOverVideoZoomFactors", '@', '@', (IMP)cam05x_avdev_switchovers, &g_orig_avdev_switchovers);
			ah += cam05x_hook_inst(avd, "dualCameraSwitchOverVideoZoomFactor", 'd', 'd', (IMP)cam05x_avdev_dual_sw, &g_orig_avdev_dual_sw);
			ah += cam05x_hook_inst(avd, "setVideoZoomFactor:", 'v', 'v', (IMP)cam05x_avdev_set_zoom, &g_orig_avdev_set_zoom);
			Class avds = objc_getClass("AVCaptureDeviceDiscoverySession");
			if (avds != Nil) {
				ah += cam05x_hook_inst(avds, "devices", '@', '@', (IMP)cam05x_avds_devices, &g_orig_avds_devices);
			}
			cam05x_logf("vayu_cam27_05x: AVFCapture hooked=%u\n", ah);
		}
	}
}

/* ========================================================================================== */
/* ROLE 2: cameracaptured (iOS 27 24A446 CMCapture FigCaptureSource DualWide Hooks)           */
/* ========================================================================================== */

static IMP g_orig_fcs_provider_init;
static IMP g_orig_fcs_backings_dicts;
static IMP g_orig_bw_stream_set_prop;

static void
cam05x_patch_fcs_attrs_dict(NSMutableDictionary *attrs, bool patch_dw, bool patch_flash)
{
	if (attrs == nil) return;
	if (patch_dw) {
		attrs[@"DeviceType"] = @(VAYU_C27_FCS_DEVTYPE_DUAL_WIDE);
		attrs[@"BravoSwitchOverVideoZoomFactors"] = @[ @(VAYU_C27_SWITCHOVER_INT) ];
		attrs[@"ConstituentDeviceTypes"] = @[ @(VAYU_C27_FCS_DEVTYPE_ULTRAWIDE),
		                                      @(VAYU_C27_FCS_DEVTYPE_WIDE) ];
		attrs[@"DisplayVideoZoomFactorMultiplier"] = @(VAYU_C27_DISPLAY_MULTIPLIER);
	}
	if (patch_flash) {
		attrs[@"FlashAvailable"] = @YES;
		attrs[@"TorchAvailable"] = @YES;
		attrs[@"HasFlash"] = @YES;
		attrs[@"HasTorch"] = @YES;
	}
}

static NSArray *
cam05x_patch_source_info_array(NSArray *orig)
{
	if (orig == nil || ![orig isKindOfClass:[NSArray class]] || [orig count] == 0u) {
		return orig;
	}
	NSMutableArray *out = [orig mutableCopy];
	unsigned dw_patched = 0u, fl_patched = 0u;
	NSUInteger cnt = [orig count];

	for (NSUInteger i = 0u; i < cnt; i++) {
		id entry = orig[i];
		if (![entry isKindOfClass:[NSDictionary class]]) continue;
		NSDictionary *d = (NSDictionary *)entry;
		NSDictionary *ad = [d[@"Attributes"] isKindOfClass:[NSDictionary class]] ?
		    (NSDictionary *)d[@"Attributes"] : d;

		NSString *uid = [ad[@"UniqueID"] isKindOfClass:[NSString class]] ? ad[@"UniqueID"] :
		    ([d[@"UniqueID"] isKindOfClass:[NSString class]] ? d[@"UniqueID"] : nil);
		NSNumber *dt_num = [ad[@"DeviceType"] isKindOfClass:[NSNumber class]] ? ad[@"DeviceType"] :
		    ([d[@"DeviceType"] isKindOfClass:[NSNumber class]] ? d[@"DeviceType"] : nil);
		NSNumber *pos_num = [ad[@"Position"] isKindOfClass:[NSNumber class]] ? ad[@"Position"] :
		    ([d[@"Position"] isKindOfClass:[NSNumber class]] ? d[@"Position"] : nil);

		const char *uid_c = uid != nil ? [uid UTF8String] : NULL;
		int dt_val = dt_num != nil ? [dt_num intValue] : -1;
		int pos_val = pos_num != nil ? [pos_num intValue] : 0;

		bool do_dw = vayu_cam27_05x_is_dualwide_fcs_dict(uid_c, dt_val);
		bool do_fl = g_has_torch && vayu_cam27_05x_is_rear_fcs_source(uid_c, pos_val);
		if (!do_dw && !do_fl) continue;

		NSMutableDictionary *dm = [d mutableCopy];
		if (ad != d) {
			NSMutableDictionary *am = [ad mutableCopy];
			cam05x_patch_fcs_attrs_dict(am, do_dw, do_fl);
			dm[@"Attributes"] = am;
		} else {
			cam05x_patch_fcs_attrs_dict(dm, do_dw, do_fl);
		}
		out[i] = dm;
		if (do_dw) dw_patched++;
		if (do_fl) fl_patched++;
	}

	if (dw_patched > 0u || fl_patched > 0u) {
		cam05x_logf("vayu_cam27_05x: cameracaptured patched FigCaptureSource dicts dualwide=%u flash=%u of %lu\n",
		    dw_patched, fl_patched, (unsigned long)cnt);
		return [out copy];
	}
	return orig;
}

/* iOS 27 (24A446) -[FigCaptureSourceBackingsProvider initWithSourceInfoDictionaries:commonSettings:] */
static id
cam05x_fcs_provider_init(id self, SEL _cmd, NSArray *dicts, id common_settings)
{
	NSArray *patched = g_cfg.enabled ? cam05x_patch_source_info_array(dicts) : dicts;
	if (g_orig_fcs_provider_init != NULL) {
		return ((id (*)(id, SEL, id, id))g_orig_fcs_provider_init)(self, _cmd, patched, common_settings);
	}
	return self;
}

/* Legacy fallback: -[FigCaptureSourceBackings sourceInfoDictionaries] */
static id
cam05x_fcs_backings_dicts(id self, SEL _cmd)
{
	NSArray *orig = g_orig_fcs_backings_dicts != NULL ?
	    ((id (*)(id, SEL))g_orig_fcs_backings_dicts)(self, _cmd) : nil;
	return g_cfg.enabled ? cam05x_patch_source_info_array(orig) : orig;
}

/* Track ZoomFactor writes on BWFigCaptureStream in cameracaptured */
static int
cam05x_bw_stream_set_prop(id self, SEL _cmd, NSString *prop, id val)
{
	static uint32_t last_hw = 0u;
	if (g_cfg.enabled && [prop isKindOfClass:[NSString class]] &&
	    [prop isEqualToString:@"ZoomFactor"] && [val isKindOfClass:[NSNumber class]]) {
		double z = [(NSNumber *)val doubleValue];
		struct vayu_cam27_05x_sensor_switch sw =
		    vayu_cam27_05x_map_logical_zoom(z, VAYU_C27_MAX_ZOOM_PHOTO);
		if (sw.hw_sensor_id != last_hw) {
			last_hw = sw.hw_sensor_id;
			cam05x_logf("vayu_cam27_05x: cameracaptured ZoomFactor=%.2f -> sensor %u (role=%u dig=%.2f)\n",
			    z, sw.hw_sensor_id, sw.role_index, (double)sw.digital_zoom);
		}
		cam05x_write_lens_ipc(sw.hw_sensor_id, sw.digital_zoom);
	}
	if (g_orig_bw_stream_set_prop != NULL) {
		return ((int (*)(id, SEL, id, id))g_orig_bw_stream_set_prop)(self, _cmd, prop, val);
	}
	return 0;
}

static void
cam05x_install_daemon_hooks(void)
{
	static bool provider_done, legacy_done, stream_done;

	if (!provider_done) {
		Class fbp = objc_getClass("FigCaptureSourceBackingsProvider");
		if (fbp != Nil) {
			provider_done = true;
			unsigned h = cam05x_hook_inst(fbp,
			    "initWithSourceInfoDictionaries:commonSettings:",
			    '@', '@', (IMP)cam05x_fcs_provider_init, &g_orig_fcs_provider_init);
			cam05x_logf("vayu_cam27_05x: FigCaptureSourceBackingsProvider hooked=%u\n", h);
		}
	}
	if (!legacy_done) {
		Class fb = objc_getClass("FigCaptureSourceBackings");
		if (fb != Nil) {
			legacy_done = true;
			(void)cam05x_hook_inst(fb, "sourceInfoDictionaries", '@', '@',
			    (IMP)cam05x_fcs_backings_dicts, &g_orig_fcs_backings_dicts);
		}
	}
	if (!stream_done) {
		Class bws = objc_getClass("BWFigCaptureStream");
		if (bws != Nil) {
			stream_done = true;
			(void)cam05x_hook_inst(bws, "setProperty:value:", 'i', 'q',
			    (IMP)cam05x_bw_stream_set_prop, &g_orig_bw_stream_set_prop);
		}
	}
}

/* ---- dyld image callback & constructor --------------------------------------------------- */

static void
cam05x_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (!g_cfg.enabled) return;
	if (g_role == VAYU_C27_PROC_CAMERA) {
		cam05x_install_camera_hooks();
	} else if (g_role == VAYU_C27_PROC_CAMERACAPTURED) {
		cam05x_install_daemon_hooks();
	}
}

__attribute__((constructor))
static void
vayu_cam27_05x_f47_init(void)
{
	const char *pname = getprogname();
	g_proc_name = (pname != NULL && pname[0] != '\0') ? pname : "?";
	g_role = vayu_cam27_05x_classify_proc(g_proc_name);
	if (g_role == VAYU_C27_PROC_NONE) {
		return; /* Never touch any process other than Camera / cameracaptured */
	}

	char ba[8192];
	size_t bsz = sizeof(ba) - 1u;
	memset(ba, 0, sizeof(ba));
	errno = 0;
	int rc = sysctlbyname("kern.bootargs", ba, &bsz, NULL, 0);
	int err = errno;
	bool sysctl_eperm = (rc != 0 || ba[0] == '\0');

	uint8_t pbuf[4096];
	size_t plen = 0u;
	if (!sysctl_eperm) {
		ba[bsz < sizeof(ba) ? bsz : sizeof(ba) - 1u] = '\0';
	} else {
		/* Seatbelt EPERM fallback: check root-staged opt-in marker plist ONLY */
		plen = cam05x_read_file_small(VAYU_C27_OPTIN_PLIST_SYS, pbuf, sizeof(pbuf));
		if (plen == 0u) {
			plen = cam05x_read_file_small(VAYU_C27_OPTIN_PLIST_TMP, pbuf, sizeof(pbuf));
		}
	}

	vayu_cam27_05x_cfg_resolve(sysctl_eperm ? NULL : ba, sysctl_eperm, pbuf, plen, &g_cfg);
	g_has_torch = (access("/dev/hakios-torch", F_OK) == 0);

	cam05x_logf("vayu_cam27_05x: init proc=%s enabled=%d eperm_plist=%d sysctl_rc=%d errno=%d plist_len=%zu torch=%d\n",
	    g_proc_name, g_cfg.enabled ? 1 : 0, g_cfg.from_eperm_plist ? 1 : 0,
	    rc, err, plen, g_has_torch ? 1 : 0);

	if (!g_cfg.enabled) {
		return; /* Strictly default-0 NO-OP */
	}

	/* Seed launch default (1x Wide IMX582) on Camera launch so never stuck on 0.5x */
	if (g_role == VAYU_C27_PROC_CAMERA) {
		struct vayu_cam27_05x_sensor_switch def = vayu_cam27_05x_launch_default();
		cam05x_write_lens_ipc(def.hw_sensor_id, def.digital_zoom);
	}

	_dyld_register_func_for_add_image(cam05x_image_added);
}
