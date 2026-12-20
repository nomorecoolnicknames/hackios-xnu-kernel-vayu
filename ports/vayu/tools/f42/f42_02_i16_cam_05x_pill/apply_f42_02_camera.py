#!/usr/bin/env python3
"""
apply_f42_02_camera.py — Brace-checked, 2-pass idempotent patcher for HakiOS F42-02:
iOS 16.5 Camera [0.5x | 1x] Dual-Wide Zoom Pill + Preview Hygiene.

Applies cleanly ON TOP OF F41-02-patched i16-f12/ul/userland/src/:
  1. Installs cam_05x_f42_logic.h into <userland_src>/cam_05x_f42_logic.h.
  2. Patches inject_app.c:
     (a) Dynamic dlsym + GOT rebind + safe ARM64 relocating inline detour for
         AVGestaltGetBoolAnswer / AVGestaltGetBoolAnswerWithDefault /
         AVGestaltGetFloatAnswerWithDefault (4 AVGQ* DualWide keys, zero private
         link deps, zero dyld4 breakage, strictly opt-in behind vayu_cam_05x=1 +
         vayu_cam_05x_f41=1|vayu_cam_05x_f42=1);
     (b) Logs ALL CAMCaptureCapabilities selector hits/misses/skips & ivar
         resolutions + hooks missing selectors (zoomControlSupported,
         significantZoomFactorsForMode:device:, zoomControlDisplayMode,
         defaultZoomFactorForMode:device:videoConfiguration:captureOrientation:,
         maximumZoomFactorForMode:device:videoConfiguration:shouldDisableZoom:,
         supportedSuperWideLogicalZoomFactor, backSuperWideLogicalZoomFactor,
         isBackDualWideSupported, etc.);
     (c) Hooks AVCaptureFigVideoDevice (virtualDeviceSwitchOverVideoZoomFactors,
         minAvailableVideoZoomFactor, displayVideoZoomFactorMultiplier) and logs
         AVCaptureDeviceDiscoverySession devices;
     (d) Hooks CAMZoomControl (configureForDualDeviceWithZoomFactor:...,
         configureForToggleOnlyWithZoomFactor:..., _setZoomFactors:...) and
         CAMViewfinderViewController (zoomControl:didChangeSelectedButtonIndex:...,
         zoomControl:didChangeZoomFactor:interactionType:,
         toggleBetweenZoomFactorsForZoomControl:) to promote single [1.0] to
         [0.5x | 1x] and drive zero-freeze OV8856 <-> IMX582 lens handoff.
  3. Patches camera_device.c:
     (c) Populates BravoSwitchOverVideoZoomFactors (@[@2]),
         SupportedConstituentDeviceTypes / ConstituentDeviceTypes (@[@7,@2]),
         and DeviceType (@(8)) in sync_group (sg_props / sg_copy_property);
     (d) Adds handler-checked vayu_select_sensor guard + zero-freeze in-stream
         OV8856 <-> IMX582 rear sensor switch fallback in worker() when
         !vayu_dualwide_session;
     (e) Logs st.mean[1], exposure_lines, gain, y[0..3], center on first 3
         preview frames in deliver().
  4. Patches inject_media.c:
     (c) Hooks -[FigCaptureSourceBackings sourceInfoDictionaries] (opt-in) to
         populate BravoSwitchOverVideoZoomFactors=@[@2], DeviceType=8, and
         SupportedConstituentDeviceTypes=@[@7,@2] on built-in_video:6.
  5. Patches camera_isp.c:
     (e) Adds explicit isp->fast.preview_half + dimension/pointer bounds guard
         around vayu_f41_preview_downscale_nv12() in isp_render_nv12_half().

All new behavior is strictly default-off (=0) unless enabled via boot-args.
"""

import argparse
import os
import shutil
import sys


def check_c_braces(src: str, path: str) -> None:
    """Lexical C brace-balance checker (ignores //, /* */, strings, char literals)."""
    depth = 0
    line = 1
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        if c == "\n":
            line += 1
            i += 1
        elif c == "/" and i + 1 < n and src[i + 1] == "/":
            i += 2
            while i < n and src[i] != "\n":
                i += 1
        elif c == "/" and i + 1 < n and src[i + 1] == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                if src[i] == "\n":
                    line += 1
                i += 1
            i += 2
        elif c == '"' or c == "'":
            q = c
            i += 1
            while i < n and src[i] != q:
                if src[i] == "\\":
                    i += 2
                    continue
                if src[i] == "\n":
                    line += 1
                i += 1
            i += 1
        elif c == "{":
            depth += 1
            i += 1
        elif c == "}":
            depth -= 1
            if depth < 0:
                raise RuntimeError(f"{path}:{line}: negative brace depth")
            i += 1
        else:
            i += 1
    if depth != 0:
        raise RuntimeError(f"{path}: unbalanced braces at EOF (depth={depth})")


def replace_once(src: str, anchor: str, replacement: str, sentinel: str, label: str) -> tuple[str, bool]:
    if sentinel in src:
        return src, False
    count = src.count(anchor)
    if count != 1:
        raise RuntimeError(f"[{label}] anchor matched {count} times (expected 1):\n{anchor[:240]!r}")
    return src.replace(anchor, replacement, 1), True


# ---------------------------------------------------------------------------
# 1. inject_app.c: AVGestalt + verbose CAMCaptureCapabilities + AVCaptureFigVideoDevice + CAMZoomControl
# ---------------------------------------------------------------------------

INJECT_APP_INCLUDE_ANCHOR = '#include "cam_05x_ui_logic.h" /* f41_02_inject_app_hdr */\n'
INJECT_APP_INCLUDE_REPL = (
    '#include "cam_05x_ui_logic.h" /* f41_02_inject_app_hdr */\n'
    '#include "cam_05x_f42_logic.h" /* f42_02_inject_app_hdr */\n'
    '#include <mach/mach.h>\n'
    '#include <libkern/OSCacheControl.h>\n'
    '#include <sys/mman.h>\n'
)

INJECT_APP_F41_BLOCK_ANCHOR = '''/* f41_02_cam_05x_helpers */
static IMP vayu_f41_orig_cap_init_host;

static void
vayu_f41_patch_cap_ivars(id self)
{
\tClass cc;
\tif (self == NULL) {
\t\treturn;
\t}
\tcc = object_getClass(self);
\tif (cc == Nil) {
\t\treturn;
\t}
\tfor (size_t i = 0; i < VAYU_CAM_05X_IVAR_PATCH_COUNT; i++) {
\t\tIvar iv = class_getInstanceVariable(cc, vayu_cam_05x_ivar_patches[i].name);
\t\tif (iv != NULL) {
\t\t\tptrdiff_t off = ivar_getOffset(iv);
\t\t\tif (off > 0) {
\t\t\t\tvayu_cam_05x_apply_ivar_at((void *)self, off, &vayu_cam_05x_ivar_patches[i]);
\t\t\t}
\t\t}
\t}
}

static id
vayu_f41_cap_init_host(id self, SEL _cmd, long host_proc)
{
\tid obj = ((id (*)(id, SEL, long))vayu_f41_orig_cap_init_host)(self, _cmd, host_proc);
\tif (obj != NULL) {
\t\tvayu_f41_patch_cap_ivars(obj);
\t}
\treturn obj;
}

static BOOL vayu_f41_imp_yes(id _s, SEL _c) { (void)_s; (void)_c; return YES; }
static BOOL vayu_f41_imp_no(id _s, SEL _c) { (void)_s; (void)_c; return NO; }
static BOOL vayu_f41_imp_no1(id _s, SEL _c, long a) { (void)_s; (void)_c; (void)a; return NO; }
static BOOL vayu_f41_imp_no3(id _s, SEL _c, long a, long b, long d) { (void)_s; (void)_c; (void)a; (void)b; (void)d; return NO; }
static BOOL vayu_f41_imp_back_pos(id _s, SEL _c, long pos) { (void)_s; (void)_c; return pos == VAYU_CAM_POS_BACK; }
static BOOL vayu_f41_imp_platter_mode_pos(id _s, SEL _c, long mode, long pos) {
\t(void)_s; (void)_c;
\treturn vayu_cam_05x_is_zoom_platter_for_mode_pos(mode, pos) ? YES : NO;
}
static BOOL vayu_f41_imp_widedual_mode(id _s, SEL _c, long mode, long pos, long vcfg) {
\t(void)_s; (void)_c; (void)vcfg;
\treturn vayu_cam_05x_is_wide_dual_for_mode_pos(mode, pos) ? YES : NO;
}
static BOOL vayu_f41_imp_superwide_mode(id _s, SEL _c, long mode, long pos, long vcfg) {
\t(void)_s; (void)_c; (void)vcfg;
\treturn vayu_cam_05x_is_super_wide_for_mode_pos(mode, pos) ? YES : NO;
}
static long vayu_f41_imp_dial_style(id _s, SEL _c) { (void)_s; (void)_c; return vayu_cam_05x_zoom_dial_style(); }
static long vayu_f41_imp_uw_fl(id _s, SEL _c) { (void)_s; (void)_c; return 13L; }
static long vayu_f41_imp_wide_fl(id _s, SEL _c) { (void)_s; (void)_c; return 26L; }
static double vayu_f41_imp_sw_pos_d(id _s, SEL _c, long pos) { (void)_s; (void)_c; return vayu_cam_05x_switchover_zoom(pos); }
static float  vayu_f41_imp_sw_pos_f(id _s, SEL _c, long pos) { (void)_s; (void)_c; return (float)vayu_cam_05x_switchover_zoom(pos); }
static double vayu_f41_imp_sw2_d(id _s, SEL _c) { (void)_s; (void)_c; return 2.0; }
static float  vayu_f41_imp_sw2_f(id _s, SEL _c) { (void)_s; (void)_c; return 2.0f; }
static double vayu_f41_imp_disp_uw_d(id _s, SEL _c) { (void)_s; (void)_c; return 0.5; }
static double vayu_f41_imp_disp_wide_d(id _s, SEL _c) { (void)_s; (void)_c; return 1.0; }
static double vayu_f41_imp_max_photo_d(id _s, SEL _c) { (void)_s; (void)_c; return 10.0; }
static double vayu_f41_imp_max_video_d(id _s, SEL _c) { (void)_s; (void)_c; return 6.0; }

static unsigned
vayu_f41_hook_sel(Class cc, const char *sel_name, char expect0, char expect1, IMP imp)
{
\tMethod m = class_getInstanceMethod(cc, sel_registerName(sel_name));
\tconst char *enc;
\tif (m == NULL) {
\t\treturn 0;
\t}
\tenc = method_getTypeEncoding(m);
\tif (enc == NULL || (enc[0] != expect0 && enc[0] != expect1)) {
\t\treturn 0;
\t}
\tmethod_setImplementation(m, imp);
\treturn 1;
}

static unsigned
vayu_f41_install_cam_05x_hooks(Class cc)
{
\tunsigned hooked = 0;
\tMethod minit = class_getInstanceMethod(cc, sel_registerName("initWithHostProcess:"));
\tif (minit != NULL && vayu_f41_orig_cap_init_host == NULL) {
\t\tvayu_f41_orig_cap_init_host = method_setImplementation(minit, (IMP)vayu_f41_cap_init_host);
\t\thooked++;
\t}
\tstatic const char *const yes_sels[] = {
\t\t"isBackSuperWideSupported", "backSuperWideSupported", "isSuperWideSupported",
\t\t"isBackWideDualSupported", "backWideDualSupported", "isWideDualSupported", "wideDualSupported",
\t\t"isZoomPlatterSupported",
\t\tNULL
\t};
\tstatic const char *const no0_sels[] = {
\t\t"isBackDualSupported", "isBackTelephotoSupported", "isBackTripleCameraSupported",
\t\t"isDualSupported", "isTelephotoSupported", "isTripleCameraSupported",
\t\tNULL
\t};
\tstatic const char *const no1_sels[] = {
\t\t"isDualSupportedForDevicePosition:",
\t\t"isTelephotoSupportedForDevicePosition:",
\t\t"isTripleCameraSupportedForDevicePosition:",
\t\tNULL
\t};
\tstatic const char *const no3_sels[] = {
\t\t"isDualSupportedForMode:devicePosition:videoConfiguration:",
\t\t"isTelephotoSupportedForMode:devicePosition:videoConfiguration:",
\t\t"isTripleCameraSupportedForMode:devicePosition:videoConfiguration:",
\t\tNULL
\t};
\tfor (int i = 0; yes_sels[i] != NULL; i++) {
\t\thooked += vayu_f41_hook_sel(cc, yes_sels[i], 'B', 'c', (IMP)vayu_f41_imp_yes);
\t}
\tfor (int i = 0; no0_sels[i] != NULL; i++) {
\t\thooked += vayu_f41_hook_sel(cc, no0_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no);
\t}
\tfor (int i = 0; no1_sels[i] != NULL; i++) {
\t\thooked += vayu_f41_hook_sel(cc, no1_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no1);
\t}
\tfor (int i = 0; no3_sels[i] != NULL; i++) {
\t\thooked += vayu_f41_hook_sel(cc, no3_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no3);
\t}
\thooked += vayu_f41_hook_sel(cc, "isSuperWideSupportedForDevicePosition:", 'B', 'c', (IMP)vayu_f41_imp_back_pos);
\thooked += vayu_f41_hook_sel(cc, "isWideDualSupportedForDevicePosition:", 'B', 'c', (IMP)vayu_f41_imp_back_pos);
\thooked += vayu_f41_hook_sel(cc, "isZoomPlatterSupportedForMode:devicePosition:", 'B', 'c', (IMP)vayu_f41_imp_platter_mode_pos);
\thooked += vayu_f41_hook_sel(cc, "isWideDualSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)vayu_f41_imp_widedual_mode);
\thooked += vayu_f41_hook_sel(cc, "isSuperWideSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)vayu_f41_imp_superwide_mode);
\thooked += vayu_f41_hook_sel(cc, "zoomDialStyle", 'q', 'l', (IMP)vayu_f41_imp_dial_style);
\thooked += vayu_f41_hook_sel(cc, "backSuperWideFocalLengthDisplayValue", 'q', 'l', (IMP)vayu_f41_imp_uw_fl);
\thooked += vayu_f41_hook_sel(cc, "backWideFocalLengthDisplayValue", 'q', 'l', (IMP)vayu_f41_imp_wide_fl);
\thooked += vayu_f41_hook_sel(cc, "superWideDisplayZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_disp_uw_d);
\thooked += vayu_f41_hook_sel(cc, "wideDisplayZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_disp_wide_d);
\thooked += vayu_f41_hook_sel(cc, "_backDualPhotoModeMaximumZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_max_photo_d);
\thooked += vayu_f41_hook_sel(cc, "_backDualVideoModeMaximumZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_max_video_d);
\t{
\t\tstatic const char *const sw_pos_sels[] = {
\t\t\t"wideDualCameraSwitchOverZoomFactorForDevicePosition:",
\t\t\t"superWideToWideZoomFactorForDevicePosition:",
\t\t\tNULL
\t\t};
\t\tfor (int i = 0; sw_pos_sels[i] != NULL; i++) {
\t\t\tMethod m = class_getInstanceMethod(cc, sel_registerName(sw_pos_sels[i]));
\t\t\tif (m != NULL) {
\t\t\t\tconst char *enc = method_getTypeEncoding(m);
\t\t\t\tif (enc && (enc[0] == 'd' || enc[0] == 'f')) {
\t\t\t\t\tmethod_setImplementation(m, enc[0] == 'd' ? (IMP)vayu_f41_imp_sw_pos_d : (IMP)vayu_f41_imp_sw_pos_f);
\t\t\t\t\thooked++;
\t\t\t\t}
\t\t\t}
\t\t}
\t}
\t{
\t\tMethod m = class_getInstanceMethod(cc, sel_registerName("_backWideDualCameraSwitchOverZoomFactor"));
\t\tif (m != NULL) {
\t\t\tconst char *enc = method_getTypeEncoding(m);
\t\t\tif (enc && (enc[0] == 'd' || enc[0] == 'f')) {
\t\t\t\tmethod_setImplementation(m, enc[0] == 'd' ? (IMP)vayu_f41_imp_sw2_d : (IMP)vayu_f41_imp_sw2_f);
\t\t\t\thooked++;
\t\t\t}
\t\t}
\t}
\treturn hooked;
}'''

INJECT_APP_F42_BLOCK_REPL = '''/* f41_02_cam_05x_helpers + f42_02_cam_05x_pill */
static void say(const char *text, size_t length);

static void
vayu_f42_logf(const char *fmt, ...)
{
\tchar buf[384];
\tva_list ap;
\tint n;
\tva_start(ap, fmt);
\tn = vsnprintf(buf, sizeof(buf), fmt, ap);
\tva_end(ap);
\tif (n > 0) {
\t\tsize_t len = (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1);
\t\tsay(buf, len);
\t}
}

static id
vayu_f42_nsnum_int(int v)
{
\tClass cls = objc_getClass("NSNumber");
\tif (cls == Nil) return NULL;
\treturn ((id (*)(Class, SEL, int))objc_msgSend)(cls, sel_registerName("numberWithInt:"), v);
}

static id
vayu_f42_nsnum_double(double v)
{
\tClass cls = objc_getClass("NSNumber");
\tif (cls == Nil) return NULL;
\treturn ((id (*)(Class, SEL, double))objc_msgSend)(cls, sel_registerName("numberWithDouble:"), v);
}

static id
vayu_f42_nsarray_objs(const id *objs, unsigned long cnt)
{
\tClass cls = objc_getClass("NSArray");
\tif (cls == Nil || objs == NULL || cnt == 0) return NULL;
\treturn ((id (*)(Class, SEL, const id *, unsigned long))objc_msgSend)(
\t    cls, sel_registerName("arrayWithObjects:count:"), objs, cnt);
}

static void
vayu_f42_write_lens_ipc(uint32_t sensor, float dig_zoom)
{
\tchar line[48];
\tint n = vayu_f42_lens_ipc_format(sensor, dig_zoom, line, sizeof(line));
\tif (n <= 0) return;
\tint fd = open(VAYU_F42_LENS_IPC_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
\tif (fd >= 0) {
\t\t(void)write(fd, line, (size_t)n);
\t\tclose(fd);
\t}
}

/* ---- (a) Dynamic AVGestalt hook (GOT rebind + safe ARM64 relocating detour) ---- */

static CFStringRef vayu_f42_avgq_syms[4];
static unsigned vayu_f42_avgq_logged_mask;
static Boolean (*vayu_f42_orig_avgq_bool)(CFStringRef);
static Boolean (*vayu_f42_orig_avgq_bool_def)(CFStringRef, Boolean);
static float   (*vayu_f42_orig_avgq_flt_def)(CFStringRef, float);

static bool
vayu_f42_match_avgq_bool_cf(CFStringRef key, bool *out_val, const char **out_name, unsigned *out_bit)
{
\tif (key == NULL) return false;
\tstatic const char *const names[3] = {
\t\t"AVGQDeviceHasAggregateCamera",
\t\t"AVGQRearFacingCameraSuperWideCameraCapability",
\t\t"AVGQRearFacingTelephotoCameraCapability",
\t};
\tstatic const bool vals[3] = { true, true, false };
\tfor (unsigned i = 0; i < 3u; i++) {
\t\tif (vayu_f42_avgq_syms[i] != NULL &&
\t\t    (key == vayu_f42_avgq_syms[i] || CFEqual(key, vayu_f42_avgq_syms[i]))) {
\t\t\t*out_val = vals[i];
\t\t\t*out_name = names[i];
\t\t\t*out_bit = i;
\t\t\treturn true;
\t\t}
\t}
\tchar cbuf[160];
\tif (CFGetTypeID(key) == CFStringGetTypeID() &&
\t    CFStringGetCString(key, cbuf, sizeof(cbuf), kCFStringEncodingUTF8)) {
\t\tenum vayu_f42_avgq_id aid = VAYU_F42_AVGQ_NONE;
\t\tif (vayu_f42_avgq_match_bool_cstr(cbuf, out_val, &aid)) {
\t\t\tunsigned idx = (aid >= 1 && aid <= 3) ? (unsigned)(aid - 1) : 0u;
\t\t\t*out_name = names[idx];
\t\t\t*out_bit = idx;
\t\t\treturn true;
\t\t}
\t}
\treturn false;
}

static bool
vayu_f42_match_avgq_float_cf(CFStringRef key, float *out_val)
{
\tif (key == NULL) return false;
\tif (vayu_f42_avgq_syms[3] != NULL &&
\t    (key == vayu_f42_avgq_syms[3] || CFEqual(key, vayu_f42_avgq_syms[3]))) {
\t\t*out_val = (float)VAYU_F42_SWITCHOVER_ZOOM;
\t\treturn true;
\t}
\tchar cbuf[160];
\tif (CFGetTypeID(key) == CFStringGetTypeID() &&
\t    CFStringGetCString(key, cbuf, sizeof(cbuf), kCFStringEncodingUTF8)) {
\t\treturn vayu_f42_avgq_match_float_cstr(cbuf, out_val, NULL);
\t}
\treturn false;
}

static Boolean
vayu_f42_hook_avgq_bool(CFStringRef key)
{
\tbool val = false;
\tconst char *kname = NULL;
\tunsigned bit = 0;
\tif (vayu_f42_match_avgq_bool_cf(key, &val, &kname, &bit)) {
\t\tif ((vayu_f42_avgq_logged_mask & (1u << bit)) == 0) {
\t\t\tvayu_f42_avgq_logged_mask |= (1u << bit);
\t\t\tvayu_f42_logf("vayu_cam_05x_f42: AVGestaltGetBoolAnswer(%s) -> %s\\n",
\t\t\t    kname, val ? "YES" : "NO");
\t\t}
\t\treturn val ? true : false;
\t}
\treturn vayu_f42_orig_avgq_bool != NULL ? vayu_f42_orig_avgq_bool(key) : false;
}

static Boolean
vayu_f42_hook_avgq_bool_def(CFStringRef key, Boolean defval)
{
\tbool val = false;
\tconst char *kname = NULL;
\tunsigned bit = 0;
\tif (vayu_f42_match_avgq_bool_cf(key, &val, &kname, &bit)) {
\t\tif ((vayu_f42_avgq_logged_mask & (1u << (bit + 8u))) == 0) {
\t\t\tvayu_f42_avgq_logged_mask |= (1u << (bit + 8u));
\t\t\tvayu_f42_logf("vayu_cam_05x_f42: AVGestaltGetBoolAnswerWithDefault(%s) -> %s\\n",
\t\t\t    kname, val ? "YES" : "NO");
\t\t}
\t\treturn val ? true : false;
\t}
\treturn vayu_f42_orig_avgq_bool_def != NULL ? vayu_f42_orig_avgq_bool_def(key, defval) : defval;
}

static float
vayu_f42_hook_avgq_flt_def(CFStringRef key, float defval)
{
\tfloat val = 1.0f;
\tif (vayu_f42_match_avgq_float_cf(key, &val)) {
\t\tif ((vayu_f42_avgq_logged_mask & (1u << 4u)) == 0) {
\t\t\tvayu_f42_avgq_logged_mask |= (1u << 4u);
\t\t\tvayu_f42_logf("vayu_cam_05x_f42: AVGestaltGetFloatAnswerWithDefault(SuperWideToWideRelZoom, def=%.2f) -> %.2f\\n",
\t\t\t    (double)defval, (double)val);
\t\t}
\t\treturn val;
\t}
\treturn vayu_f42_orig_avgq_flt_def != NULL ? vayu_f42_orig_avgq_flt_def(key, defval) : defval;
}

#if defined(__aarch64__)
/* Isolated 16 KB aligned signed __TEXT page for ARM64 trampolines (never shares page with installer) */
__attribute__((naked, noinline, aligned(16384), used))
static void
vayu_f42_tramp_page(void)
{
\t__asm__ volatile(
\t\t".rept 4095\\n\\t"
\t\t"nop\\n\\t"
\t\t".endr\\n\\t"
\t\t"ret\\n\\t"
\t);
}

static bool
vayu_f42_patch_code_range(uintptr_t addr, const void *data, size_t len)
{
\tsize_t ps = (size_t)getpagesize();
\tuintptr_t page0 = addr & ~(uintptr_t)(ps - 1u);
\tuintptr_t page1 = (addr + len - 1u) & ~(uintptr_t)(ps - 1u);
\tsize_t span = (size_t)(page1 - page0) + ps;
\tuintptr_t self_page = ((uintptr_t)&vayu_f42_patch_code_range) & ~(uintptr_t)(ps - 1u);

\tif (page0 == self_page || page1 == self_page) {
\t\treturn false;
\t}
\tkern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)page0, (vm_size_t)span, FALSE,
\t    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
\tif (kr != KERN_SUCCESS) {
\t\tif (mprotect((void *)page0, span, PROT_READ | PROT_WRITE) != 0) {
\t\t\treturn false;
\t\t}
\t}
\tmemcpy((void *)addr, data, len);
\tsys_icache_invalidate((void *)addr, len);
\t(void)vm_protect(mach_task_self(), (vm_address_t)page0, (vm_size_t)span, FALSE,
\t    VM_PROT_READ | VM_PROT_EXECUTE);
\treturn true;
}

static bool
vayu_f42_install_arm64_detour(const char *label, void *target_fn, void *replacement_fn,
    unsigned slot_idx, void **orig_out)
{
\tuint32_t orig_insns[4];
\tuint32_t tramp[VAYU_F42_ARM64_TRAMP_MAX_WORDS];
\tuint32_t detour[4];
\tsize_t tramp_words = 0;
\tuintptr_t tramp_addr;
\tenum vayu_f42_arm64_status st;

\tif (target_fn == NULL || replacement_fn == NULL || orig_out == NULL || slot_idx >= 8u) {
\t\treturn false;
\t}
\tmemcpy(orig_insns, target_fn, sizeof(orig_insns));
\tst = vayu_f42_arm64_build_trampoline((uint64_t)(uintptr_t)target_fn, orig_insns,
\t    tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &tramp_words);
\tif (st != VAYU_F42_ARM64_OK) {
\t\tvayu_f42_logf("vayu_cam_05x_f42: detour SKIP %s (status=%d insns=%08x %08x %08x %08x)\\n",
\t\t    label, (int)st, orig_insns[0], orig_insns[1], orig_insns[2], orig_insns[3]);
\t\treturn false;
\t}
\ttramp_addr = (uintptr_t)&vayu_f42_tramp_page + (uintptr_t)slot_idx * 256u;
\tif (!vayu_f42_patch_code_range(tramp_addr, tramp, tramp_words * sizeof(uint32_t))) {
\t\tvayu_f42_logf("vayu_cam_05x_f42: detour FAIL %s (tramp page protect)\\n", label);
\t\treturn false;
\t}
\tvayu_f42_arm64_encode_detour((uint64_t)(uintptr_t)replacement_fn, detour);
\tif (!vayu_f42_patch_code_range((uintptr_t)target_fn, detour, sizeof(detour))) {
\t\tvayu_f42_logf("vayu_cam_05x_f42: detour FAIL %s (target page protect)\\n", label);
\t\treturn false;
\t}
\t*orig_out = (void *)tramp_addr;
\tvayu_f42_logf("vayu_cam_05x_f42: detour OK %s @ %p -> tramp %p (%zu words)\\n",
\t    label, target_fn, (void *)tramp_addr, tramp_words);
\treturn true;
}
#endif

static unsigned
vayu_f42_rebind_image_got(const struct mach_header_64 *mh, intptr_t img_slide,
    void *target_fn, void *replacement_fn)
{
\tunsigned patched = 0;
\tif (mh == NULL || target_fn == NULL || replacement_fn == NULL || mh->magic != MH_MAGIC_64) {
\t\treturn 0;
\t}
\tsize_t ps = (size_t)getpagesize();
\tconst uint8_t *lc_ptr = (const uint8_t *)(mh + 1);
\tfor (uint32_t i = 0; i < mh->ncmds; i++) {
\t\tconst struct load_command *lc = (const struct load_command *)lc_ptr;
\t\tif (lc->cmd == LC_SEGMENT_64) {
\t\t\tconst struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
\t\t\tif (strncmp(seg->segname, "__DATA", 6) == 0 || strncmp(seg->segname, "__AUTH", 6) == 0) {
\t\t\t\tconst struct section_64 *sect = (const struct section_64 *)(seg + 1);
\t\t\t\tfor (uint32_t s = 0; s < seg->nsects; s++) {
\t\t\t\t\tuint32_t stype = sect[s].flags & SECTION_TYPE;
\t\t\t\t\tif (stype == S_NON_LAZY_SYMBOL_POINTERS || stype == S_LAZY_SYMBOL_POINTERS ||
\t\t\t\t\t    strncmp(sect[s].sectname, "__got", 5) == 0 ||
\t\t\t\t\t    strncmp(sect[s].sectname, "__auth_got", 10) == 0) {
\t\t\t\t\t\tuintptr_t start = (uintptr_t)sect[s].addr + (uintptr_t)img_slide;
\t\t\t\t\t\tsize_t count = (size_t)(sect[s].size / sizeof(void *));
\t\t\t\t\t\tvoid **ptrs = (void **)start;
\t\t\t\t\t\tfor (size_t k = 0; k < count; k++) {
\t\t\t\t\t\t\tif (ptrs[k] == target_fn) {
\t\t\t\t\t\t\t\tuintptr_t pg = ((uintptr_t)&ptrs[k]) & ~(uintptr_t)(ps - 1u);
\t\t\t\t\t\t\t\tif (vm_protect(mach_task_self(), (vm_address_t)pg, (vm_size_t)ps,
\t\t\t\t\t\t\t\t    FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
\t\t\t\t\t\t\t\t\tptrs[k] = replacement_fn;
\t\t\t\t\t\t\t\t\t(void)vm_protect(mach_task_self(), (vm_address_t)pg, (vm_size_t)ps,
\t\t\t\t\t\t\t\t\t    FALSE, VM_PROT_READ);
\t\t\t\t\t\t\t\t\tpatched++;
\t\t\t\t\t\t\t\t}
\t\t\t\t\t\t\t}
\t\t\t\t\t\t}
\t\t\t\t\t}
\t\t\t\t}
\t\t\t}
\t\t}
\t\tlc_ptr += lc->cmdsize;
\t}
\treturn patched;
}

static void
vayu_f42_install_avgestalt_hooks(void)
{
\tstatic const char *const sym_names[4] = {
\t\t"AVGQDeviceHasAggregateCamera",
\t\t"AVGQRearFacingCameraSuperWideCameraCapability",
\t\t"AVGQRearFacingTelephotoCameraCapability",
\t\t"AVGQSuperWideCameraToWideCameraRelativeZoomFactor",
\t};
\t(void)dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/AVFCapture", RTLD_LAZY | RTLD_GLOBAL);
\t(void)dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_LAZY | RTLD_GLOBAL);
\t(void)dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_LAZY | RTLD_GLOBAL);

\tfor (unsigned i = 0; i < 4u; i++) {
\t\tCFStringRef *sp = (CFStringRef *)dlsym(RTLD_DEFAULT, sym_names[i]);
\t\tif (sp != NULL && *sp != NULL) {
\t\t\tchar sbuf[128] = "?";
\t\t\tvayu_f42_avgq_syms[i] = *sp;
\t\t\tif (CFGetTypeID(*sp) == CFStringGetTypeID()) {
\t\t\t\t(void)CFStringGetCString(*sp, sbuf, sizeof(sbuf), kCFStringEncodingUTF8);
\t\t\t}
\t\t\tvayu_f42_logf("vayu_cam_05x_f42: AVGQ sym %s -> %p ('%s')\\n", sym_names[i], (const void *)*sp, sbuf);
\t\t} else {
\t\t\tvayu_f42_logf("vayu_cam_05x_f42: AVGQ sym %s -> NOT FOUND\\n", sym_names[i]);
\t\t}
\t}

\tvoid *fn_bool = dlsym(RTLD_DEFAULT, "AVGestaltGetBoolAnswer");
\tvoid *fn_bool_def = dlsym(RTLD_DEFAULT, "AVGestaltGetBoolAnswerWithDefault");
\tvoid *fn_flt_def = dlsym(RTLD_DEFAULT, "AVGestaltGetFloatAnswerWithDefault");
\tvayu_f42_logf("vayu_cam_05x_f42: AVGestalt fns bool=%p boolDef=%p fltDef=%p\\n",
\t    fn_bool, fn_bool_def, fn_flt_def);

\t/* Layer 1: GOT rebind inside CameraUI & Camera (safe even if target is a <16B thunk) */
\tunsigned got_hits = 0;
\tuint32_t img_cnt = _dyld_image_count();
\tfor (uint32_t i = 0; i < img_cnt; i++) {
\t\tconst char *iname = _dyld_get_image_name(i);
\t\tif (iname == NULL) continue;
\t\tif (strstr(iname, "/CameraUI") != NULL || strstr(iname, "/Camera.app/Camera") != NULL) {
\t\t\tconst struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
\t\t\tintptr_t isl = _dyld_get_image_vmaddr_slide(i);
\t\t\tif (fn_bool != NULL) {
\t\t\t\tvayu_f42_orig_avgq_bool = (Boolean (*)(CFStringRef))fn_bool;
\t\t\t\tgot_hits += vayu_f42_rebind_image_got(mh, isl, fn_bool, (void *)vayu_f42_hook_avgq_bool);
\t\t\t}
\t\t\tif (fn_bool_def != NULL && fn_bool_def != fn_bool) {
\t\t\t\tvayu_f42_orig_avgq_bool_def = (Boolean (*)(CFStringRef, Boolean))fn_bool_def;
\t\t\t\tgot_hits += vayu_f42_rebind_image_got(mh, isl, fn_bool_def, (void *)vayu_f42_hook_avgq_bool_def);
\t\t\t}
\t\t\tif (fn_flt_def != NULL) {
\t\t\t\tvayu_f42_orig_avgq_flt_def = (float (*)(CFStringRef, float))fn_flt_def;
\t\t\t\tgot_hits += vayu_f42_rebind_image_got(mh, isl, fn_flt_def, (void *)vayu_f42_hook_avgq_flt_def);
\t\t\t}
\t\t}
\t}
\tvayu_f42_logf("vayu_cam_05x_f42: AVGestalt GOT rebind hits=%u\\n", got_hits);

#if defined(__aarch64__)
\t/* Layer 2: Safe ARM64 relocating inline detour (catches direct shared-cache BL calls) */
\t{
\t\tvoid *tramp = NULL;
\t\tif (fn_bool != NULL &&
\t\t    vayu_f42_install_arm64_detour("AVGestaltGetBoolAnswer", fn_bool,
\t\t        (void *)vayu_f42_hook_avgq_bool, 0u, &tramp)) {
\t\t\tvayu_f42_orig_avgq_bool = (Boolean (*)(CFStringRef))tramp;
\t\t}
\t\ttramp = NULL;
\t\tif (fn_bool_def != NULL && fn_bool_def != fn_bool &&
\t\t    vayu_f42_install_arm64_detour("AVGestaltGetBoolAnswerWithDefault", fn_bool_def,
\t\t        (void *)vayu_f42_hook_avgq_bool_def, 1u, &tramp)) {
\t\t\tvayu_f42_orig_avgq_bool_def = (Boolean (*)(CFStringRef, Boolean))tramp;
\t\t}
\t\ttramp = NULL;
\t\tif (fn_flt_def != NULL &&
\t\t    vayu_f42_install_arm64_detour("AVGestaltGetFloatAnswerWithDefault", fn_flt_def,
\t\t        (void *)vayu_f42_hook_avgq_flt_def, 2u, &tramp)) {
\t\t\tvayu_f42_orig_avgq_flt_def = (float (*)(CFStringRef, float))tramp;
\t\t}
\t}
#endif
}

/* ---- (b) Verbose CAMCaptureCapabilities ivar + extended selector hooks ---- */

static IMP vayu_f41_orig_cap_init_host;
static IMP vayu_f42_orig_cap_sig_zoom;
static IMP vayu_f42_orig_cap_def_zoom;
static IMP vayu_f42_orig_cap_max_zoom;

static void
vayu_f41_patch_cap_ivars(id self)
{
\tstatic bool logged_ivars;
\tClass cc;
\tunsigned hits = 0, misses = 0;

\tif (self == NULL) {
\t\treturn;
\t}
\tcc = object_getClass(self);
\tif (cc == Nil) {
\t\treturn;
\t}
\tfor (size_t i = 0; i < VAYU_CAM_05X_IVAR_PATCH_COUNT; i++) {
\t\tIvar iv = class_getInstanceVariable(cc, vayu_cam_05x_ivar_patches[i].name);
\t\tif (iv != NULL) {
\t\t\tptrdiff_t off = ivar_getOffset(iv);
\t\t\tif (off > 0) {
\t\t\t\tvayu_cam_05x_apply_ivar_at((void *)self, off, &vayu_cam_05x_ivar_patches[i]);
\t\t\t\thits++;
\t\t\t\tif (!logged_ivars) {
\t\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: ivar HIT  %s @ +0x%tx\\n",
\t\t\t\t\t    vayu_cam_05x_ivar_patches[i].name, off);
\t\t\t\t}
\t\t\t}
\t\t} else {
\t\t\tmisses++;
\t\t\tif (!logged_ivars) {
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: ivar MISS %s\\n", vayu_cam_05x_ivar_patches[i].name);
\t\t\t}
\t\t}
\t}
\t/* Extra F42 ivar probes (best-effort) */
\t{
\t\tstatic const struct vayu_cam_ivar_patch extra_ivars[] = {
\t\t\t{ "_backDualWideSupported", VAYU_IVAR_BOOL, 1, 0.0 },
\t\t\t{ "_zoomControlSupported",  VAYU_IVAR_BOOL, 1, 0.0 },
\t\t};
\t\tfor (size_t i = 0; i < sizeof(extra_ivars) / sizeof(extra_ivars[0]); i++) {
\t\t\tIvar iv = class_getInstanceVariable(cc, extra_ivars[i].name);
\t\t\tif (iv != NULL && ivar_getOffset(iv) > 0) {
\t\t\t\tvayu_cam_05x_apply_ivar_at((void *)self, ivar_getOffset(iv), &extra_ivars[i]);
\t\t\t\thits++;
\t\t\t\tif (!logged_ivars) {
\t\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: ivar HIT  %s @ +0x%tx\\n",
\t\t\t\t\t    extra_ivars[i].name, ivar_getOffset(iv));
\t\t\t\t}
\t\t\t}
\t\t}
\t}
\tif (!logged_ivars) {
\t\tlogged_ivars = true;
\t\tvayu_f42_logf("vayu_cam_05x_f42: CAMCaptureCapabilities ivars patched=%u missed=%u\\n", hits, misses);
\t}
}

static id
vayu_f41_cap_init_host(id self, SEL _cmd, long host_proc)
{
\tid obj = ((id (*)(id, SEL, long))vayu_f41_orig_cap_init_host)(self, _cmd, host_proc);
\tif (obj != NULL) {
\t\tvayu_f41_patch_cap_ivars(obj);
\t}
\treturn obj;
}

static BOOL vayu_f41_imp_yes(id _s, SEL _c) { (void)_s; (void)_c; return YES; }
static BOOL vayu_f41_imp_no(id _s, SEL _c) { (void)_s; (void)_c; return NO; }
static BOOL vayu_f41_imp_no1(id _s, SEL _c, long a) { (void)_s; (void)_c; (void)a; return NO; }
static BOOL vayu_f41_imp_no3(id _s, SEL _c, long a, long b, long d) { (void)_s; (void)_c; (void)a; (void)b; (void)d; return NO; }
static BOOL vayu_f41_imp_back_pos(id _s, SEL _c, long pos) { (void)_s; (void)_c; return pos == VAYU_CAM_POS_BACK; }
static BOOL vayu_f41_imp_platter_mode_pos(id _s, SEL _c, long mode, long pos) {
\t(void)_s; (void)_c;
\treturn vayu_cam_05x_is_zoom_platter_for_mode_pos(mode, pos) ? YES : NO;
}
static BOOL vayu_f41_imp_widedual_mode(id _s, SEL _c, long mode, long pos, long vcfg) {
\t(void)_s; (void)_c; (void)vcfg;
\treturn vayu_cam_05x_is_wide_dual_for_mode_pos(mode, pos) ? YES : NO;
}
static BOOL vayu_f41_imp_superwide_mode(id _s, SEL _c, long mode, long pos, long vcfg) {
\t(void)_s; (void)_c; (void)vcfg;
\treturn vayu_cam_05x_is_super_wide_for_mode_pos(mode, pos) ? YES : NO;
}
static BOOL vayu_f42_imp_zoom_allowed_mode_dev(id _s, SEL _c, long mode, long dev, long vcfg) {
\t(void)_s; (void)_c; (void)vcfg;
\tbool disable = false;
\t(void)vayu_f42_cap_max_zoom_for_mode_device(mode, dev, &disable);
\treturn disable ? NO : YES;
}
static long vayu_f41_imp_dial_style(id _s, SEL _c) { (void)_s; (void)_c; return vayu_cam_05x_zoom_dial_style(); }
static long vayu_f42_imp_zoom_disp_mode(id _s, SEL _c) { (void)_s; (void)_c; return vayu_f42_cap_zoom_control_display_mode(); }
static int  vayu_f42_imp_zoom_disp_mode_i(id _s, SEL _c) { (void)_s; (void)_c; return (int)vayu_f42_cap_zoom_control_display_mode(); }
static long vayu_f41_imp_uw_fl(id _s, SEL _c) { (void)_s; (void)_c; return 13L; }
static long vayu_f41_imp_wide_fl(id _s, SEL _c) { (void)_s; (void)_c; return 26L; }
static double vayu_f41_imp_sw_pos_d(id _s, SEL _c, long pos) { (void)_s; (void)_c; return vayu_cam_05x_switchover_zoom(pos); }
static float  vayu_f41_imp_sw_pos_f(id _s, SEL _c, long pos) { (void)_s; (void)_c; return (float)vayu_cam_05x_switchover_zoom(pos); }
static double vayu_f41_imp_sw2_d(id _s, SEL _c) { (void)_s; (void)_c; return 2.0; }
static float  vayu_f41_imp_sw2_f(id _s, SEL _c) { (void)_s; (void)_c; return 2.0f; }
static double vayu_f41_imp_disp_uw_d(id _s, SEL _c) { (void)_s; (void)_c; return vayu_f42_cap_superwide_logical_zoom(); }
static float  vayu_f42_imp_disp_uw_f(id _s, SEL _c) { (void)_s; (void)_c; return (float)vayu_f42_cap_superwide_logical_zoom(); }
static double vayu_f41_imp_disp_wide_d(id _s, SEL _c) { (void)_s; (void)_c; return 1.0; }
static double vayu_f41_imp_max_photo_d(id _s, SEL _c) { (void)_s; (void)_c; return 10.0; }
static double vayu_f41_imp_max_video_d(id _s, SEL _c) { (void)_s; (void)_c; return 6.0; }

static id
vayu_f42_imp_sig_zoom_factors(id self, SEL _cmd, long mode, long device)
{
\tstatic unsigned logged;
\tid orig = vayu_f42_orig_cap_sig_zoom != NULL ?
\t    ((id (*)(id, SEL, long, long))vayu_f42_orig_cap_sig_zoom)(self, _cmd, mode, device) : NULL;
\tunsigned long cnt = orig != NULL ?
\t    ((unsigned long (*)(id, SEL))objc_msgSend)(orig, sel_registerName("count")) : 0UL;
\tif (logged < 6u) {
\t\tlogged++;
\t\tvayu_f42_logf("vayu_cam_05x_f42: significantZoomFactors(mode=%ld dev=%ld) orig_cnt=%lu\\n",
\t\t    mode, device, cnt);
\t}
\tif (cnt < 2UL) {
\t\tdouble vals[4];
\t\tunsigned n = vayu_f42_cap_significant_zoom_factors(mode, device, false, vals);
\t\tif (n == 2u) {
\t\t\tid objs[2] = { vayu_f42_nsnum_double(vals[0]), vayu_f42_nsnum_double(vals[1]) };
\t\t\tif (objs[0] != NULL && objs[1] != NULL) {
\t\t\t\treturn vayu_f42_nsarray_objs(objs, 2UL);
\t\t\t}
\t\t}
\t}
\treturn orig;
}

static double
vayu_f42_imp_def_zoom_d(id self, SEL _cmd, long mode, long device, long vcfg, long orient)
{
\tstatic unsigned logged;
\tdouble orig = vayu_f42_orig_cap_def_zoom != NULL ?
\t    ((double (*)(id, SEL, long, long, long, long))vayu_f42_orig_cap_def_zoom)(self, _cmd, mode, device, vcfg, orient) : 1.0;
\tdouble want = vayu_f42_cap_default_zoom_for_mode_device(mode, device);
\tdouble res = (want > 1.5 && orig <= 1.05) ? want : orig;
\tif (logged < 6u) {
\t\tlogged++;
\t\tvayu_f42_logf("vayu_cam_05x_f42: defaultZoomFactor(mode=%ld dev=%ld) orig=%.2f -> %.2f\\n",
\t\t    mode, device, orig, res);
\t}
\treturn res;
}

static double
vayu_f42_imp_max_zoom_d(id self, SEL _cmd, long mode, long device, long vcfg, BOOL *should_disable)
{
\tstatic unsigned logged;
\tBOOL orig_dis = NO;
\tdouble orig = vayu_f42_orig_cap_max_zoom != NULL ?
\t    ((double (*)(id, SEL, long, long, long, BOOL *))vayu_f42_orig_cap_max_zoom)(self, _cmd, mode, device, vcfg, &orig_dis) : 1.0;
\tbool want_dis = false;
\tdouble want = vayu_f42_cap_max_zoom_for_mode_device(mode, device, &want_dis);
\tdouble res = orig;
\tBOOL dis = orig_dis;
\tif (!want_dis && (orig < 2.0 || orig_dis) && vayu_f42_is_back_dualwide_ui_device(device)) {
\t\tres = want;
\t\tdis = NO;
\t}
\tif (should_disable != NULL) {
\t\t*should_disable = dis;
\t}
\tif (logged < 6u) {
\t\tlogged++;
\t\tvayu_f42_logf("vayu_cam_05x_f42: maximumZoomFactor(mode=%ld dev=%ld) orig=%.2f(dis=%d) -> %.2f(dis=%d)\\n",
\t\t    mode, device, orig, orig_dis ? 1 : 0, res, dis ? 1 : 0);
\t}
\treturn res;
}

static unsigned vayu_f42_cap_missed, vayu_f42_cap_skipped;

static unsigned
vayu_f41_hook_sel_save(Class cc, const char *sel_name, char expect0, char expect1, IMP imp, IMP *orig_out)
{
\tMethod m = class_getInstanceMethod(cc, sel_registerName(sel_name));
\tconst char *enc;
\tif (m == NULL) {
\t\tvayu_f42_cap_missed++;
\t\tvayu_f42_logf("vayu_cam_05x_f42: cap MISS -%s (not found)\\n", sel_name);
\t\treturn 0;
\t}
\tenc = method_getTypeEncoding(m);
\tif (enc == NULL || (enc[0] != expect0 && enc[0] != expect1)) {
\t\tvayu_f42_cap_skipped++;
\t\tvayu_f42_logf("vayu_cam_05x_f42: cap SKIP -%s (enc=%s want=%c/%c)\\n",
\t\t    sel_name, enc ? enc : "null", expect0, expect1);
\t\treturn 0;
\t}
\tIMP prev = method_setImplementation(m, imp);
\tif (orig_out != NULL && *orig_out == NULL) {
\t\t*orig_out = prev;
\t}
\tvayu_f42_logf("vayu_cam_05x_f42: cap HIT  -%s (%s)\\n", sel_name, enc);
\treturn 1;
}

static unsigned
vayu_f41_hook_sel(Class cc, const char *sel_name, char expect0, char expect1, IMP imp)
{
\treturn vayu_f41_hook_sel_save(cc, sel_name, expect0, expect1, imp, NULL);
}

static unsigned
vayu_f41_install_cam_05x_hooks(Class cc)
{
\tunsigned hooked = 0;
\tvayu_f42_cap_missed = 0;
\tvayu_f42_cap_skipped = 0;
\tMethod minit = class_getInstanceMethod(cc, sel_registerName("initWithHostProcess:"));
\tif (minit != NULL && vayu_f41_orig_cap_init_host == NULL) {
\t\tvayu_f41_orig_cap_init_host = method_setImplementation(minit, (IMP)vayu_f41_cap_init_host);
\t\tvayu_f42_logf("vayu_cam_05x_f42: cap HIT  -initWithHostProcess:\\n");
\t\thooked++;
\t} else if (minit == NULL) {
\t\tvayu_f42_cap_missed++;
\t\tvayu_f42_logf("vayu_cam_05x_f42: cap MISS -initWithHostProcess:\\n");
\t}
\tstatic const char *const yes_sels[] = {
\t\t"isBackSuperWideSupported", "backSuperWideSupported", "isSuperWideSupported",
\t\t"isBackWideDualSupported", "backWideDualSupported", "isWideDualSupported", "wideDualSupported",
\t\t"isBackDualWideSupported", "backDualWideSupported", "isDualWideSupported",
\t\t"isZoomPlatterSupported", "zoomControlSupported",
\t\tNULL
\t};
\tstatic const char *const no0_sels[] = {
\t\t"isBackDualSupported", "isBackTelephotoSupported", "isBackTripleCameraSupported",
\t\t"isDualSupported", "isTelephotoSupported", "isTripleCameraSupported",
\t\tNULL
\t};
\tstatic const char *const no1_sels[] = {
\t\t"isDualSupportedForDevicePosition:",
\t\t"isTelephotoSupportedForDevicePosition:",
\t\t"isTripleCameraSupportedForDevicePosition:",
\t\tNULL
\t};
\tstatic const char *const no3_sels[] = {
\t\t"isDualSupportedForMode:devicePosition:videoConfiguration:",
\t\t"isTelephotoSupportedForMode:devicePosition:videoConfiguration:",
\t\t"isTripleCameraSupportedForMode:devicePosition:videoConfiguration:",
\t\tNULL
\t};
\tfor (int i = 0; yes_sels[i] != NULL; i++) {
\t\thooked += vayu_f41_hook_sel(cc, yes_sels[i], 'B', 'c', (IMP)vayu_f41_imp_yes);
\t}
\tfor (int i = 0; no0_sels[i] != NULL; i++) {
\t\thooked += vayu_f41_hook_sel(cc, no0_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no);
\t}
\tfor (int i = 0; no1_sels[i] != NULL; i++) {
\t\thooked += vayu_f41_hook_sel(cc, no1_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no1);
\t}
\tfor (int i = 0; no3_sels[i] != NULL; i++) {
\t\thooked += vayu_f41_hook_sel(cc, no3_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no3);
\t}
\thooked += vayu_f41_hook_sel(cc, "isSuperWideSupportedForDevicePosition:", 'B', 'c', (IMP)vayu_f41_imp_back_pos);
\thooked += vayu_f41_hook_sel(cc, "isWideDualSupportedForDevicePosition:", 'B', 'c', (IMP)vayu_f41_imp_back_pos);
\thooked += vayu_f41_hook_sel(cc, "isDualWideSupportedForDevicePosition:", 'B', 'c', (IMP)vayu_f41_imp_back_pos);
\thooked += vayu_f41_hook_sel(cc, "isZoomPlatterSupportedForMode:devicePosition:", 'B', 'c', (IMP)vayu_f41_imp_platter_mode_pos);
\thooked += vayu_f41_hook_sel(cc, "isWideDualSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)vayu_f41_imp_widedual_mode);
\thooked += vayu_f41_hook_sel(cc, "isSuperWideSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)vayu_f41_imp_superwide_mode);
\thooked += vayu_f41_hook_sel(cc, "isZoomAllowedForMode:device:videoConfiguration:", 'B', 'c', (IMP)vayu_f42_imp_zoom_allowed_mode_dev);
\thooked += vayu_f41_hook_sel(cc, "isContinuousZoomSupportedForMode:device:videoConfiguration:", 'B', 'c', (IMP)vayu_f42_imp_zoom_allowed_mode_dev);
\thooked += vayu_f41_hook_sel(cc, "zoomDialStyle", 'q', 'l', (IMP)vayu_f41_imp_dial_style);
\t{
\t\tMethod m = class_getInstanceMethod(cc, sel_registerName("zoomControlDisplayMode"));
\t\tif (m != NULL) {
\t\t\tconst char *enc = method_getTypeEncoding(m);
\t\t\tif (enc && (enc[0] == 'q' || enc[0] == 'l')) {
\t\t\t\tmethod_setImplementation(m, (IMP)vayu_f42_imp_zoom_disp_mode);
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap HIT  -zoomControlDisplayMode (%s)\\n", enc);
\t\t\t\thooked++;
\t\t\t} else if (enc && (enc[0] == 'i' || enc[0] == 'I')) {
\t\t\t\tmethod_setImplementation(m, (IMP)vayu_f42_imp_zoom_disp_mode_i);
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap HIT  -zoomControlDisplayMode (%s)\\n", enc);
\t\t\t\thooked++;
\t\t\t} else {
\t\t\t\tvayu_f42_cap_skipped++;
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap SKIP -zoomControlDisplayMode (enc=%s)\\n", enc ? enc : "null");
\t\t\t}
\t\t} else {
\t\t\tvayu_f42_cap_missed++;
\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap MISS -zoomControlDisplayMode (not found)\\n");
\t\t}
\t}
\thooked += vayu_f41_hook_sel(cc, "backSuperWideFocalLengthDisplayValue", 'q', 'l', (IMP)vayu_f41_imp_uw_fl);
\thooked += vayu_f41_hook_sel(cc, "backWideFocalLengthDisplayValue", 'q', 'l', (IMP)vayu_f41_imp_wide_fl);
\thooked += vayu_f41_hook_sel(cc, "superWideDisplayZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_disp_uw_d);
\thooked += vayu_f41_hook_sel(cc, "wideDisplayZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_disp_wide_d);
\thooked += vayu_f41_hook_sel(cc, "_backDualPhotoModeMaximumZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_max_photo_d);
\thooked += vayu_f41_hook_sel(cc, "_backDualVideoModeMaximumZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_max_video_d);
\thooked += vayu_f41_hook_sel_save(cc, "significantZoomFactorsForMode:device:", '@', '@',
\t    (IMP)vayu_f42_imp_sig_zoom_factors, &vayu_f42_orig_cap_sig_zoom);
\thooked += vayu_f41_hook_sel_save(cc, "defaultZoomFactorForMode:device:videoConfiguration:captureOrientation:", 'd', 'd',
\t    (IMP)vayu_f42_imp_def_zoom_d, &vayu_f42_orig_cap_def_zoom);
\thooked += vayu_f41_hook_sel_save(cc, "maximumZoomFactorForMode:device:videoConfiguration:shouldDisableZoom:", 'd', 'd',
\t    (IMP)vayu_f42_imp_max_zoom_d, &vayu_f42_orig_cap_max_zoom);
\t{
\t\tstatic const char *const log_uw_sels[] = {
\t\t\t"supportedSuperWideLogicalZoomFactor",
\t\t\t"backSuperWideLogicalZoomFactor",
\t\t\tNULL
\t\t};
\t\tfor (int i = 0; log_uw_sels[i] != NULL; i++) {
\t\t\tMethod m = class_getInstanceMethod(cc, sel_registerName(log_uw_sels[i]));
\t\t\tif (m == NULL) {
\t\t\t\tvayu_f42_cap_missed++;
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap MISS -%s (not found)\\n", log_uw_sels[i]);
\t\t\t} else {
\t\t\t\tconst char *enc = method_getTypeEncoding(m);
\t\t\t\tif (enc && (enc[0] == 'd' || enc[0] == 'f')) {
\t\t\t\t\tmethod_setImplementation(m, enc[0] == 'd' ? (IMP)vayu_f41_imp_disp_uw_d : (IMP)vayu_f42_imp_disp_uw_f);
\t\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap HIT  -%s (%s)\\n", log_uw_sels[i], enc);
\t\t\t\t\thooked++;
\t\t\t\t} else {
\t\t\t\t\tvayu_f42_cap_skipped++;
\t\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap SKIP -%s (enc=%s)\\n", log_uw_sels[i], enc ? enc : "null");
\t\t\t\t}
\t\t\t}
\t\t}
\t}
\t{
\t\tstatic const char *const sw_pos_sels[] = {
\t\t\t"wideDualCameraSwitchOverZoomFactorForDevicePosition:",
\t\t\t"superWideToWideZoomFactorForDevicePosition:",
\t\t\tNULL
\t\t};
\t\tfor (int i = 0; sw_pos_sels[i] != NULL; i++) {
\t\t\tMethod m = class_getInstanceMethod(cc, sel_registerName(sw_pos_sels[i]));
\t\t\tif (m == NULL) {
\t\t\t\tvayu_f42_cap_missed++;
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap MISS -%s (not found)\\n", sw_pos_sels[i]);
\t\t\t} else {
\t\t\t\tconst char *enc = method_getTypeEncoding(m);
\t\t\t\tif (enc && (enc[0] == 'd' || enc[0] == 'f')) {
\t\t\t\t\tmethod_setImplementation(m, enc[0] == 'd' ? (IMP)vayu_f41_imp_sw_pos_d : (IMP)vayu_f41_imp_sw_pos_f);
\t\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap HIT  -%s (%s)\\n", sw_pos_sels[i], enc);
\t\t\t\t\thooked++;
\t\t\t\t} else {
\t\t\t\t\tvayu_f42_cap_skipped++;
\t\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap SKIP -%s (enc=%s)\\n", sw_pos_sels[i], enc ? enc : "null");
\t\t\t\t}
\t\t\t}
\t\t}
\t}
\t{
\t\tMethod m = class_getInstanceMethod(cc, sel_registerName("_backWideDualCameraSwitchOverZoomFactor"));
\t\tif (m == NULL) {
\t\t\tvayu_f42_cap_missed++;
\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap MISS -_backWideDualCameraSwitchOverZoomFactor (not found)\\n");
\t\t} else {
\t\t\tconst char *enc = method_getTypeEncoding(m);
\t\t\tif (enc && (enc[0] == 'd' || enc[0] == 'f')) {
\t\t\t\tmethod_setImplementation(m, enc[0] == 'd' ? (IMP)vayu_f41_imp_sw2_d : (IMP)vayu_f41_imp_sw2_f);
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap HIT  -_backWideDualCameraSwitchOverZoomFactor (%s)\\n", enc);
\t\t\t\thooked++;
\t\t\t} else {
\t\t\t\tvayu_f42_cap_skipped++;
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: cap SKIP -_backWideDualCameraSwitchOverZoomFactor (enc=%s)\\n", enc ? enc : "null");
\t\t\t}
\t\t}
\t}
\tvayu_f42_logf("vayu_cam_05x_f42: CAMCaptureCapabilities summary hooked=%u missed=%u skipped=%u\\n",
\t    hooked, vayu_f42_cap_missed, vayu_f42_cap_skipped);
\treturn hooked;
}

/* ---- (c) AVCaptureFigVideoDevice & AVCaptureDeviceDiscoverySession hooks ---- */

static IMP vayu_f42_orig_avdev_sw_factors;
static IMP vayu_f42_orig_avdev_min_zoom;
static IMP vayu_f42_orig_avdev_disp_mult;
static IMP vayu_f42_orig_disc_devices;

static bool
vayu_f42_avdev_is_dualwide(id dev, const char **uid_out, const char **dtype_out, long *pos_out)
{
\tconst char *uid = NULL, *dtype = NULL;
\tlong pos = VAYU_F42_AVPOS_UNSPECIFIED;

\tif (dev == NULL) return false;
\tid ns_uid = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("uniqueID"));
\tif (ns_uid != NULL) {
\t\tuid = ((const char *(*)(id, SEL))objc_msgSend)(ns_uid, sel_registerName("UTF8String"));
\t}
\tid ns_dt = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("deviceType"));
\tif (ns_dt != NULL) {
\t\tdtype = ((const char *(*)(id, SEL))objc_msgSend)(ns_dt, sel_registerName("UTF8String"));
\t}
\tpos = ((long (*)(id, SEL))objc_msgSend)(dev, sel_registerName("position"));
\tif (uid_out) *uid_out = uid;
\tif (dtype_out) *dtype_out = dtype;
\tif (pos_out) *pos_out = pos;
\treturn vayu_f42_is_dualwide_avdevice(uid, dtype, pos);
}

static id
vayu_f42_hook_avdev_sw_factors(id self, SEL _cmd)
{
\tstatic unsigned logged;
\tid orig = vayu_f42_orig_avdev_sw_factors != NULL ?
\t    ((id (*)(id, SEL))vayu_f42_orig_avdev_sw_factors)(self, _cmd) : NULL;
\tconst char *uid = NULL, *dtype = NULL;
\tlong pos = 0;
\tif (vayu_f42_avdev_is_dualwide(self, &uid, &dtype, &pos)) {
\t\tunsigned long cnt = orig != NULL ?
\t\t    ((unsigned long (*)(id, SEL))objc_msgSend)(orig, sel_registerName("count")) : 0UL;
\t\tif (cnt == 0UL) {
\t\t\tid two = vayu_f42_nsnum_int(VAYU_F42_SWITCHOVER_INT);
\t\t\tif (two != NULL) {
\t\t\t\tid arr = vayu_f42_nsarray_objs(&two, 1UL);
\t\t\t\tif (arr != NULL) {
\t\t\t\t\tif (logged++ < 4u) {
\t\t\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: AVCaptureFigVideoDevice(%s) switchOver @[] -> @[@2]\\n",
\t\t\t\t\t\t    uid ? uid : "?");
\t\t\t\t\t}
\t\t\t\t\treturn arr;
\t\t\t\t}
\t\t\t}
\t\t}
\t}
\treturn orig;
}

static double
vayu_f42_hook_avdev_min_zoom(id self, SEL _cmd)
{
\tdouble orig = vayu_f42_orig_avdev_min_zoom != NULL ?
\t    ((double (*)(id, SEL))vayu_f42_orig_avdev_min_zoom)(self, _cmd) : 1.0;
\tif (vayu_f42_avdev_is_dualwide(self, NULL, NULL, NULL)) {
\t\treturn VAYU_F42_MIN_ZOOM;
\t}
\treturn orig;
}

static double
vayu_f42_hook_avdev_disp_mult(id self, SEL _cmd)
{
\tstatic unsigned logged;
\tdouble orig = vayu_f42_orig_avdev_disp_mult != NULL ?
\t    ((double (*)(id, SEL))vayu_f42_orig_avdev_disp_mult)(self, _cmd) : 1.0;
\tconst char *uid = NULL;
\tif (vayu_f42_avdev_is_dualwide(self, &uid, NULL, NULL) && orig > 0.75) {
\t\tif (logged++ < 4u) {
\t\t\tvayu_f42_logf("vayu_cam_05x_f42: AVCaptureFigVideoDevice(%s) dispMult %.2f -> 0.50\\n",
\t\t\t    uid ? uid : "?", orig);
\t\t}
\t\treturn VAYU_F42_DISPLAY_MULTIPLIER;
\t}
\treturn orig;
}

static id
vayu_f42_hook_disc_devices(id self, SEL _cmd)
{
\tstatic unsigned logged_calls;
\tid arr = vayu_f42_orig_disc_devices != NULL ?
\t    ((id (*)(id, SEL))vayu_f42_orig_disc_devices)(self, _cmd) : NULL;
\tif (arr != NULL && logged_calls < 4u) {
\t\tunsigned long n = ((unsigned long (*)(id, SEL))objc_msgSend)(arr, sel_registerName("count"));
\t\tlogged_calls++;
\t\tvayu_f42_logf("vayu_cam_05x_f42: DiscoverySession devices count=%lu\\n", n);
\t\tfor (unsigned long i = 0; i < n && i < 8UL; i++) {
\t\t\tid d = ((id (*)(id, SEL, unsigned long))objc_msgSend)(arr, sel_registerName("objectAtIndex:"), i);
\t\t\tconst char *uid = NULL, *dtype = NULL;
\t\t\tlong pos = 0;
\t\t\t(void)vayu_f42_avdev_is_dualwide(d, &uid, &dtype, &pos);
\t\t\tid sw = ((id (*)(id, SEL))objc_msgSend)(d, sel_registerName("virtualDeviceSwitchOverVideoZoomFactors"));
\t\t\tunsigned long swc = sw != NULL ?
\t\t\t    ((unsigned long (*)(id, SEL))objc_msgSend)(sw, sel_registerName("count")) : 0UL;
\t\t\tvayu_f42_logf("vayu_cam_05x_f42:   dev[%lu] uid=%s type=%s pos=%ld sw_cnt=%lu\\n",
\t\t\t    i, uid ? uid : "?", dtype ? dtype : "?", pos, swc);
\t\t}
\t}
\treturn arr;
}

static void
vayu_f42_install_avdev_hooks(void)
{
\tClass avd = objc_getClass("AVCaptureFigVideoDevice");
\tClass dsc = objc_getClass("AVCaptureDeviceDiscoverySession");
\tunsigned hooked = 0;

\tif (avd != Nil) {
\t\thooked += vayu_f41_hook_sel_save(avd, "virtualDeviceSwitchOverVideoZoomFactors", '@', '@',
\t\t    (IMP)vayu_f42_hook_avdev_sw_factors, &vayu_f42_orig_avdev_sw_factors);
\t\thooked += vayu_f41_hook_sel_save(avd, "minAvailableVideoZoomFactor", 'd', 'd',
\t\t    (IMP)vayu_f42_hook_avdev_min_zoom, &vayu_f42_orig_avdev_min_zoom);
\t\thooked += vayu_f41_hook_sel_save(avd, "displayVideoZoomFactorMultiplier", 'd', 'd',
\t\t    (IMP)vayu_f42_hook_avdev_disp_mult, &vayu_f42_orig_avdev_disp_mult);
\t} else {
\t\tvayu_f42_logf("vayu_cam_05x_f42: AVCaptureFigVideoDevice class NOT FOUND\\n");
\t}
\tif (dsc != Nil) {
\t\thooked += vayu_f41_hook_sel_save(dsc, "devices", '@', '@',
\t\t    (IMP)vayu_f42_hook_disc_devices, &vayu_f42_orig_disc_devices);
\t}
\tvayu_f42_logf("vayu_cam_05x_f42: AVFoundation device/discovery hooks=%u\\n", hooked);
}

/* ---- (d) CAMZoomControl [0.5x | 1x] promotion + OV8856 <-> IMX582 delegate hook ---- */

static IMP vayu_f42_orig_zc_cfg_dual;
static IMP vayu_f42_orig_zc_cfg_toggle;
static IMP vayu_f42_orig_zc_set_factors;
static IMP vayu_f42_orig_vf_sel_btn;
static IMP vayu_f42_orig_vf_chg_zoom;
static IMP vayu_f42_orig_vf_toggle;

static bool
vayu_f42_zoom_ctrl_is_front(id zc)
{
\tif (zc == NULL) return false;
\tSEL dsel = sel_registerName("delegate");
\tif (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(zc, sel_registerName("respondsToSelector:"), dsel)) {
\t\treturn false;
\t}
\tid del = ((id (*)(id, SEL))objc_msgSend)(zc, dsel);
\tif (del == NULL) return false;
\tSEL psel = sel_registerName("_currentDevicePosition");
\tif (((BOOL (*)(id, SEL, SEL))objc_msgSend)(del, sel_registerName("respondsToSelector:"), psel)) {
\t\tlong pos = ((long (*)(id, SEL))objc_msgSend)(del, psel);
\t\treturn pos == VAYU_CAM_POS_FRONT;
\t}
\treturn false;
}

static void
vayu_f42_hook_zc_cfg_dual(id self, SEL _cmd, double z, double min_z, double dmin_z,
    double max_z, double dmax_z, double sw, double dsw)
{
\tstatic unsigned logged;
\tstruct vayu_f42_dual_zoom_cfg cfg;
\tbool is_front = vayu_f42_zoom_ctrl_is_front(self);

\tcfg.zoom_factor = z;
\tcfg.min_zoom = min_z;
\tcfg.disp_min = dmin_z;
\tcfg.max_zoom = max_z;
\tcfg.disp_max = dmax_z;
\tcfg.switch_over = sw;
\tcfg.disp_switch_over = dsw;
\tcfg.promoted = false;

\t(void)vayu_f42_normalize_dual_zoom_config(is_front, &cfg);
\tif (logged < 12u) {
\t\tlogged++;
\t\tvayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl cfgDual front=%d promoted=%d "
\t\t    "z=%.2f->%.2f min=%.2f/%.2f max=%.2f/%.2f sw=%.2f/%.2f\\n",
\t\t    is_front ? 1 : 0, cfg.promoted ? 1 : 0, z, cfg.zoom_factor,
\t\t    cfg.min_zoom, cfg.disp_min, cfg.max_zoom, cfg.disp_max,
\t\t    cfg.switch_over, cfg.disp_switch_over);
\t}
\tif (vayu_f42_orig_zc_cfg_dual != NULL) {
\t\t((void (*)(id, SEL, double, double, double, double, double, double, double))vayu_f42_orig_zc_cfg_dual)(
\t\t    self, _cmd, cfg.zoom_factor, cfg.min_zoom, cfg.disp_min,
\t\t    cfg.max_zoom, cfg.disp_max, cfg.switch_over, cfg.disp_switch_over);
\t}
}

static void
vayu_f42_hook_zc_cfg_toggle(id self, SEL _cmd, double z, double dz,
    double min_z, double dmin_z, double max_z, double dmax_z)
{
\tbool is_front = vayu_f42_zoom_ctrl_is_front(self);
\tstruct vayu_f42_dual_zoom_cfg cfg = {
\t\t.zoom_factor = z, .min_zoom = min_z, .disp_min = dmin_z,
\t\t.max_zoom = max_z, .disp_max = dmax_z, .switch_over = 1.0, .disp_switch_over = 1.0,
\t\t.promoted = false,
\t};
\tif (vayu_f42_normalize_dual_zoom_config(is_front, &cfg) && vayu_f42_orig_zc_cfg_dual != NULL) {
\t\tvayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl cfgToggle promoted -> DualWide [0.5x | 1x] (z=%.2f max=%.2f)\\n",
\t\t    cfg.zoom_factor, cfg.max_zoom);
\t\t((void (*)(id, SEL, double, double, double, double, double, double, double))vayu_f42_orig_zc_cfg_dual)(
\t\t    self, sel_registerName("configureForDualDeviceWithZoomFactor:minimumZoomFactor:displayMinimumZoomFactor:"
\t\t    "maximumZoomFactor:displayMaximumZoomFactor:dualCameraSwitchOverZoomFactor:displayDualCameraSwitchOverZoomFactor:"),
\t\t    cfg.zoom_factor, cfg.min_zoom, cfg.disp_min, cfg.max_zoom, cfg.disp_max,
\t\t    cfg.switch_over, cfg.disp_switch_over);
\t\treturn;
\t}
\tif (vayu_f42_orig_zc_cfg_toggle != NULL) {
\t\t((void (*)(id, SEL, double, double, double, double, double, double))vayu_f42_orig_zc_cfg_toggle)(
\t\t    self, _cmd, z, dz, min_z, dmin_z, max_z, dmax_z);
\t}
}

static void
vayu_f42_hook_zc_set_factors(id self, SEL _cmd, id zf, id dzf, double cur_z, BOOL anim)
{
\tstatic unsigned logged;
\tbool is_front = vayu_f42_zoom_ctrl_is_front(self);
\tunsigned long cnt = zf != NULL ?
\t    ((unsigned long (*)(id, SEL))objc_msgSend)(zf, sel_registerName("count")) : 0UL;
\tdouble first_disp = 1.0;
\tif (dzf != NULL && ((unsigned long (*)(id, SEL))objc_msgSend)(dzf, sel_registerName("count")) > 0UL) {
\t\tid o0 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(dzf, sel_registerName("objectAtIndex:"), 0UL);
\t\tif (o0 != NULL) {
\t\t\tfirst_disp = ((double (*)(id, SEL))objc_msgSend)(o0, sel_registerName("doubleValue"));
\t\t}
\t}
\tif (!is_front && (cnt < 2UL || first_disp > 0.75)) {
\t\tid nz[3] = { vayu_f42_nsnum_double(1.0), vayu_f42_nsnum_double(2.0), vayu_f42_nsnum_double(10.0) };
\t\tid nd[3] = { vayu_f42_nsnum_double(0.5), vayu_f42_nsnum_double(1.0), vayu_f42_nsnum_double(5.0) };
\t\tid nzf = vayu_f42_nsarray_objs(nz, 3UL);
\t\tid ndzf = vayu_f42_nsarray_objs(nd, 3UL);
\t\tif (nzf != NULL && ndzf != NULL) {
\t\t\tzf = nzf;
\t\t\tdzf = ndzf;
\t\t\tif (cur_z <= 1.05) cur_z = 2.0;
\t\t\tif (logged++ < 8u) {
\t\t\t\tvayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl _setZoomFactors promoted cnt=%lu d0=%.2f -> [0.5x|1x|5x] z=%.2f\\n",
\t\t\t\t    cnt, first_disp, cur_z);
\t\t\t}
\t\t}
\t}
\tif (vayu_f42_orig_zc_set_factors != NULL) {
\t\t((void (*)(id, SEL, id, id, double, BOOL))vayu_f42_orig_zc_set_factors)(self, _cmd, zf, dzf, cur_z, anim);
\t}
}

static void
vayu_f42_hook_vf_sel_btn(id self, SEL _cmd, id zc, unsigned long idx, double disp_z)
{
\tfloat dig = 1.0f;
\tuint32_t sensor = vayu_f42_sensor_for_display_zoom(disp_z, &dig);
\tvayu_f42_logf("vayu_cam_05x_f42: zoomControl didChangeSelectedButtonIndex=%lu disp=%.2f -> sensor %u (dig=%.2f)\\n",
\t    idx, disp_z, sensor, (double)dig);
\tvayu_f42_write_lens_ipc(sensor, dig);
\tif (vayu_f42_orig_vf_sel_btn != NULL) {
\t\t((void (*)(id, SEL, id, unsigned long, double))vayu_f42_orig_vf_sel_btn)(self, _cmd, zc, idx, disp_z);
\t}
}

static void
vayu_f42_hook_vf_chg_zoom(id self, SEL _cmd, id zc, double zoom_f, long itype)
{
\tstatic uint32_t last_sensor = 0;
\tdouble disp_z = zoom_f * VAYU_F42_DISPLAY_MULTIPLIER;
\tif (zc != NULL && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(zc, sel_registerName("respondsToSelector:"),
\t    sel_registerName("displayZoomFactor"))) {
\t\tdouble dz = ((double (*)(id, SEL))objc_msgSend)(zc, sel_registerName("displayZoomFactor"));
\t\tif (isfinite(dz) && dz > 0.1) disp_z = dz;
\t}
\tfloat dig = 1.0f;
\tuint32_t sensor = vayu_f42_sensor_for_display_zoom(disp_z, &dig);
\tif (sensor != last_sensor) {
\t\tlast_sensor = sensor;
\t\tvayu_f42_logf("vayu_cam_05x_f42: zoomControl didChangeZoomFactor=%.2f (disp=%.2f itype=%ld) -> sensor %u (dig=%.2f)\\n",
\t\t    zoom_f, disp_z, itype, sensor, (double)dig);
\t}
\tvayu_f42_write_lens_ipc(sensor, dig);
\tif (vayu_f42_orig_vf_chg_zoom != NULL) {
\t\t((void (*)(id, SEL, id, double, long))vayu_f42_orig_vf_chg_zoom)(self, _cmd, zc, zoom_f, itype);
\t}
}

static void
vayu_f42_hook_vf_toggle(id self, SEL _cmd, id zc)
{
\tvayu_f42_logf("vayu_cam_05x_f42: toggleBetweenZoomFactorsForZoomControl:\\n");
\tif (vayu_f42_orig_vf_toggle != NULL) {
\t\t((void (*)(id, SEL, id))vayu_f42_orig_vf_toggle)(self, _cmd, zc);
\t}
\tif (zc != NULL && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(zc, sel_registerName("respondsToSelector:"),
\t    sel_registerName("displayZoomFactor"))) {
\t\tdouble dz = ((double (*)(id, SEL))objc_msgSend)(zc, sel_registerName("displayZoomFactor"));
\t\tfloat dig = 1.0f;
\t\tuint32_t sensor = vayu_f42_sensor_for_display_zoom(dz, &dig);
\t\tvayu_f42_write_lens_ipc(sensor, dig);
\t}
}

static void
vayu_f42_install_zoom_ctrl_hooks(void)
{
\tClass zc = objc_getClass("CAMZoomControl");
\tClass vf = objc_getClass("CAMViewfinderViewController");
\tunsigned hooked = 0;

\t/* Always open at 1x Wide (IMX582) on Camera launch */
\tvayu_f42_write_lens_ipc(VAYU_F42_SENSOR_IMX582, 1.0f);

\tif (zc != Nil) {
\t\thooked += vayu_f41_hook_sel_save(zc,
\t\t    "configureForDualDeviceWithZoomFactor:minimumZoomFactor:displayMinimumZoomFactor:"
\t\t    "maximumZoomFactor:displayMaximumZoomFactor:dualCameraSwitchOverZoomFactor:displayDualCameraSwitchOverZoomFactor:",
\t\t    'v', 'v', (IMP)vayu_f42_hook_zc_cfg_dual, &vayu_f42_orig_zc_cfg_dual);
\t\thooked += vayu_f41_hook_sel_save(zc,
\t\t    "configureForToggleOnlyWithZoomFactor:displayZoomFactor:minimumZoomFactor:"
\t\t    "displayMinimumZoomFactor:maximumZoomFactor:displayMaximumZoomFactor:",
\t\t    'v', 'v', (IMP)vayu_f42_hook_zc_cfg_toggle, &vayu_f42_orig_zc_cfg_toggle);
\t\thooked += vayu_f41_hook_sel_save(zc,
\t\t    "_setZoomFactors:displayZoomFactors:zoomFactor:animated:",
\t\t    'v', 'v', (IMP)vayu_f42_hook_zc_set_factors, &vayu_f42_orig_zc_set_factors);
\t} else {
\t\tvayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl class NOT FOUND\\n");
\t}
\tif (vf != Nil) {
\t\thooked += vayu_f41_hook_sel_save(vf,
\t\t    "zoomControl:didChangeSelectedButtonIndex:displayZoomFactor:",
\t\t    'v', 'v', (IMP)vayu_f42_hook_vf_sel_btn, &vayu_f42_orig_vf_sel_btn);
\t\thooked += vayu_f41_hook_sel_save(vf,
\t\t    "zoomControl:didChangeZoomFactor:interactionType:",
\t\t    'v', 'v', (IMP)vayu_f42_hook_vf_chg_zoom, &vayu_f42_orig_vf_chg_zoom);
\t\thooked += vayu_f41_hook_sel_save(vf,
\t\t    "toggleBetweenZoomFactorsForZoomControl:",
\t\t    'v', 'v', (IMP)vayu_f42_hook_vf_toggle, &vayu_f42_orig_vf_toggle);
\t} else {
\t\tvayu_f42_logf("vayu_cam_05x_f42: CAMViewfinderViewController class NOT FOUND\\n");
\t}
\tvayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl/Viewfinder hooks=%u\\n", hooked);
}'''

INJECT_APP_INIT_ANCHOR = (
    '\t\tif (f41c.ui_platter_hook && f41c.cam_05x) { /* f41_02_cam_platter_hook */\n'
    '\t\t\t(void)dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_LAZY | RTLD_GLOBAL);\n'
    '\t\t\tClass cc = objc_getClass("CAMCaptureCapabilities");\n'
    '\t\t\tif (cc != Nil) {\n'
    '\t\t\t\tunsigned hooked = vayu_f41_install_cam_05x_hooks(cc);\n'
    '\t\t\t\tchar fb[160];\n'
    '\t\t\t\tint fn = snprintf(fb, sizeof(fb), "vayu_cam_05x_f41: hooked %u CAMCaptureCapabilities methods + initWithHostProcess: ivars (platter=1 dial=1)\\n", hooked);\n'
    '\t\t\t\tif (fn > 0) say(fb, (size_t)fn);\n'
    '\t\t\t}\n'
    '\t\t} else if (f41c.cam_05x) {\n'
)

INJECT_APP_INIT_REPL = (
    '\t\tstruct vayu_cam_05x_f42_cfg f42c; /* f42_02_cam_init_hook */\n'
    '\t\tvayu_cam_05x_f42_cfg_parse(ba, &f42c);\n'
    '\t\tif (f41c.ui_platter_hook && f41c.cam_05x) { /* f41_02_cam_platter_hook */\n'
    '\t\t\tif (f42c.avgq_hook) {\n'
    '\t\t\t\tvayu_f42_install_avgestalt_hooks();\n'
    '\t\t\t}\n'
    '\t\t\t(void)dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_LAZY | RTLD_GLOBAL);\n'
    '\t\t\tClass cc = objc_getClass("CAMCaptureCapabilities");\n'
    '\t\t\tif (cc != Nil) {\n'
    '\t\t\t\tunsigned hooked = vayu_f41_install_cam_05x_hooks(cc);\n'
    '\t\t\t\tchar fb[192];\n'
    '\t\t\t\tint fn = snprintf(fb, sizeof(fb), "vayu_cam_05x_f42: hooked %u CAMCaptureCapabilities methods + initWithHostProcess: ivars (platter=1 dial=1 avgq=%d)\\n", hooked, f42c.avgq_hook ? 1 : 0);\n'
    '\t\t\t\tif (fn > 0) say(fb, (size_t)fn);\n'
    '\t\t\t}\n'
    '\t\t\tif (f42c.avdev_hook) {\n'
    '\t\t\t\tvayu_f42_install_avdev_hooks();\n'
    '\t\t\t}\n'
    '\t\t\tif (f42c.zoom_ctrl_hook) {\n'
    '\t\t\t\tvayu_f42_install_zoom_ctrl_hooks();\n'
    '\t\t\t}\n'
    '\t\t} else if (f41c.cam_05x) {\n'
)


def patch_inject_app(src_dir: str, dry_run: bool) -> bool:
    path = os.path.join(src_dir, "inject_app.c")
    orig = open(path, "r", encoding="utf-8").read()
    cur = orig
    changed = False

    cur, c = replace_once(cur, INJECT_APP_INCLUDE_ANCHOR, INJECT_APP_INCLUDE_REPL,
                          "f42_02_inject_app_hdr", "inject_app.c include")
    changed |= c
    cur, c = replace_once(cur, INJECT_APP_F41_BLOCK_ANCHOR, INJECT_APP_F42_BLOCK_REPL,
                          "f42_02_cam_05x_pill", "inject_app.c F42 hooks")
    changed |= c
    cur, c = replace_once(cur, INJECT_APP_INIT_ANCHOR, INJECT_APP_INIT_REPL,
                          "f42_02_cam_init_hook", "inject_app.c hakios_app_init")
    changed |= c

    check_c_braces(cur, path)
    if changed and not dry_run:
        open(path, "w", encoding="utf-8").write(cur)
    return changed


# ---------------------------------------------------------------------------
# 2. camera_device.c: BravoSwitchOver + DeviceType=8 + zero-freeze switch + preview diag
# ---------------------------------------------------------------------------

CAMDEV_INCLUDE_ANCHOR = '#include "cam_05x_ui_logic.h" /* f41_02_camdev_hdr */\n'
CAMDEV_INCLUDE_REPL = (
    '#include "cam_05x_ui_logic.h" /* f41_02_camdev_hdr */\n'
    '#include "cam_05x_f42_logic.h" /* f42_02_camdev_hdr */\n'
    '#include <sys/stat.h>\n'
    'static const struct vayu_cam_05x_f42_cfg *vayu_f42_cfg_get(void);\n'
)

CAMDEV_DELIVER_DIAG_ANCHOR = (
    '\t\tCVPixelBufferUnlockBaseAddress(pb, 0);\n'
    '\n'
    '\t\t/* Release s->lock across the graph callback to prevent deadlock if the graph queries properties. */\n'
)
CAMDEV_DELIVER_DIAG_REPL = (
    '\t\t/* f42_02_preview_diag: log st.mean[1], exposure_lines, gain, y[0..3] on first 3 preview frames */\n'
    '\t\tif (!still && vayu_f42_cfg_get()->preview_diag && vayu_f42_preview_diag_should_log(out->rendered)) {\n'
    '\t\t\tunsigned y0 = 0, y1 = 0, y2 = 0, y3 = 0, yc = 0;\n'
    '\t\t\tif (pf == PF_BGRA) {\n'
    '\t\t\t\tconst uint8_t *bp = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);\n'
    '\t\t\t\tif (bp != NULL && width >= 4) {\n'
    '\t\t\t\t\ty0 = bp[0]; y1 = bp[1]; y2 = bp[2]; y3 = bp[3];\n'
    '\t\t\t\t\tyc = bp[(size_t)(height / 2) * stride + (size_t)(width / 2) * 4u + 1u];\n'
    '\t\t\t\t}\n'
    '\t\t\t} else {\n'
    '\t\t\t\tconst uint8_t *yp = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);\n'
    '\t\t\t\tsize_t ystr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);\n'
    '\t\t\t\tif (yp != NULL && width >= 4 && ystr >= width) {\n'
    '\t\t\t\t\ty0 = yp[0]; y1 = yp[1]; y2 = yp[2]; y3 = yp[3];\n'
    '\t\t\t\t\tyc = yp[(size_t)(height / 2) * ystr + (size_t)(width / 2)];\n'
    '\t\t\t\t}\n'
    '\t\t\t}\n'
    '\t\t\tsay("vayu_cam_05x_f42: preview#%llu (%s s%u %ux%u->%ux%u): st.mean[1]=%.1f exposure_lines=%u gain=%u/%u y[0..3]=%u,%u,%u,%u center=%u",\n'
    '\t\t\t    (unsigned long long)out->rendered, out->name, f->sensor, f->width, f->height, width, height,\n'
    '\t\t\t    st != NULL ? st->mean[1] : -1.0, f->exposure_lines, f->gain, f->gain_unity, y0, y1, y2, y3, yc);\n'
    '\t\t}\n'
    '\t\tCVPixelBufferUnlockBaseAddress(pb, 0);\n'
    '\n'
    '\t\t/* Release s->lock across the graph callback to prevent deadlock if the graph queries properties. */\n'
)

CAMDEV_ASK_MODE_ANCHOR = (
    'static bool\n'
    'camera_ask_mode(int device, const struct stream *s, int mode)\n'
    '{\n'
    '\tstruct hakios_camera_command c = {\n'
    '\t\t.command = HAKIOS_CAMERA_SENSOR,\n'
    '\t\t.a = s->camera->sensor,\n'
    '\t\t.b = mode == FRAME_MODE_STILLS ? 1u : 0u,\n'
    '\t};\n'
)
CAMDEV_ASK_MODE_REPL = (
    'static bool\n'
    'camera_ask_mode_sensor(int device, uint32_t sensor, int mode)\n'
    '{\n'
    '\t/* f42_02_ask_sensor: allow explicit physical rear sensor (1=IMX582, 3=OV8856) */\n'
    '\tstruct hakios_camera_command c = {\n'
    '\t\t.command = HAKIOS_CAMERA_SENSOR,\n'
    '\t\t.a = sensor,\n'
    '\t\t.b = mode == FRAME_MODE_STILLS ? 1u : 0u,\n'
    '\t};\n'
)

CAMDEV_ASK_MODE_END_ANCHOR = (
    '\treturn write(device, &c, sizeof(c)) == (ssize_t)sizeof(c);\n'
    '}\n'
    '\n'
    '/* ---- cam_hdr=1: the photograph\'s frames, collected from the stills mode\'s ------------------------------ */\n'
)
CAMDEV_ASK_MODE_END_REPL = (
    '\treturn write(device, &c, sizeof(c)) == (ssize_t)sizeof(c);\n'
    '}\n'
    '\n'
    'static bool\n'
    'camera_ask_mode(int device, const struct stream *s, int mode)\n'
    '{\n'
    '\treturn camera_ask_mode_sensor(device, s->camera->sensor, mode);\n'
    '}\n'
    '\n'
    '/* f42_02_lens_ipc_poll: mtime-cached read of /private/var/tmp/vayu_cam_05x_lens */\n'
    'static bool\n'
    'vayu_f42_poll_lens_ipc(uint32_t *sensor_out, float *zoom_out)\n'
    '{\n'
    '\tstatic time_t last_mtime = 0;\n'
    '\tstatic off_t last_size = -1;\n'
    '\tstatic bool have = false;\n'
    '\tstatic uint32_t cached_sensor = VAYU_F42_SENSOR_IMX582;\n'
    '\tstatic float cached_zoom = 1.0f;\n'
    '\tstruct stat st;\n'
    '\tif (stat(VAYU_F42_LENS_IPC_PATH, &st) != 0) {\n'
    '\t\treturn false;\n'
    '\t}\n'
    '\tif (!have || st.st_mtime != last_mtime || st.st_size != last_size) {\n'
    '\t\tchar buf[64];\n'
    '\t\tint fd = open(VAYU_F42_LENS_IPC_PATH, O_RDONLY);\n'
    '\t\tif (fd >= 0) {\n'
    '\t\t\tssize_t nr = read(fd, buf, sizeof(buf) - 1u);\n'
    '\t\t\tclose(fd);\n'
    '\t\t\tif (nr > 0) {\n'
    '\t\t\t\tbuf[nr] = \'\\0\';\n'
    '\t\t\t\tif (vayu_f42_lens_ipc_parse(buf, &cached_sensor, &cached_zoom)) {\n'
    '\t\t\t\t\thave = true;\n'
    '\t\t\t\t\tlast_mtime = st.st_mtime;\n'
    '\t\t\t\t\tlast_size = st.st_size;\n'
    '\t\t\t\t}\n'
    '\t\t\t}\n'
    '\t\t}\n'
    '\t}\n'
    '\tif (!have) return false;\n'
    '\tif (sensor_out) *sensor_out = cached_sensor;\n'
    '\tif (zoom_out) *zoom_out = cached_zoom;\n'
    '\treturn true;\n'
    '}\n'
    '\n'
    '/* ---- cam_hdr=1: the photograph\'s frames, collected from the stills mode\'s ------------------------------ */\n'
)

CAMDEV_WORKER_INIT_ANCHOR = (
    '\twhile (s->running && failures < 5) {\n'
)
CAMDEV_WORKER_INIT_REPL = (
    '\tuint32_t active_sensor = s->camera->sensor; /* f42_02_worker_sensor */\n'
    '\tfloat active_ipc_zoom = 0.0f;\n'
    '\twhile (s->running && failures < 5) {\n'
    '\t\tif (s->camera->sensor == VAYU_F42_SENSOR_IMX582 && !vayu_dualwide_session &&\n'
    '\t\t    vayu_f42_cfg_get()->zoom_ctrl_hook) {\n'
    '\t\t\tuint32_t isens = VAYU_F42_SENSOR_IMX582, wsens = active_sensor;\n'
    '\t\t\tfloat izoom = 1.0f, wzoom = s->zoom;\n'
    '\t\t\tbool iv = vayu_f42_poll_lens_ipc(&isens, &izoom);\n'
    '\t\t\tvayu_f42_resolve_worker_sensor(s->camera->sensor, vayu_dualwide_session,\n'
    '\t\t\t    iv, isens, izoom, s->zoom, &wsens, &wzoom);\n'
    '\t\t\tif (iv) active_ipc_zoom = wzoom;\n'
    '\t\t\tif (wsens != active_sensor) {\n'
    '\t\t\t\tsay("vayu_cam_05x_f42: in-stream rear sensor switch %u -> %u (zoom %.2f)",\n'
    '\t\t\t\t    active_sensor, wsens, (double)wzoom);\n'
    '\t\t\t\tactive_sensor = wsens;\n'
    '\t\t\t\tfree(buffer);\n'
    '\t\t\t\tbuffer = NULL;\n'
    '\t\t\t\ts->frame_mode = FRAME_MODE_NONE;\n'
    '\t\t\t\ts->mode_asked = FRAME_MODE_NONE;\n'
    '\t\t\t}\n'
    '\t\t} else {\n'
    '\t\t\tactive_sensor = s->camera->sensor;\n'
    '\t\t\tactive_ipc_zoom = 0.0f;\n'
    '\t\t}\n'
)

CAMDEV_WORKER_BIN0_ANCHOR = (
    '\t\t\t/* f41_02_uw_bin0: keep OV8856 in 60fps bin0 (1632x1224) for preview unless still requested */\n'
    '\t\t\tif (!vayu_f41_prefer_uw_bin0(s->camera->sensor, photograph_wanted(s), vayu_f41_cfg_get()->uw_preview_bin0)) {\n'
)
CAMDEV_WORKER_BIN0_REPL = (
    '\t\t\t/* f41_02_uw_bin0 + f42_02_bin0_active: keep OV8856 in 60fps bin0 (1632x1224) for preview */\n'
    '\t\t\tif (!vayu_f41_prefer_uw_bin0(active_sensor, photograph_wanted(s), vayu_f41_cfg_get()->uw_preview_bin0)) {\n'
)

CAMDEV_WORKER_HEAD_ANCHOR = (
    '\t\t\tif (head.sensor != s->camera->sensor || head.mode != (uint32_t)want) {\n'
)
CAMDEV_WORKER_HEAD_REPL = (
    '\t\t\tif (head.sensor != active_sensor || head.mode != (uint32_t)want) { /* f42_02_head_sensor */\n'
)

CAMDEV_WORKER_ASK_ANCHOR = (
    '\t\t\t\t\tif (!camera_ask_mode(device, s, want)) {\n'
    '\t\t\t\t\t\tfailures++;\n'
    '\t\t\t\t\t\ts->mode_asked = FRAME_MODE_NONE;        /* (ask again at the next header) */\n'
    '\t\t\t\t\t\tif (want == FRAME_MODE_STILLS && errno == EINVAL) {\n'
    '\t\t\t\t\t\t\ts->still_ok = false;\n'
    '\t\t\t\t\t\t\ts->still_since = 0;\n'
    '\t\t\t\t\t\t\tsay("the kernel does not take the stills mode (SENSOR b = 1): "\n'
    '\t\t\t\t\t\t\t    "the photographs come from the preview\'s frames");\n'
    '\t\t\t\t\t\t}\n'
    '\t\t\t\t\t} else {\n'
    '\t\t\t\t\t\tsay("the kernel\'s frames are camera %u mode %u: to camera %u mode %d (%s)", head.sensor,\n'
    '\t\t\t\t\t\t    head.mode, s->camera->sensor, want,\n'
    '\t\t\t\t\t\t    want == FRAME_MODE_STILLS ? "the full stills mode" : "the usual mode");\n'
    '\t\t\t\t\t}\n'
)
CAMDEV_WORKER_ASK_REPL = (
    '\t\t\t\t\tif (!camera_ask_mode_sensor(device, active_sensor, want)) { /* f42_02_ask_active */\n'
    '\t\t\t\t\t\tfailures++;\n'
    '\t\t\t\t\t\ts->mode_asked = FRAME_MODE_NONE;        /* (ask again at the next header) */\n'
    '\t\t\t\t\t\tif (want == FRAME_MODE_STILLS && errno == EINVAL) {\n'
    '\t\t\t\t\t\t\ts->still_ok = false;\n'
    '\t\t\t\t\t\t\ts->still_since = 0;\n'
    '\t\t\t\t\t\t\tsay("the kernel does not take the stills mode (SENSOR b = 1): "\n'
    '\t\t\t\t\t\t\t    "the photographs come from the preview\'s frames");\n'
    '\t\t\t\t\t\t}\n'
    '\t\t\t\t\t} else {\n'
    '\t\t\t\t\t\tsay("the kernel\'s frames are camera %u mode %u: to camera %u mode %d (%s)", head.sensor,\n'
    '\t\t\t\t\t\t    head.mode, active_sensor, want,\n'
    '\t\t\t\t\t\t    want == FRAME_MODE_STILLS ? "the full stills mode" : "the usual mode");\n'
    '\t\t\t\t\t}\n'
)

CAMDEV_WORKER_ZOOM_ANCHOR = '\t\tisp.zoom = s->zoom;\n'
CAMDEV_WORKER_ZOOM_REPL = (
    '\t\tisp.zoom = (active_ipc_zoom >= 1.0f) ? active_ipc_zoom : s->zoom; /* f42_02_active_zoom */\n'
)

CAMDEV_F42_CFG_ANCHOR = 'static const struct vayu_cam_05x_f41_cfg *\nvayu_f41_cfg_get(void)\n'
CAMDEV_F42_CFG_REPL = '''/* f42_02_camdev_cfg */
static struct vayu_cam_05x_f42_cfg vayu_f42_cfg_cached;
static bool vayu_f42_cfg_inited;

static const struct vayu_cam_05x_f42_cfg *
vayu_f42_cfg_get(void)
{
\tif (!vayu_f42_cfg_inited) {
\t\tchar ba[4096];
\t\tsize_t bsz = sizeof(ba) - 1;
\t\tmemset(ba, 0, sizeof(ba));
\t\tif (sysctlbyname("kern.bootargs", ba, &bsz, NULL, 0) == 0) {
\t\t\tvayu_cam_05x_f42_cfg_parse(ba, &vayu_f42_cfg_cached);
\t\t}
\t\tvayu_f42_cfg_inited = true;
\t}
\treturn &vayu_f42_cfg_cached;
}

static const struct vayu_cam_05x_f41_cfg *
vayu_f41_cfg_get(void)
'''

CAMDEV_SELECT_GUARD_ANCHOR = (
    '\tsay("vayu_cam_05x: select sensor %d (%s)", sensor, stream_of(target)->camera->name);\n'
    '\t(void)stream_begin_locked(target, graph || any_graph);\n'
)
CAMDEV_SELECT_GUARD_REPL = (
    '\t/* f42_02_handler_guard: never hand off to a rear stream with NULL preview handler (prevents freeze) */\n'
    '\tif (vayu_f42_cfg_get()->zoom_ctrl_hook && stream_of(target)->out[0].handler == NULL) {\n'
    '\t\tpthread_mutex_unlock(&switch_lock);\n'
    '\t\tsay("vayu_cam_05x_f42: skip stream handoff to sensor %d (no preview handler; in-stream fallback)", sensor);\n'
    '\t\treturn;\n'
    '\t}\n'
    '\tsay("vayu_cam_05x: select sensor %d (%s)", sensor, stream_of(target)->camera->name);\n'
    '\t(void)stream_begin_locked(target, graph || any_graph);\n'
)

CAMDEV_SG_PROPS_ANCHOR = '\t{ "ZoomFactorByPortTypeAndOutput", "Dictionary", "ReadWrite" },\n};\n'
CAMDEV_SG_PROPS_REPL = (
    '\t{ "ZoomFactorByPortTypeAndOutput", "Dictionary", "ReadWrite" },\n'
    '\t/* f42_02_sg_bravo_props */\n'
    '\t{ "BravoSwitchOverVideoZoomFactors", "Collection", "ReadOnly" },\n'
    '\t{ "SupportedConstituentDeviceTypes", "Collection", "ReadOnly" },\n'
    '\t{ "ConstituentDeviceTypes", "Collection", "ReadOnly" },\n'
    '\t{ "DeviceType", "Number", "ReadOnly" },\n'
    '};\n'
)

CAMDEV_SG_COPY_ANCHOR = (
    '\t} else if (key_is(key, "ZoomFactorByPortTypeAndOutput")) {\n'
    '\t\tvalue = sg->zoom_by_port != NULL ? CFRetain(sg->zoom_by_port) :\n'
    '\t\t    CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);\n'
    '\t} else {\n'
)
CAMDEV_SG_COPY_REPL = (
    '\t} else if (key_is(key, "ZoomFactorByPortTypeAndOutput")) {\n'
    '\t\tvalue = sg->zoom_by_port != NULL ? CFRetain(sg->zoom_by_port) :\n'
    '\t\t    CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);\n'
    '\t} else if (key_is(key, "BravoSwitchOverVideoZoomFactors")) { /* f42_02_sg_bravo_copy */\n'
    '\t\tint sw = VAYU_F42_SWITCHOVER_INT;\n'
    '\t\tCFNumberRef nsw = CFNumberCreate(NULL, kCFNumberIntType, &sw);\n'
    '\t\tconst void *vals[1] = { nsw };\n'
    '\t\tvalue = CFArrayCreate(NULL, vals, 1, &kCFTypeArrayCallBacks);\n'
    '\t\tCFRelease(nsw);\n'
    '\t} else if (key_is(key, "SupportedConstituentDeviceTypes") || key_is(key, "ConstituentDeviceTypes")) {\n'
    '\t\tint dt_uw = VAYU_F42_FCS_DEV_TYPE_ULTRAWIDE, dt_w = VAYU_F42_FCS_DEV_TYPE_WIDE;\n'
    '\t\tCFNumberRef nuw = CFNumberCreate(NULL, kCFNumberIntType, &dt_uw);\n'
    '\t\tCFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &dt_w);\n'
    '\t\tconst void *vals[2] = { nuw, nw };\n'
    '\t\tvalue = CFArrayCreate(NULL, vals, 2, &kCFTypeArrayCallBacks);\n'
    '\t\tCFRelease(nuw);\n'
    '\t\tCFRelease(nw);\n'
    '\t} else if (key_is(key, "DeviceType")) {\n'
    '\t\tint dt = VAYU_F42_FCS_DEV_TYPE_DUAL_WIDE;\n'
    '\t\tvalue = CFNumberCreate(NULL, kCFNumberIntType, &dt);\n'
    '\t} else {\n'
)


def patch_camera_device(src_dir: str, dry_run: bool) -> bool:
    path = os.path.join(src_dir, "camera_device.c")
    orig = open(path, "r", encoding="utf-8").read()
    cur = orig
    changed = False

    patches = [
        (CAMDEV_INCLUDE_ANCHOR, CAMDEV_INCLUDE_REPL, "f42_02_camdev_hdr", "camera_device.c include"),
        (CAMDEV_DELIVER_DIAG_ANCHOR, CAMDEV_DELIVER_DIAG_REPL, "f42_02_preview_diag", "camera_device.c preview diag"),
        (CAMDEV_ASK_MODE_ANCHOR, CAMDEV_ASK_MODE_REPL, "f42_02_ask_sensor", "camera_device.c ask_mode_sensor"),
        (CAMDEV_ASK_MODE_END_ANCHOR, CAMDEV_ASK_MODE_END_REPL, "f42_02_lens_ipc_poll", "camera_device.c lens ipc poll"),
        (CAMDEV_WORKER_INIT_ANCHOR, CAMDEV_WORKER_INIT_REPL, "f42_02_worker_sensor", "camera_device.c worker sensor"),
        (CAMDEV_WORKER_BIN0_ANCHOR, CAMDEV_WORKER_BIN0_REPL, "f42_02_bin0_active", "camera_device.c bin0 active"),
        (CAMDEV_WORKER_HEAD_ANCHOR, CAMDEV_WORKER_HEAD_REPL, "f42_02_head_sensor", "camera_device.c head sensor"),
        (CAMDEV_WORKER_ASK_ANCHOR, CAMDEV_WORKER_ASK_REPL, "f42_02_ask_active", "camera_device.c ask active"),
        (CAMDEV_WORKER_ZOOM_ANCHOR, CAMDEV_WORKER_ZOOM_REPL, "f42_02_active_zoom", "camera_device.c active zoom"),
        (CAMDEV_F42_CFG_ANCHOR, CAMDEV_F42_CFG_REPL, "f42_02_camdev_cfg", "camera_device.c f42 cfg"),
        (CAMDEV_SELECT_GUARD_ANCHOR, CAMDEV_SELECT_GUARD_REPL, "f42_02_handler_guard", "camera_device.c handler guard"),
        (CAMDEV_SG_PROPS_ANCHOR, CAMDEV_SG_PROPS_REPL, "f42_02_sg_bravo_props", "camera_device.c sg_props"),
        (CAMDEV_SG_COPY_ANCHOR, CAMDEV_SG_COPY_REPL, "f42_02_sg_bravo_copy", "camera_device.c sg_copy_property"),
    ]
    for anc, repl, sent, lbl in patches:
        cur, c = replace_once(cur, anc, repl, sent, lbl)
        changed |= c

    check_c_braces(cur, path)
    if changed and not dry_run:
        open(path, "w", encoding="utf-8").write(cur)
    return changed


# ---------------------------------------------------------------------------
# 3. inject_media.c: FigCaptureSourceBackings BravoSwitchOver=@[@2], DeviceType=8
# ---------------------------------------------------------------------------

MEDIA_INCLUDE_ANCHOR = '#include <sys/ucontext.h>\n'
MEDIA_INCLUDE_REPL = (
    '#include <sys/ucontext.h>\n'
    '#include "cam_05x_f42_logic.h" /* f42_02_inject_media_hdr */\n'
)

MEDIA_HOOK_HELPER_ANCHOR = 'static float semantic_tone_bias(id self, SEL _cmd);\n'
MEDIA_HOOK_HELPER_REPL = '''/* f42_02_fcs_source_info_hook */
static bool vayu_f42_fcs_fix;
static IMP original_fcs_source_info_dicts;

static void
vayu_f42_patch_fcs_attrs(CFMutableDictionaryRef attrs)
{
\tint dt = VAYU_F42_FCS_DEV_TYPE_DUAL_WIDE;
\tint sw = VAYU_F42_SWITCHOVER_INT;
\tint c_uw = VAYU_F42_FCS_DEV_TYPE_ULTRAWIDE;
\tint c_w = VAYU_F42_FCS_DEV_TYPE_WIDE;
\tCFNumberRef ndt = CFNumberCreate(NULL, kCFNumberIntType, &dt);
\tCFNumberRef nsw = CFNumberCreate(NULL, kCFNumberIntType, &sw);
\tCFNumberRef nuw = CFNumberCreate(NULL, kCFNumberIntType, &c_uw);
\tCFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &c_w);
\tif (ndt != NULL) {
\t\tCFDictionarySetValue(attrs, CFSTR("DeviceType"), ndt);
\t\tCFRelease(ndt);
\t}
\tif (nsw != NULL) {
\t\tconst void *sw_vals[1] = { nsw };
\t\tCFArrayRef sw_arr = CFArrayCreate(NULL, sw_vals, 1, &kCFTypeArrayCallBacks);
\t\tif (sw_arr != NULL) {
\t\t\tCFDictionarySetValue(attrs, CFSTR("BravoSwitchOverVideoZoomFactors"), sw_arr);
\t\t\tCFRelease(sw_arr);
\t\t}
\t\tCFRelease(nsw);
\t}
\tif (nuw != NULL && nw != NULL) {
\t\tconst void *c_vals[2] = { nuw, nw };
\t\tCFArrayRef c_arr = CFArrayCreate(NULL, c_vals, 2, &kCFTypeArrayCallBacks);
\t\tif (c_arr != NULL) {
\t\t\tCFDictionarySetValue(attrs, CFSTR("SupportedConstituentDeviceTypes"), c_arr);
\t\t\tCFDictionarySetValue(attrs, CFSTR("ConstituentDeviceTypes"), c_arr);
\t\t\tCFRelease(c_arr);
\t\t}
\t}
\tif (nuw != NULL) CFRelease(nuw);
\tif (nw != NULL) CFRelease(nw);
}

static id
vayu_f42_fcs_source_info_dicts(id self, SEL selector)
{
\tstatic bool logged_once;
\tid orig = original_fcs_source_info_dicts != NULL ?
\t    ((id (*)(id, SEL))original_fcs_source_info_dicts)(self, selector) : nil;
\tif (!vayu_f42_fcs_fix || orig == nil || CFGetTypeID((CFTypeRef)orig) != CFArrayGetTypeID()) {
\t\treturn orig;
\t}
\tCFArrayRef arr = (CFArrayRef)orig;
\tCFIndex cnt = CFArrayGetCount(arr);
\tCFMutableArrayRef out = CFArrayCreateMutableCopy(NULL, cnt, arr);
\tif (out == NULL) return orig;
\tunsigned patched = 0;

\tfor (CFIndex i = 0; i < cnt; i++) {
\t\tCFTypeRef item = CFArrayGetValueAtIndex(arr, i);
\t\tif (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
\t\tCFDictionaryRef d = (CFDictionaryRef)item;
\t\tCFTypeRef sub = CFDictionaryGetValue(d, CFSTR("Attributes"));
\t\tCFDictionaryRef ad = (sub != NULL && CFGetTypeID(sub) == CFDictionaryGetTypeID()) ?
\t\t    (CFDictionaryRef)sub : d;
\t\tCFTypeRef uid_ref = CFDictionaryGetValue(d, CFSTR("UniqueID"));
\t\tif (uid_ref == NULL) uid_ref = CFDictionaryGetValue(ad, CFSTR("UniqueID"));
\t\tCFTypeRef dt_ref = CFDictionaryGetValue(ad, CFSTR("DeviceType"));
\t\tif (dt_ref == NULL) dt_ref = CFDictionaryGetValue(d, CFSTR("DeviceType"));
\t\tchar ubuf[128] = "";
\t\tint dt_val = -1;
\t\tif (uid_ref != NULL && CFGetTypeID(uid_ref) == CFStringGetTypeID()) {
\t\t\t(void)CFStringGetCString((CFStringRef)uid_ref, ubuf, sizeof(ubuf), kCFStringEncodingUTF8);
\t\t}
\t\tif (dt_ref != NULL && CFGetTypeID(dt_ref) == CFNumberGetTypeID()) {
\t\t\t(void)CFNumberGetValue((CFNumberRef)dt_ref, kCFNumberIntType, &dt_val);
\t\t}
\t\tif (!logged_once && (ubuf[0] != '\\0' || dt_val >= 0)) {
\t\t\tsay("hakios: mediaserverd: f42 sourceInfo[%ld]: uid=%s devType=%d\\n",
\t\t\t    (long)i, ubuf[0] ? ubuf : "?", dt_val);
\t\t}
\t\tif (vayu_f42_is_dualwide_fcs_dict(ubuf, dt_val)) {
\t\t\tCFMutableDictionaryRef dm = CFDictionaryCreateMutableCopy(NULL, 0, d);
\t\t\tif (dm != NULL) {
\t\t\t\tif (ad != d) {
\t\t\t\t\tCFMutableDictionaryRef am = CFDictionaryCreateMutableCopy(NULL, 0, ad);
\t\t\t\t\tif (am != NULL) {
\t\t\t\t\t\tvayu_f42_patch_fcs_attrs(am);
\t\t\t\t\t\tCFDictionarySetValue(dm, CFSTR("Attributes"), am);
\t\t\t\t\t\tCFRelease(am);
\t\t\t\t\t}
\t\t\t\t} else {
\t\t\t\t\tvayu_f42_patch_fcs_attrs(dm);
\t\t\t\t}
\t\t\t\tCFArraySetValueAtIndex(out, i, dm);
\t\t\t\tCFRelease(dm);
\t\t\t\tpatched++;
\t\t\t}
\t\t}
\t}
\tif (!logged_once) {
\t\tlogged_once = true;
\t\tsay("hakios: mediaserverd: f42 patched %u/%ld DualWide FigCaptureSourceBackings entries (BravoSwitchOver=@[@2], DeviceType=8)\\n",
\t\t    patched, (long)cnt);
\t}
\tif (patched == 0) {
\t\tCFRelease(out);
\t\treturn orig;
\t}
\treturn ((id (*)(id, SEL))objc_msgSend)((id)out, sel_registerName("autorelease"));
}

static float semantic_tone_bias(id self, SEL _cmd);
'''

MEDIA_REPL_TABLE_ANCHOR = (
    '\t{ "FigCaptureStillImageSettings", "outputFileType", 0, (IMP)still_output_file_type, &original_still_output_file_type, true,\n'
    '\t  false, false, false },\n'
)
MEDIA_REPL_TABLE_REPL = (
    '\t{ "FigCaptureStillImageSettings", "outputFileType", 0, (IMP)still_output_file_type, &original_still_output_file_type, true,\n'
    '\t  false, false, false },\n'
    '\t/* f42_02_fcs_repl */\n'
    '\t{ "FigCaptureSourceBackings", "sourceInfoDictionaries", 0, (IMP)vayu_f42_fcs_source_info_dicts,\n'
    '\t  &original_fcs_source_info_dicts, true, false, false, false },\n'
)

MEDIA_INIT_PARSE_ANCHOR = (
    '\t\tif (strstr(arguments, "vayu_cam_photo_jpeg=1") != NULL) {\n'
    '\t\t\tphoto_format = 0;\n'
    '\t\t}\n'
)
MEDIA_INIT_PARSE_REPL = (
    '\t\t{ /* f42_02_media_bootargs */\n'
    '\t\t\tstruct vayu_cam_05x_f42_cfg f42m;\n'
    '\t\t\tvayu_cam_05x_f42_cfg_parse(arguments, &f42m);\n'
    '\t\t\tvayu_f42_fcs_fix = f42m.fcs_attr_fix;\n'
    '\t\t\tif (vayu_f42_fcs_fix) {\n'
    '\t\t\t\tsay("hakios: mediaserverd: f42 DualWide FigCaptureSource attributes active (BravoSwitchOver=@[@2], DeviceType=8)\\n");\n'
    '\t\t\t}\n'
    '\t\t}\n'
    '\t\tif (strstr(arguments, "vayu_cam_photo_jpeg=1") != NULL) {\n'
    '\t\t\tphoto_format = 0;\n'
    '\t\t}\n'
)


def patch_inject_media(src_dir: str, dry_run: bool) -> bool:
    path = os.path.join(src_dir, "inject_media.c")
    orig = open(path, "r", encoding="utf-8").read()
    cur = orig
    changed = False

    patches = [
        (MEDIA_INCLUDE_ANCHOR, MEDIA_INCLUDE_REPL, "f42_02_inject_media_hdr", "inject_media.c include"),
        (MEDIA_HOOK_HELPER_ANCHOR, MEDIA_HOOK_HELPER_REPL, "f42_02_fcs_source_info_hook", "inject_media.c fcs hook"),
        (MEDIA_REPL_TABLE_ANCHOR, MEDIA_REPL_TABLE_REPL, "f42_02_fcs_repl", "inject_media.c replacements"),
        (MEDIA_INIT_PARSE_ANCHOR, MEDIA_INIT_PARSE_REPL, "f42_02_media_bootargs", "inject_media.c bootargs"),
    ]
    for anc, repl, sent, lbl in patches:
        cur, c = replace_once(cur, anc, repl, sent, lbl)
        changed |= c

    check_c_braces(cur, path)
    if changed and not dry_run:
        open(path, "w", encoding="utf-8").write(cur)
    return changed


# ---------------------------------------------------------------------------
# 4. camera_isp.c: explicit isp->fast.preview_half + bounds guard
# ---------------------------------------------------------------------------

CAMISP_GUARD_ANCHOR = (
    '\t/* f41_02_fast_downscale: full-sensor stills-mode preview (4000x3000/3264x2448 -> 1440x1080) */\n'
    '\tif ((cw >= width || ch >= height) && width <= 4096 && isp->fast.neon && vayu_f41_fast_preview_enabled()) {\n'
)
CAMISP_GUARD_REPL = (
    '\t/* f42_02_preview_half_guard: explicit isp->fast.preview_half + bounds guard before fast downscale */\n'
    '\tif (isp->fast.preview_half && (cw >= width || ch >= height) && width <= 4096 &&\n'
    '\t    f->width >= 4u && f->height >= 4u && raw != NULL && y != NULL && uv != NULL &&\n'
    '\t    isp->fast.neon && vayu_f41_fast_preview_enabled()) {\n'
)


def patch_camera_isp(src_dir: str, dry_run: bool) -> bool:
    path = os.path.join(src_dir, "camera_isp.c")
    orig = open(path, "r", encoding="utf-8").read()
    cur = orig
    changed = False

    cur, c = replace_once(cur, CAMISP_GUARD_ANCHOR, CAMISP_GUARD_REPL,
                          "f42_02_preview_half_guard", "camera_isp.c preview_half guard")
    changed |= c

    check_c_braces(cur, path)
    if changed and not dry_run:
        open(path, "w", encoding="utf-8").write(cur)
    return changed


def install_header(src_dir: str, dry_run: bool) -> bool:
    here = os.path.dirname(os.path.abspath(__file__))
    src = os.path.join(here, "cam_05x_f42_logic.h")
    dst = os.path.join(src_dir, "cam_05x_f42_logic.h")
    src_bytes = open(src, "rb").read()
    check_c_braces(src_bytes.decode("utf-8"), src)
    if os.path.exists(dst) and open(dst, "rb").read() == src_bytes:
        return False
    if not dry_run:
        shutil.copyfile(src, dst)
    return True


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Apply HakiOS F42-02 iOS 16.5 Camera [0.5x | 1x] DualWide Pill + Preview Hygiene patches"
    )
    ap.add_argument("--userland-src", required=True, help="Path to F41-patched userland/src directory")
    ap.add_argument("--dry-run", action="store_true", help="Verify anchors & braces without writing files")
    args = ap.parse_args()

    c_hdr = install_header(args.userland_src, args.dry_run)
    c_app = patch_inject_app(args.userland_src, args.dry_run)
    c_dev = patch_camera_device(args.userland_src, args.dry_run)
    c_med = patch_inject_media(args.userland_src, args.dry_run)
    c_isp = patch_camera_isp(args.userland_src, args.dry_run)

    mode = "DRY-RUN" if args.dry_run else "APPLIED"
    print(
        f"[{mode}] cam_05x_f42_logic.h={c_hdr} inject_app.c={c_app} "
        f"camera_device.c={c_dev} inject_media.c={c_med} camera_isp.c={c_isp}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
