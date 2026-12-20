/*
 * vayu_libprefs27.f42.m -- Universal arm64 + arm64e (-fno-ptrauth-returns safe)
 * Settings -> General -> About 100% Bulletproof Push Fix for iOS 27 (Round f42-05).
 *
 * Fixes all 6 R42-04 verified edge cases over f41:
 *   1. Multi-string cell subtree scanner (vp42_scan_view_for_about): scans text,
 *      attributedText, UIListContentConfiguration (text/secondaryText), accessibilityLabel,
 *      accessibilityValue, accessibilityIdentifier, accessibilityElements, and ALL subviews;
 *      never stops early on an SF Symbol icon ("Info") or disclosure chevron!
 *   2. UIWindow -sendEvent: tracks UITouchPhaseBegan/Moved/Cancelled/Ended in window
 *      coordinates (rejects scroll drags > 12.0 pt), requires top_is_general && !top_is_about,
 *      checks accessibilityIdentifier, and raises superview walk cap from 12 to 24 hops.
 *   3. Pure SwiftUI row container fallback: when walking up 24 hops inside General, handles
 *      both UI*Cell / ListCoreCellHost AND pure SwiftUI row containers (28..120 pt height,
 *      >= 180 pt width) without leaking into multi-row section wrappers or UIScrollView.
 *   4. Owning UINavigationController discovery: prefers UIResponder nextResponder chain (48
 *      hops), and in UISplitViewController window fallback verifies [row_view isDescendantOfView:nav.view].
 *   5. Dual async PSGAboutController recheck (450 ms first check + 900 ms second check)
 *      before replacing an empty controller with native 3-section VayuAboutViewController
 *      (UITableViewStyleInsetGrouped, real statfs/sysctl/MG facts, zero hardcoded storage lies).
 *   6. Keeps vayu_about27_mg_patch=0 by default (unsafe without trampoline) and writes
 *      concise grep-friendly status lines to /dev/console.
 *
 * Build (macbuild, clang, iOS SDK, arm64e PAC-safe):
 *   SDK=$(xcrun --sdk iphoneos --show-sdk-path)
 *   clang -arch arm64 -arch arm64e -fno-ptrauth-returns -dynamiclib -fobjc-arc \
 *         -O2 -Wall -Wextra -Werror \
 *         -miphoneos-version-min=16.0 -isysroot "$SDK" \
 *         -install_name /private/bootstrap/lib/libprefs27.dylib \
 *         -Wl,-undefined,dynamic_lookup \
 *         -framework Foundation -framework CoreFoundation \
 *         -I . vayu_libprefs27.f42.m -o libprefs27.dylib
 *   codesign -f -s - libprefs27.dylib
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_mg27_prologue.h"
#include "vayu_f42_05_logic.h"

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <net/if_dl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <unistd.h>

#if defined(__has_feature) && __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define VP42_STRIP_FN(p) ptrauth_strip((const void *)(p), ptrauth_key_function_pointer)
#else
#define VP42_STRIP_FN(p) ((const void *)(p))
#endif

/* arm64 / arm64e AAPCS64 HFA structs matching CGPoint / CGRect with zero UIKit header dep */
typedef struct {
    double x;
    double y;
} VP42Point;

typedef struct {
    double x;
    double y;
    double w;
    double h;
} VP42Rect;

/* ARC-safe init family signatures for dynamic UIKit allocations (zero retain/release imbalance) */
@protocol VayuUIKitInit
- (instancetype)initWithStyle:(NSInteger)style reuseIdentifier:(NSString *)reuseIdentifier;
- (instancetype)initWithStyle:(NSInteger)style;
- (instancetype)initWithFrame:(VP42Rect)frame style:(NSInteger)style;
@end

extern CFTypeRef MGCopyAnswer(CFStringRef key) __attribute__((weak_import));
extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unused, int *error)
    __attribute__((weak_import));

static char cached_bootargs[VF42_BOOTARGS_MAX];
static int g_on;
static int g_about_fix;
static int g_native_push;
static int g_mg_patch;
static int g_cell27;
static int g_general_loaded;
static int g_mg_patched;

static int g_log_fd = -1;
static int g_console_fd = -2;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vp42_vc_ring g_vc_ring;
static struct vp42_tap_state g_tap_state;
static struct vp42_touch_tracker g_touch_tracker;

static char kVayuAboutDSAssocKey;

/* Original IMPs (installed lock-free on main queue) */
static IMP orig_nav_push;
static IMP orig_nav_set;
static IMP orig_nav_show;
static IMP orig_vc_show;
static IMP orig_app_openurl;
static IMP orig_ps_didselect;
static IMP orig_ps_select_spec;
static IMP orig_ps_show_ctrl;
static IMP orig_cv_select;
static IMP orig_cv_user_select;
static IMP orig_cv_set_delegate;
static IMP orig_tv_select;
static IMP orig_tv_user_select;
static IMP orig_win_send_event;
static IMP orig_sim_ctx;
static IMP orig_mei_len;
static IMP orig_postpone_fetch;
static IMP orig_seid_setup;
static IMP orig_about_load;
static IMP orig_about_values;
static IMP orig_about_vdl;
static int g_about_load_void;

/* Concrete UICollectionViewDelegate classes already swizzled (main-thread only) */
#define VP42_MAX_DELEGATE_HOOKS 16
static struct {
    Class cls;
    IMP   orig_did_select;
} g_delegate_hooks[VP42_MAX_DELEGATE_HOOKS];
static size_t g_delegate_hook_count;

static _Thread_local int tl_in_nav_hook;
static _Thread_local int tl_in_ps_hook;
static _Thread_local int tl_in_sel_hook;

static uint64_t
vp42_now_ms(void)
{
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) {
        (void)mach_timebase_info(&tb);
        if (tb.denom == 0) { tb.numer = 1; tb.denom = 1; }
    }
    uint64_t t = mach_absolute_time();
    return (t / 1000000ULL) * (uint64_t)tb.numer / (uint64_t)tb.denom;
}

static void
vp42_log_open(void)
{
    static const char *const paths[] = {
        "/private/var/mobile/Library/Preferences/vayu-prefs27.log",
        "/private/var/tmp/vayu-prefs27.log",
        "/tmp/vayu-prefs27.log",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]) && g_log_fd < 0; i++) {
        g_log_fd = open(paths[i], O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    }
}

static void
vp42_log_raw(const char *msg)
{
    char line[VF42_LINE_MAX];
    int n = snprintf(line, sizeof(line), "%s: %s\n", VF42_PREFS_PREFIX, msg ? msg : "");
    if (n <= 0) return;
    if ((size_t)n >= sizeof(line)) {
        line[sizeof(line) - 2] = '\n';
        line[sizeof(line) - 1] = '\0';
        n = (int)sizeof(line) - 1;
    }
    pthread_mutex_lock(&g_log_lock);
    if (g_log_fd < 0) vp42_log_open();
    if (g_log_fd >= 0) (void)!write(g_log_fd, line, (size_t)n);
    if (g_console_fd == -2) g_console_fd = open("/dev/console", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (g_console_fd >= 0) (void)!write(g_console_fd, line, (size_t)n);
    (void)!write(STDERR_FILENO, line, (size_t)n);
    pthread_mutex_unlock(&g_log_lock);
}

static void
vp42_log(const char *event, const char *detail)
{
    char buf[VF42_LINE_MAX - 32];
    if (detail != NULL && detail[0] != '\0') {
        snprintf(buf, sizeof(buf), "%s: %s", event ? event : "?", detail);
    } else {
        snprintf(buf, sizeof(buf), "%s", event ? event : "?");
    }
    vp42_log_raw(buf);
}

static id
vp42_get(id obj, SEL sel)
{
    if (obj == nil || ![obj respondsToSelector:sel]) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(obj, sel);
}

static const char *
vp42_str_utf8(id s)
{
    if (s == nil) return NULL;
    if ([s isKindOfClass:[NSString class]]) {
        return [(NSString *)s UTF8String];
    }
    if ([s isKindOfClass:[NSAttributedString class]]) {
        NSString *plain = [(NSAttributedString *)s string];
        return plain ? [plain UTF8String] : NULL;
    }
    return NULL;
}

static const char *
vp42_utf8(id obj, SEL sel)
{
    return vp42_str_utf8(vp42_get(obj, sel));
}

static bool
vp42_cfstr_utf8(CFStringRef s, char *out, size_t size)
{
    return s != NULL && size > 0 && CFGetTypeID(s) == CFStringGetTypeID() &&
        CFStringGetCString(s, out, (CFIndex)size, kCFStringEncodingUTF8);
}

static VP42Rect
vp42_view_bounds(id view)
{
    VP42Rect zero = { 0.0, 0.0, 0.0, 0.0 };
    if (view == nil || ![view respondsToSelector:sel_registerName("bounds")]) return zero;
    return ((VP42Rect (*)(id, SEL))objc_msgSend)(view, sel_registerName("bounds"));
}

static VP42Point
vp42_touch_location(id touch, id inView)
{
    VP42Point zero = { 0.0, 0.0 };
    if (touch == nil || ![touch respondsToSelector:sel_registerName("locationInView:")]) return zero;
    return ((VP42Point (*)(id, SEL, id))objc_msgSend)(touch, sel_registerName("locationInView:"), inView);
}

/* =========================================================================
 * arm64e PAC-safe MGGetBoolAnswer prologue patch (OFF by default: mg_patch=0)
 * ========================================================================= */

static bool
our_MGGetBoolAnswer(CFStringRef key)
{
    char name[VF42_KEY_MAX];
    bool answer = false;
    const char *why = NULL;

    if (vp42_cfstr_utf8(key, name, sizeof(name)) &&
        vp42_mg_resolve(cached_bootargs, name, g_cell27, &answer, &why)) {
        return answer;
    }
    if (MGCopyAnswerWithError != NULL) {
        CFTypeRef val = MGCopyAnswerWithError(key, NULL, NULL);
        bool yes = (val != NULL && val == kCFBooleanTrue);
        if (val != NULL) CFRelease(val);
        return yes;
    }
    return false;
}

static void
vp42_install_mg_patch(void)
{
    if (g_mg_patched || MGCopyAnswerWithError == NULL) return;
    void *sym = dlsym(RTLD_DEFAULT, "MGGetBoolAnswer");
    if (sym == NULL) return;

    uintptr_t where = (uintptr_t)VP42_STRIP_FN(sym);
    uintptr_t own_page = (uintptr_t)VP42_STRIP_FN(&vp42_install_mg_patch) & ~(uintptr_t)(vm_page_size - 1);
    if ((where & ~(uintptr_t)(vm_page_size - 1)) == own_page) {
        vp42_log("mg27", "GUARD: target shares own __TEXT page; refusing");
        return;
    }
    struct vmg_prologue pro;
    const char *why = NULL;
    if (!vmg_decode((const uint32_t *)where, &pro, &why)) {
        vp42_log("mg27", why ? why : "decode refused");
        return;
    }
    uint32_t words[VMG_PATCH_WORDS];
    vmg_encode_branch((uint64_t)(uintptr_t)VP42_STRIP_FN(our_MGGetBoolAnswer), words);

    vm_address_t page = (vm_address_t)(where & ~(uintptr_t)(vm_page_size - 1));
    vm_size_t len = (vm_size_t)(((where + VMG_PATCH_BYTES + (uintptr_t)vm_page_size - 1) &
        ~(uintptr_t)(vm_page_size - 1)) - page);
    kern_return_t kr = vm_protect(mach_task_self(), page, len, 0,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (kr != KERN_SUCCESS) {
        vp42_log("mg27", "vm_protect RW|COPY failed");
        return;
    }
    memcpy((void *)where, words, VMG_PATCH_BYTES);
    kr = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
    if (kr != KERN_SUCCESS) {
        memcpy((void *)where, pro.saved, VMG_PATCH_BYTES);
        (void)vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
        sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
        vp42_log("mg27", "vm_protect RX failed; restored");
        return;
    }
    sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
    g_mg_patched = 1;
    vp42_log("mg27", "MGGetBoolAnswer patched cleanly (PAC-safe)");
}

/* =========================================================================
 * Live Darwin/iOS device facts collector + 3-section VayuAboutViewController
 * ========================================================================= */

@interface VayuAboutDataSourceF42 : NSObject
@property (nonatomic, strong) NSArray<NSArray<NSDictionary<NSString *, NSString *> *> *> *sections;
@end

@implementation VayuAboutDataSourceF42
- (NSInteger)numberOfSectionsInTableView:(id)tv
{
    (void)tv;
    return (NSInteger)self.sections.count;
}
- (NSInteger)tableView:(id)tv numberOfRowsInSection:(NSInteger)sec
{
    (void)tv;
    if (sec < 0 || (NSUInteger)sec >= self.sections.count) return 0;
    return (NSInteger)self.sections[(NSUInteger)sec].count;
}
- (id)tableView:(id)tv cellForRowAtIndexPath:(NSIndexPath *)ip
{
    Class cellCls = objc_lookUpClass("UITableViewCell");
    if (cellCls == Nil) return nil;

    id cell = nil;
    if (tv != nil && [tv respondsToSelector:sel_registerName("dequeueReusableCellWithIdentifier:")]) {
        cell = ((id (*)(id, SEL, id))objc_msgSend)(tv,
            sel_registerName("dequeueReusableCellWithIdentifier:"), @"VayuAboutCell42");
    }
    if (cell == nil) {
        /* UITableViewCellStyleValue1 = 1 (ARC-safe init family call via protocol) */
        cell = [(id<VayuUIKitInit>)[cellCls alloc] initWithStyle:(NSInteger)1
                                                 reuseIdentifier:@"VayuAboutCell42"];
    }
    if (cell == nil) return nil;

    NSInteger sec = ((NSInteger (*)(id, SEL))objc_msgSend)(ip, sel_registerName("section"));
    NSInteger rowIdx = ((NSInteger (*)(id, SEL))objc_msgSend)(ip, sel_registerName("row"));
    if (sec >= 0 && (NSUInteger)sec < self.sections.count) {
        NSArray *arr = self.sections[(NSUInteger)sec];
        if (rowIdx >= 0 && (NSUInteger)rowIdx < arr.count) {
            NSDictionary *row = arr[(NSUInteger)rowIdx];
            id tl = vp42_get(cell, sel_registerName("textLabel"));
            id dl = vp42_get(cell, sel_registerName("detailTextLabel"));
            if (tl != nil) {
                ((void (*)(id, SEL, id))objc_msgSend)(tl, sel_registerName("setText:"), row[@"k"]);
            }
            if (dl != nil) {
                ((void (*)(id, SEL, id))objc_msgSend)(dl, sel_registerName("setText:"), row[@"v"]);
                if ([dl respondsToSelector:sel_registerName("setAdjustsFontSizeToFitWidth:")]) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(dl, sel_registerName("setAdjustsFontSizeToFitWidth:"), YES);
                }
                if ([dl respondsToSelector:sel_registerName("setMinimumScaleFactor:")]) {
                    ((void (*)(id, SEL, double))objc_msgSend)(dl, sel_registerName("setMinimumScaleFactor:"), 0.75);
                }
            }
        }
    }
    /* UITableViewCellSelectionStyleNone = 0 */
    ((void (*)(id, SEL, NSInteger))objc_msgSend)(cell, sel_registerName("setSelectionStyle:"), (NSInteger)0);
    return cell;
}
@end

static Class
vp42_vayu_about_vc_class(void)
{
    Class cls = objc_lookUpClass("VayuAboutViewController");
    if (cls != Nil) return cls;
    Class superCls = objc_lookUpClass("UITableViewController");
    if (superCls == Nil) return Nil;
    cls = objc_allocateClassPair(superCls, "VayuAboutViewController", 0);
    if (cls == Nil) return superCls;
    objc_registerClassPair(cls);
    return cls;
}

static NSString *
vp42_sysctl_str(const char *name)
{
    char buf[256] = "";
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) == 0 && buf[0] != '\0') {
        return [NSString stringWithUTF8String:buf];
    }
    return nil;
}

static NSString *
vp42_mg_str(CFStringRef key)
{
    if (MGCopyAnswer == NULL) return nil;
    @try {
        CFTypeRef v = MGCopyAnswer(key);
        if (v == NULL) return nil;
        NSString *out = nil;
        if (CFGetTypeID(v) == CFStringGetTypeID()) {
            out = [(__bridge NSString *)v copy];
        }
        CFRelease(v);
        return out;
    } @catch (NSException *ex) {
        (void)ex;
        return nil;
    }
}

static NSString *
vp42_wifi_mac(void)
{
    struct ifaddrs *ifap = NULL;
    NSString *res = nil;
    if (getifaddrs(&ifap) != 0 || ifap == NULL) return nil;
    for (struct ifaddrs *p = ifap; p != NULL; p = p->ifa_next) {
        if (p->ifa_name && strcmp(p->ifa_name, "en0") == 0 &&
            p->ifa_addr && p->ifa_addr->sa_family == AF_LINK) {
            const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)p->ifa_addr;
            if (sdl->sdl_alen == 6) {
                const uint8_t *m = (const uint8_t *)LLADDR(sdl);
                res = [NSString stringWithFormat:@"%02x:%02x:%02x:%02x:%02x:%02x",
                    m[0], m[1], m[2], m[3], m[4], m[5]];
                break;
            }
        }
    }
    freeifaddrs(ifap);
    return res;
}

static NSString *
vp42_bt_status_str(BOOL is_ru)
{
    NSString *addr = vp42_mg_str(CFSTR("BluetoothAddress"));
    int uart_ready = (access("/dev/cu.bluetooth", F_OK) == 0 || access("/dev/vayu-bt", F_OK) == 0) ? 1 : 0;
    int daemon_ready = (access("/private/var/run/bluetooth", F_OK) == 0 ||
                        access("/var/run/bluetooth", F_OK) == 0) ? 1 : 0;
    char buf[128];
    if (vp42_format_bt_status(addr ? [addr UTF8String] : NULL, uart_ready, daemon_ready,
        is_ru ? 1 : 0, buf, sizeof(buf)) > 0) {
        return [NSString stringWithUTF8String:buf];
    }
    return is_ru ? @VP42_UNAVAILABLE_RU : @VP42_UNAVAILABLE_EN;
}

static NSArray<NSArray<NSDictionary<NSString *, NSString *> *> *> *
vp42_collect_about_sections(BOOL is_ru)
{
    NSMutableArray *sec0 = [NSMutableArray array]; /* Section 0: Device Identity */
    NSMutableArray *sec1 = [NSMutableArray array]; /* Section 1: Storage & Hardware */
    NSMutableArray *sec2 = [NSMutableArray array]; /* Section 2: Network & Baseband */

    void (^addTo)(NSMutableArray *, NSString *, NSString *) = ^(NSMutableArray *arr, NSString *k, NSString *v) {
        if (k != nil && v != nil && v.length > 0) {
            [arr addObject:@{ @"k": k, @"v": v }];
        }
    };

    /* ---- Section 0: Name, iOS Version, Model Name, Model Number, Serial/UDID ---- */
    NSString *uiName = nil;
    Class uiDevCls = objc_lookUpClass("UIDevice");
    if (uiDevCls != Nil) {
        id dev = vp42_get((id)uiDevCls, sel_registerName("currentDevice"));
        uiName = vp42_get(dev, sel_registerName("name"));
    }
    NSString *hostName = vp42_sysctl_str("kern.hostname");
    const char *devNameC = vp42_device_name_fallback(
        uiName ? [uiName UTF8String] : NULL,
        hostName ? [hostName UTF8String] : NULL);
    addTo(sec0, is_ru ? @"Имя" : @"Name", [NSString stringWithUTF8String:devNameC]);

    NSDictionary *sv = [NSDictionary dictionaryWithContentsOfFile:
        @"/System/Library/CoreServices/SystemVersion.plist"];
    NSString *prodVer = [sv[@"ProductVersion"] isKindOfClass:[NSString class]] ? sv[@"ProductVersion"] : nil;
    NSString *buildVer = [sv[@"ProductBuildVersion"] isKindOfClass:[NSString class]] ? sv[@"ProductBuildVersion"] : nil;
    char verBuf[96];
    if (vp42_format_ios_version(
        prodVer ? [prodVer UTF8String] : NULL,
        buildVer ? [buildVer UTF8String] : NULL,
        verBuf, sizeof(verBuf)) > 0) {
        addTo(sec0, is_ru ? @"Версия iOS" : @"iOS Version", [NSString stringWithUTF8String:verBuf]);
    }

    NSString *mgMkt = vp42_mg_str(CFSTR("MarketingName"));
    const char *modelNameC = vp42_model_name_fallback(mgMkt ? [mgMkt UTF8String] : NULL);
    addTo(sec0, is_ru ? @"Название модели" : @"Model Name", [NSString stringWithUTF8String:modelNameC]);

    NSString *mgModelNum = vp42_mg_str(CFSTR("ModelNumber"));
    NSString *hwMachine = vp42_sysctl_str("hw.machine");
    NSString *hwModel = vp42_sysctl_str("hw.model");
    const char *modelNumC = vp42_model_number_fallback(
        mgModelNum ? [mgModelNum UTF8String] : NULL,
        hwMachine ? [hwMachine UTF8String] : NULL,
        hwModel ? [hwModel UTF8String] : NULL);
    addTo(sec0, is_ru ? @"Номер модели" : @"Model Number", [NSString stringWithUTF8String:modelNumC]);

    @try {
        NSString *mgSer = vp42_mg_str(CFSTR("SerialNumber"));
        NSString *sysSer = vp42_sysctl_str("hw.serialno");
        NSString *mgUdid = vp42_mg_str(CFSTR("UniqueDeviceID"));
        const char *serC = vp42_serial_fallback(
            mgSer ? [mgSer UTF8String] : NULL,
            sysSer ? [sysSer UTF8String] : NULL,
            mgUdid ? [mgUdid UTF8String] : NULL);
        addTo(sec0, is_ru ? @"Серийный номер" : @"Serial Number", [NSString stringWithUTF8String:serC]);
    } @catch (NSException *ex) {
        (void)ex;
        addTo(sec0, is_ru ? @"Серийный номер" : @"Serial Number", @VP42_DEFAULT_SERIAL);
    }

    /* ---- Section 1: Real statfs() Capacity & Available, Memory, Kernel, Platform ---- */
    struct statfs sfs;
    int sfs_ok = (statfs("/private/var", &sfs) == 0 || statfs("/", &sfs) == 0) ? 1 : 0;
    uint64_t totalBytes = sfs_ok ? ((uint64_t)sfs.f_blocks * (uint64_t)sfs.f_bsize) : 0ULL;
    uint64_t availBytes = sfs_ok ? ((uint64_t)sfs.f_bavail * (uint64_t)sfs.f_bsize) : 0ULL;
    char capBuf[48];
    char availBuf[48];
    vp42_format_statfs_bytes(sfs_ok && totalBytes > 0ULL, totalBytes, is_ru ? 1 : 0, capBuf, sizeof(capBuf));
    vp42_format_statfs_bytes(sfs_ok, availBytes, is_ru ? 1 : 0, availBuf, sizeof(availBuf));
    addTo(sec1, is_ru ? @"Емкость" : @"Capacity", [NSString stringWithUTF8String:capBuf]);
    addTo(sec1, is_ru ? @"Доступно" : @"Available", [NSString stringWithUTF8String:availBuf]);

    uint64_t memsize = 0;
    size_t mlen = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &mlen, NULL, 0) == 0 && memsize > 0) {
        char ramBuf[32];
        if (vp42_format_gib(memsize, ramBuf, sizeof(ramBuf)) > 0) {
            addTo(sec1, is_ru ? @"Память" : @"Memory", [NSString stringWithUTF8String:ramBuf]);
        }
    }

    struct utsname uts;
    const char *rel = (uname(&uts) == 0 && uts.release[0] != '\0') ? uts.release : NULL;
    NSString *osrel = rel ? [NSString stringWithUTF8String:rel] : vp42_sysctl_str("kern.osrelease");
    NSString *osver = vp42_sysctl_str("kern.osversion");
    NSString *kver = vp42_sysctl_str("kern.version");
    char kbuf[160];
    if (vp42_format_kernel(osrel ? [osrel UTF8String] : NULL,
        osver ? [osver UTF8String] : NULL,
        kver ? [kver UTF8String] : NULL,
        kbuf, sizeof(kbuf)) > 0) {
        addTo(sec1, is_ru ? @"Ядро" : @"Kernel", [NSString stringWithUTF8String:kbuf]);
    }
    addTo(sec1, is_ru ? @"Платформа" : @"SoC", @VP42_DEFAULT_SOC);

    /* ---- Section 2: Wi-Fi Address, Bluetooth, Modem Firmware ---- */
    NSString *en0Mac = vp42_wifi_mac();
    NSString *mgWifi = vp42_mg_str(CFSTR("WifiAddress"));
    const char *wifiC = vp42_wifi_addr_fallback(
        en0Mac ? [en0Mac UTF8String] : NULL,
        mgWifi ? [mgWifi UTF8String] : NULL,
        is_ru ? 1 : 0);
    addTo(sec2, is_ru ? @"Адрес Wi-Fi" : @"Wi-Fi Address", [NSString stringWithUTF8String:wifiC]);

    addTo(sec2, @"Bluetooth", vp42_bt_status_str(is_ru));

    NSString *mgBb = vp42_mg_str(CFSTR("BasebandVersion"));
    int qmiPresent = (access("/dev/vayu-qmi", F_OK) == 0 || access("/dev/vayu-voice", F_OK) == 0) ? 1 : 0;
    const char *modemC = vp42_modem_fw_fallback(
        mgBb ? [mgBb UTF8String] : NULL,
        NULL,
        qmiPresent,
        is_ru ? 1 : 0);
    addTo(sec2, is_ru ? @"Прошивка модема" : @"Modem Firmware", [NSString stringWithUTF8String:modemC]);

    return @[ sec0, sec1, sec2 ];
}

static BOOL
vp42_populate_inset_table(id vc, BOOL is_ru)
{
    Class tvCls = objc_lookUpClass("UITableView");
    if (vc == nil || tvCls == Nil) return NO;
    id view = vp42_get(vc, sel_registerName("view"));
    if (view == nil) return NO;

    NSArray *sections = vp42_collect_about_sections(is_ru);
    VayuAboutDataSourceF42 *ds = [[VayuAboutDataSourceF42 alloc] init];
    ds.sections = sections;
    objc_setAssociatedObject(vc, &kVayuAboutDSAssocKey, ds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

    VP42Rect bounds = vp42_view_bounds(view);
    /* UITableViewStyleInsetGrouped = 2 (ARC-safe init family call) */
    id tv = [(id<VayuUIKitInit>)[tvCls alloc] initWithFrame:bounds style:(NSInteger)2];
    if (tv == nil) return NO;
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(tv, sel_registerName("setAutoresizingMask:"), (NSUInteger)18);
    ((void (*)(id, SEL, id))objc_msgSend)(tv, sel_registerName("setDataSource:"), ds);

    ((void (*)(id, SEL, id))objc_msgSend)(view, sel_registerName("addSubview:"), tv);
    ((void (*)(id, SEL))objc_msgSend)(tv, sel_registerName("reloadData"));

    NSString *title = is_ru ? @"Об этом устройстве" : @"About";
    ((void (*)(id, SEL, id))objc_msgSend)(vc, sel_registerName("setTitle:"), title);
    id navItem = vp42_get(vc, sel_registerName("navigationItem"));
    if (navItem != nil) {
        ((void (*)(id, SEL, id))objc_msgSend)(navItem, sel_registerName("setTitle:"), title);
    }
    vp42_log_raw("About visible sections=3");
    return YES;
}

static id
vp42_make_vayu_about_vc(BOOL is_ru)
{
    Class vcCls = vp42_vayu_about_vc_class();
    if (vcCls == Nil) return nil;

    NSArray *sections = vp42_collect_about_sections(is_ru);
    /* UITableViewStyleInsetGrouped = 2 (ARC-safe init family call) */
    id vc = [(id<VayuUIKitInit>)[vcCls alloc] initWithStyle:(NSInteger)2];
    if (vc == nil) return nil;

    VayuAboutDataSourceF42 *ds = [[VayuAboutDataSourceF42 alloc] init];
    ds.sections = sections;
    objc_setAssociatedObject(vc, &kVayuAboutDSAssocKey, ds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

    NSString *title = is_ru ? @"Об этом устройстве" : @"About";
    ((void (*)(id, SEL, id))objc_msgSend)(vc, sel_registerName("setTitle:"), title);
    id navItem = vp42_get(vc, sel_registerName("navigationItem"));
    if (navItem != nil) {
        ((void (*)(id, SEL, id))objc_msgSend)(navItem, sel_registerName("setTitle:"), title);
    }
    id tv = vp42_get(vc, sel_registerName("tableView"));
    if (tv != nil) {
        ((void (*)(id, SEL, id))objc_msgSend)(tv, sel_registerName("setDataSource:"), ds);
        ((void (*)(id, SEL))objc_msgSend)(tv, sel_registerName("reloadData"));
    }
    vp42_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)vc, VP42_STAGE_POPULATED);
    vp42_log_raw("About visible sections=3");
    return vc;
}

/* =========================================================================
 * Guarded CoreTelephony + SEID + PSGAboutDataSource swizzles (lock-free)
 * ========================================================================= */

static id
swizzled_subscriptionContexts(id self, SEL _cmd)
{
    typedef id (*Fn)(id, SEL);
    id res = ((Fn)orig_sim_ctx)(self, _cmd);
    if (g_about_fix && !g_cell27 && res != nil && [res respondsToSelector:@selector(count)] &&
        [(NSArray *)res count] == 0) {
        return nil;
    }
    return res;
}

static NSUInteger
swizzled_mobileEquipmentInfoLength(id self, SEL _cmd)
{
    typedef NSUInteger (*Fn)(id, SEL);
    NSUInteger len = ((Fn)orig_mei_len)(self, _cmd);
    if (g_about_fix && !g_cell27 && len <= 1) {
        return 2;
    }
    return len;
}

static void
swizzled_fetchActivationPolicyState(id self, SEL _cmd)
{
    typedef void (*Fn)(id, SEL);
    if (g_about_fix && !g_cell27) {
        return; /* avoids CoreTelephony postponement XPC stall on Wi-Fi-only / no-SIM boot */
    }
    @try {
        ((Fn)orig_postpone_fetch)(self, _cmd);
    } @catch (NSException *ex) {
        vp42_log("CTPostponement.ex", [[ex reason] UTF8String]);
    }
}

static void
swizzled_setupSEIDSpecifier(id self, SEL _cmd)
{
    typedef void (*Fn)(id, SEL);
    if (g_about_fix && !g_cell27) {
        return; /* avoids SEID / SecureElement XPC hang when no Apple SE is present */
    }
    @try {
        ((Fn)orig_seid_setup)(self, _cmd);
    } @catch (NSException *ex) {
        vp42_log("PSGSEID.ex", [[ex reason] UTF8String]);
    }
}

static void
swizzled_about_loadSpecifiers_void(id self, SEL _cmd)
{
    typedef void (*Fn)(id, SEL);
    @try {
        ((Fn)orig_about_load)(self, _cmd);
    } @catch (NSException *ex) {
        vp42_log("PSGAboutDataSource.loadSpecifiers(v).ex", [[ex reason] UTF8String]);
    }
}

static id
swizzled_about_loadSpecifiers_id(id self, SEL _cmd)
{
    typedef id (*Fn)(id, SEL);
    @try {
        return ((Fn)orig_about_load)(self, _cmd);
    } @catch (NSException *ex) {
        vp42_log("PSGAboutDataSource.loadSpecifiers(id).ex", [[ex reason] UTF8String]);
        return nil;
    }
}

static void
swizzled_about_loadValues(id self, SEL _cmd)
{
    typedef void (*Fn)(id, SEL);
    @try {
        ((Fn)orig_about_values)(self, _cmd);
    } @catch (NSException *ex) {
        vp42_log("PSGAboutDataSource._loadValues.ex", [[ex reason] UTF8String]);
    }
}

static void
swizzled_about_viewDidLoad(id self, SEL _cmd)
{
    typedef void (*Fn)(id, SEL);
    @try {
        ((Fn)orig_about_vdl)(self, _cmd);
    } @catch (NSException *ex) {
        vp42_log("PSGAboutController.viewDidLoad.ex", [[ex reason] UTF8String]);
    }
}

static void
vp42_install_dynamic_about_hooks_on_main(void)
{
    if (!g_about_fix) return;
    if (orig_sim_ctx == NULL) {
        Class c = objc_lookUpClass("PSSimStatusCache");
        Method m = c ? class_getInstanceMethod(c, sel_registerName("subscriptionContexts")) : NULL;
        if (m != NULL) orig_sim_ctx = method_setImplementation(m, (IMP)swizzled_subscriptionContexts);
    }
    if (orig_mei_len == NULL) {
        Class c = objc_lookUpClass("PSUICoreTelephonySubscriberCache");
        Method m = c ? class_getInstanceMethod(c, sel_registerName("mobileEquipmentInfoLength")) : NULL;
        if (m != NULL) orig_mei_len = method_setImplementation(m, (IMP)swizzled_mobileEquipmentInfoLength);
    }
    if (orig_postpone_fetch == NULL) {
        Class c = objc_lookUpClass("PSUICoreTelephonyPostponementCache");
        Method m = c ? class_getInstanceMethod(c, sel_registerName("fetchActivationPolicyState")) : NULL;
        if (m != NULL) orig_postpone_fetch = method_setImplementation(m, (IMP)swizzled_fetchActivationPolicyState);
    }
    if (orig_seid_setup == NULL) {
        Class c = objc_lookUpClass("PSGSEIDDetailsController");
        Method m = c ? class_getInstanceMethod(c, sel_registerName("_setupSEIDSpecifier")) : NULL;
        if (m != NULL) orig_seid_setup = method_setImplementation(m, (IMP)swizzled_setupSEIDSpecifier);
    }
    if (orig_about_load == NULL) {
        Class c = objc_lookUpClass("PSGAboutDataSource");
        Method m = c ? class_getInstanceMethod(c, sel_registerName("loadSpecifiers")) : NULL;
        if (m != NULL) {
            const char *enc = method_getTypeEncoding(m);
            g_about_load_void = (enc != NULL && enc[0] == 'v');
            orig_about_load = method_setImplementation(m, g_about_load_void
                ? (IMP)swizzled_about_loadSpecifiers_void
                : (IMP)swizzled_about_loadSpecifiers_id);
        }
    }
    if (orig_about_values == NULL) {
        Class c = objc_lookUpClass("PSGAboutDataSource");
        Method m = c ? class_getInstanceMethod(c, sel_registerName("_loadValues")) : NULL;
        if (m != NULL) orig_about_values = method_setImplementation(m, (IMP)swizzled_about_loadValues);
    }
    if (orig_about_vdl == NULL) {
        Class c = objc_lookUpClass("PSGAboutController");
        Method m = c ? class_getInstanceMethod(c, sel_registerName("viewDidLoad")) : NULL;
        if (m != NULL) orig_about_vdl = method_setImplementation(m, (IMP)swizzled_about_viewDidLoad);
    }
}

/* =========================================================================
 * Edge Case 1: Multi-string cell subtree scanner (NEVER stops on "Info"!)
 * ========================================================================= */

static void
vp42_walk_view_counts(id view, unsigned depth, unsigned *table_rows, unsigned *non_empty_labels, unsigned *nodes)
{
    if (view == nil || depth > 12 || *nodes >= 512) return;
    (*nodes)++;
    const char *cls = object_getClassName(view);
    if (cls != NULL && strstr(cls, "UITableView") != NULL &&
        [view respondsToSelector:sel_registerName("numberOfSections")] &&
        [view respondsToSelector:sel_registerName("numberOfRowsInSection:")]) {
        NSInteger secs = ((NSInteger (*)(id, SEL))objc_msgSend)(view, sel_registerName("numberOfSections"));
        for (NSInteger s = 0; s < secs && s < 32; s++) {
            NSInteger r = ((NSInteger (*)(id, SEL, NSInteger))objc_msgSend)(
                view, sel_registerName("numberOfRowsInSection:"), s);
            if (r > 0) *table_rows += (unsigned)r;
        }
    } else if (cls != NULL && strstr(cls, "CollectionView") != NULL &&
        [view respondsToSelector:sel_registerName("numberOfSections")] &&
        [view respondsToSelector:sel_registerName("numberOfItemsInSection:")]) {
        NSInteger secs = ((NSInteger (*)(id, SEL))objc_msgSend)(view, sel_registerName("numberOfSections"));
        for (NSInteger s = 0; s < secs && s < 32; s++) {
            NSInteger r = ((NSInteger (*)(id, SEL, NSInteger))objc_msgSend)(
                view, sel_registerName("numberOfItemsInSection:"), s);
            if (r > 0) *table_rows += (unsigned)r;
        }
    } else if (cls != NULL && strstr(cls, "Label") != NULL) {
        const char *t = vp42_utf8(view, sel_registerName("text"));
        if (t != NULL && t[0] != '\0') (*non_empty_labels)++;
    }
    NSArray *subs = (NSArray *)vp42_get(view, sel_registerName("subviews"));
    if ([subs isKindOfClass:[NSArray class]]) {
        for (id sub in subs) {
            vp42_walk_view_counts(sub, depth + 1, table_rows, non_empty_labels, nodes);
        }
    }
}

static void
vp42_scan_view_recursive(id view, unsigned depth, unsigned *nodes, struct vp42_text_scan *scan)
{
    if (view == nil || scan == NULL || scan->matched_about) return;
    if (depth > VP42_CELL_WALK_DEPTH || *nodes >= VP42_CELL_WALK_NODES) return;
    (*nodes)++;

    /* 1. Direct text / attributedText / currentTitle (UILabel, UITextView, UIButton, etc.) */
    if (vp42_text_scan_feed(scan, vp42_utf8(view, sel_registerName("text")))) return;
    if (vp42_text_scan_feed(scan, vp42_utf8(view, sel_registerName("attributedText")))) return;
    if (vp42_text_scan_feed(scan, vp42_utf8(view, sel_registerName("currentTitle")))) return;

    /* 2. Classic cell textLabel / detailTextLabel */
    id tl = vp42_get(view, sel_registerName("textLabel"));
    if (tl != nil) {
        if (vp42_text_scan_feed(scan, vp42_utf8(tl, sel_registerName("text")))) return;
        if (vp42_text_scan_feed(scan, vp42_utf8(tl, sel_registerName("attributedText")))) return;
    }

    /* 3. iOS 14-27 UIListContentConfiguration (text + attributedText + secondaryText) */
    id cfg = vp42_get(view, sel_registerName("contentConfiguration"));
    if (cfg != nil) {
        if (vp42_text_scan_feed(scan, vp42_utf8(cfg, sel_registerName("text")))) return;
        if (vp42_text_scan_feed(scan, vp42_utf8(cfg, sel_registerName("attributedText")))) return;
        if (vp42_text_scan_feed(scan, vp42_utf8(cfg, sel_registerName("secondaryText")))) return;
        if (vp42_text_scan_feed(scan, vp42_utf8(cfg, sel_registerName("secondaryAttributedText")))) return;
    }

    /* 4. Accessibility metadata (label, value, identifier) — NEVER short-circuit on non-match! */
    if (vp42_text_scan_feed(scan, vp42_utf8(view, sel_registerName("accessibilityLabel")))) return;
    if (vp42_text_scan_feed(scan, vp42_utf8(view, sel_registerName("accessibilityValue")))) return;
    if (vp42_text_scan_feed(scan, vp42_utf8(view, sel_registerName("accessibilityIdentifier")))) return;

    /* 5. SwiftUI accessibilityElements (CGDrawingView / _UIHostingView) */
    NSArray *elems = (NSArray *)vp42_get(view, sel_registerName("accessibilityElements"));
    if ([elems isKindOfClass:[NSArray class]]) {
        NSUInteger lim = elems.count < 16 ? elems.count : 16;
        for (NSUInteger i = 0; i < lim && !scan->matched_about; i++) {
            id el = elems[i];
            if (vp42_text_scan_feed(scan, vp42_utf8(el, sel_registerName("accessibilityLabel")))) return;
            if (vp42_text_scan_feed(scan, vp42_utf8(el, sel_registerName("accessibilityValue")))) return;
            if (vp42_text_scan_feed(scan, vp42_utf8(el, sel_registerName("accessibilityIdentifier")))) return;
            if (vp42_text_scan_feed(scan, vp42_utf8(el, sel_registerName("text")))) return;
        }
    }

    /* 6. Recurse across ALL subviews until About matches or node budget exhausts */
    NSArray *subs = (NSArray *)vp42_get(view, sel_registerName("subviews"));
    if ([subs isKindOfClass:[NSArray class]]) {
        for (id sub in subs) {
            vp42_scan_view_recursive(sub, depth + 1, nodes, scan);
            if (scan->matched_about) return;
        }
    }
}

static void
vp42_scan_view_for_about(id view, struct vp42_text_scan *scan)
{
    vp42_text_scan_init(scan);
    if (view == nil) return;
    unsigned nodes = 0;
    vp42_scan_view_recursive(view, 0, &nodes, scan);
}

/* =========================================================================
 * Context helpers (top_is_general / top_is_about) + Owning Nav discovery
 * ========================================================================= */

static int
vp42_vc_self_is_general(id vc)
{
    if (vc == nil) return 0;
    const char *cls = object_getClassName(vc);
    const char *t1 = vp42_utf8(vc, sel_registerName("title"));
    const char *t2 = vp42_utf8(vp42_get(vc, sel_registerName("navigationItem")), sel_registerName("title"));
    if (vp42_title_is_general(t1) || vp42_title_is_general(t2) || vp42_class_is_general_like(cls)) {
        return 1;
    }
    return 0;
}

static int
vp42_vc_is_general(id vc)
{
    if (vp42_vc_self_is_general(vc)) return 1;
    NSArray *children = (NSArray *)vp42_get(vc, sel_registerName("childViewControllers"));
    if ([children isKindOfClass:[NSArray class]]) {
        for (id child in children) {
            if (vp42_vc_self_is_general(child)) return 1;
        }
    }
    return 0;
}

static int
vp42_vc_self_is_about(id vc)
{
    if (vc == nil) return 0;
    const char *cls = object_getClassName(vc);
    const char *t1 = vp42_utf8(vc, sel_registerName("title"));
    const char *t2 = vp42_utf8(vp42_get(vc, sel_registerName("navigationItem")), sel_registerName("title"));
    if (vp42_class_is_about_like(cls) || vp42_title_is_about(t1) || vp42_title_is_about(t2)) {
        return 1;
    }
    return 0;
}

static int
vp42_vc_is_about(id vc)
{
    if (vp42_vc_self_is_about(vc)) return 1;
    NSArray *children = (NSArray *)vp42_get(vc, sel_registerName("childViewControllers"));
    if ([children isKindOfClass:[NSArray class]]) {
        for (id child in children) {
            if (vp42_vc_self_is_about(child)) return 1;
        }
    }
    return 0;
}

static int
vp42_nav_top_is_general(id nav, id top)
{
    if (vp42_vc_is_general(top)) return 1;
    if (nav != nil) {
        id bar = vp42_get(nav, sel_registerName("navigationBar"));
        id topItem = vp42_get(bar, sel_registerName("topItem"));
        if (vp42_title_is_general(vp42_utf8(topItem, sel_registerName("title")))) return 1;
    }
    return 0;
}

static int
vp42_nav_top_is_about(id nav, id top)
{
    if (vp42_vc_is_about(top)) return 1;
    if (nav != nil) {
        id bar = vp42_get(nav, sel_registerName("navigationBar"));
        id topItem = vp42_get(bar, sel_registerName("topItem"));
        if (vp42_title_is_about(vp42_utf8(topItem, sel_registerName("title")))) return 1;
    }
    return 0;
}

static BOOL
vp42_detect_is_ru(id vc, id parent)
{
    const char *t1 = vp42_utf8(vc, sel_registerName("title"));
    const char *pt1 = vp42_utf8(parent, sel_registerName("title"));
    const char *pt2 = vp42_utf8(vp42_get(parent, sel_registerName("navigationItem")), sel_registerName("title"));
    if ((t1 && strstr(t1, "\xD0\x9E") != NULL) ||
        (pt1 && strstr(pt1, "\xD0\x9E") != NULL) ||
        (pt2 && strstr(pt2, "\xD0\x9E") != NULL)) {
        return YES;
    }
    NSString *lang = [[NSLocale preferredLanguages] firstObject];
    return lang != nil && [lang hasPrefix:@"ru"];
}

/* Edge Case 4: Responder chain FIRST, then window search verifying isDescendantOfView: */
static id
vp42_nav_from_responder(id view)
{
    Class vcCls = objc_lookUpClass("UIViewController");
    Class navCls = objc_lookUpClass("UINavigationController");
    if (view == nil || vcCls == Nil || navCls == Nil) return nil;

    id cur = view;
    for (int hop = 0; hop < VP42_RESPONDER_MAX_HOPS && cur != nil; hop++) {
        if ([cur isKindOfClass:navCls]) return cur;
        if ([cur isKindOfClass:vcCls]) {
            id nav = vp42_get(cur, sel_registerName("navigationController"));
            if (nav != nil) return nav;
        }
        cur = vp42_get(cur, sel_registerName("nextResponder"));
    }
    return nil;
}

static void
vp42_collect_navs(id root, NSMutableArray *out, int depth)
{
    if (root == nil || depth > 12) return;
    Class navCls = objc_lookUpClass("UINavigationController");
    if (navCls != Nil && [root isKindOfClass:navCls]) {
        [out addObject:root];
    }
    id presented = vp42_get(root, sel_registerName("presentedViewController"));
    if (presented != nil) vp42_collect_navs(presented, out, depth + 1);
    NSArray *children = (NSArray *)vp42_get(root, sel_registerName("childViewControllers"));
    if ([children isKindOfClass:[NSArray class]]) {
        for (id child in children) vp42_collect_navs(child, out, depth + 1);
    }
}

static int
vp42_view_is_descendant(id view, id ancestor)
{
    if (view == nil || ancestor == nil) return 0;
    if (view == ancestor) return 1;
    if ([view respondsToSelector:sel_registerName("isDescendantOfView:")]) {
        return ((BOOL (*)(id, SEL, id))objc_msgSend)(view, sel_registerName("isDescendantOfView:"), ancestor) ? 1 : 0;
    }
    return 0;
}

static id
vp42_best_nav_from_windows(NSArray *wins, id hintView)
{
    if (![wins isKindOfClass:[NSArray class]]) return nil;
    int has_hint = (hintView != nil) ? 1 : 0;
    id best = nil;
    unsigned bestScore = 0u;

    for (id w in wins) {
        int is_key = [w respondsToSelector:sel_registerName("isKeyWindow")]
            ? (((BOOL (*)(id, SEL))objc_msgSend)(w, sel_registerName("isKeyWindow")) ? 1 : 0) : 0;
        id rvc = vp42_get(w, sel_registerName("rootViewController"));
        NSMutableArray *navs = [NSMutableArray array];
        vp42_collect_navs(rvc, navs, 0);

        for (id nav in navs) {
            id navView = vp42_get(nav, sel_registerName("viewIfLoaded"));
            if (navView == nil) navView = vp42_get(nav, sel_registerName("view"));
            int contains_hint = has_hint ? vp42_view_is_descendant(hintView, navView) : 0;

            id top = vp42_get(nav, sel_registerName("topViewController"));
            NSArray *stack = (NSArray *)vp42_get(nav, sel_registerName("viewControllers"));
            unsigned depth = stack ? (unsigned)stack.count : 0u;
            int top_is_gen = vp42_nav_top_is_general(nav, top);
            int top_is_abt = vp42_nav_top_is_about(nav, top);

            unsigned score = vp42_score_nav_candidate(has_hint, contains_hint,
                top_is_gen, top_is_abt, depth, is_key);
            if (score > bestScore) {
                best = nav;
                bestScore = score;
            }
        }
    }
    return best;
}

static id
vp42_app_active_nav(id hintView)
{
    /* 1. Exact owning UINavigationController via UIResponder chain */
    id fromResp = vp42_nav_from_responder(hintView);
    if (fromResp != nil) return fromResp;

    /* 2. Scene windows fallback (verifying [hintView isDescendantOfView:nav.view]) */
    Class appCls = objc_lookUpClass("UIApplication");
    if (appCls == Nil) return nil;
    id app = vp42_get((id)appCls, sel_registerName("sharedApplication"));
    if (app == nil) return nil;

    id scenes = vp42_get(app, sel_registerName("connectedScenes"));
    if (scenes != nil && [scenes respondsToSelector:@selector(allObjects)]) {
        NSMutableArray *sceneWins = [NSMutableArray array];
        for (id sc in [(NSSet *)scenes allObjects]) {
            NSArray *sw = (NSArray *)vp42_get(sc, sel_registerName("windows"));
            if ([sw isKindOfClass:[NSArray class]]) [sceneWins addObjectsFromArray:sw];
        }
        id nav = vp42_best_nav_from_windows(sceneWins, hintView);
        if (nav != nil) return nav;
    }
    NSArray *wins = (NSArray *)vp42_get(app, sel_registerName("windows"));
    return vp42_best_nav_from_windows(wins, hintView);
}

/* =========================================================================
 * Native PSGAboutController loader + Push / Dual-Recheck (450ms / 900ms)
 * ========================================================================= */

static NSString *
vp42_ps_datasource_key(void)
{
    NSString * __unsafe_unretained *sym =
        (NSString * __unsafe_unretained *)dlsym(RTLD_DEFAULT, "PSDataSourceClassKey");
    if (sym != NULL && *sym != nil) return *sym;
    return @"dataSourceClass";
}

static id
vp42_try_make_native_about_vc(id nav, id parent)
{
    static const char *const bundle_paths[] = {
        "/System/Library/PreferenceBundles/AboutSettings.bundle",
        "/private/var/db/AboutSettings.bundle",
        "/System/Library/PrivateFrameworks/Settings/GeneralSettingsUI.framework",
    };
    Class cls = objc_lookUpClass("PSGAboutController");
    if (cls == Nil) {
        for (size_t i = 0; i < sizeof(bundle_paths) / sizeof(bundle_paths[0]); i++) {
            NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundle_paths[i]]];
            if (b != nil && ([b isLoaded] || [b loadAndReturnError:NULL])) {
                cls = [b principalClass];
                if (cls == Nil) cls = objc_lookUpClass("PSGAboutController");
                if (cls != Nil) break;
            }
        }
    }
    if (cls == Nil) {
        return nil;
    }
    vp42_install_dynamic_about_hooks_on_main();
    id vc = [[cls alloc] init];
    if (vc == nil) return nil;

    @try {
        if ([vc respondsToSelector:sel_registerName("setRootController:")]) {
            ((void (*)(id, SEL, id))objc_msgSend)(vc, sel_registerName("setRootController:"), nav);
        }
        if (parent != nil && parent != vc &&
            [vc respondsToSelector:sel_registerName("setParentController:")]) {
            ((void (*)(id, SEL, id))objc_msgSend)(vc, sel_registerName("setParentController:"), parent);
        }
        Class specCls = objc_lookUpClass("PSSpecifier");
        if (specCls != Nil && [specCls respondsToSelector:
            sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:")]) {
            id spec = ((id (*)(id, SEL, id, id, SEL, SEL, Class, NSInteger, Class))objc_msgSend)(
                (id)specCls,
                sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
                @"About", nil, (SEL)NULL, (SEL)NULL, cls, (NSInteger)0, Nil);
            if (spec != nil && [spec respondsToSelector:sel_registerName("setProperty:forKey:")]) {
                ((void (*)(id, SEL, id, id))objc_msgSend)(spec,
                    sel_registerName("setProperty:forKey:"), @"PSGAboutDataSource",
                    vp42_ps_datasource_key());
                ((void (*)(id, SEL, id, id))objc_msgSend)(spec,
                    sel_registerName("setProperty:forKey:"), @"ABOUT", @"id");
                if ([vc respondsToSelector:sel_registerName("setSpecifier:")]) {
                    ((void (*)(id, SEL, id))objc_msgSend)(vc,
                        sel_registerName("setSpecifier:"), spec);
                }
            }
        }
    } @catch (NSException *ex) {
        vp42_log("about-native.init.ex", [[ex reason] UTF8String]);
        return nil;
    }
    return vc;
}

static void vp42_schedule_recheck(id nav, id watched_vc, int delay_ms);

static void
vp42_push_about_on_nav(id nav, id parent, BOOL is_ru, const char *reason)
{
    if (nav == nil) return;
    id target = vp42_try_make_native_about_vc(nav, parent);
    BOOL is_native = (target != nil);
    if (target == nil) {
        target = vp42_make_vayu_about_vc(is_ru);
    }
    if (target == nil) {
        vp42_log("about-push", "FAILED to construct About VC");
        return;
    }
    if (is_native) {
        vp42_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)target, VP42_STAGE_NATIVE_WAIT1);
    }
    vp42_log_raw(reason ? reason : "pushing About");
    typedef void (*PushFn)(id, SEL, id, BOOL);
    if (orig_nav_push != NULL) {
        ((PushFn)orig_nav_push)(nav, sel_registerName("pushViewController:animated:"), target, YES);
    } else {
        ((PushFn)objc_msgSend)(nav, sel_registerName("pushViewController:animated:"), target, YES);
    }
    if (is_native) {
        vp42_schedule_recheck(nav, target, VP42_RECHECK1_MS);
    }
}

static void
vp42_run_recheck(id nav, id watched_vc)
{
    if (!g_native_push || nav == nil || watched_vc == nil) return;
    id top = vp42_get(nav, sel_registerName("topViewController"));
    if (top != watched_vc) return;

    NSArray *stack = (NSArray *)vp42_get(nav, sel_registerName("viewControllers"));
    unsigned depth = stack ? (unsigned)stack.count : 0u;
    id parent = (depth >= 2u) ? stack[depth - 2u] : nil;

    struct vp42_observation o;
    memset(&o, 0, sizeof(o));
    const char *cls = object_getClassName(top);
    const char *t1 = vp42_utf8(top, sel_registerName("title"));
    const char *t2 = vp42_utf8(vp42_get(top, sel_registerName("navigationItem")), sel_registerName("title"));

    o.native_push_on = g_native_push;
    o.is_hosting = vp42_class_is_swiftui_hosting(cls);
    o.is_exhost = vp42_class_is_exhost(cls);
    o.is_about_class = vp42_class_is_about_like(cls);
    o.title_is_about = vp42_title_is_about(t1) || vp42_title_is_about(t2);
    o.title_is_other_nonempty = !o.title_is_about &&
        ((t1 != NULL && t1[0] != '\0') || (t2 != NULL && t2[0] != '\0'));
    o.parent_is_general = vp42_vc_is_general(parent);
    o.general_loaded = g_general_loaded;
    o.active_about_tap = vp42_tap_is_active(&g_tap_state, vp42_now_ms(), (uintptr_t)(__bridge void *)nav);
    o.vc_stage = vp42_vc_stage_get(&g_vc_ring, (uintptr_t)(__bridge void *)top);
    o.depth_after = depth;

    id view = vp42_get(top, sel_registerName("viewIfLoaded"));
    if (view == nil) view = vp42_get(top, sel_registerName("view"));
    if (view != nil) {
        NSArray *subs = (NSArray *)vp42_get(view, sel_registerName("subviews"));
        o.subviews = subs ? (unsigned)subs.count : 0u;
        unsigned nodes = 0;
        vp42_walk_view_counts(view, 0, &o.table_rows, &o.non_empty_labels, &nodes);
    }

    enum vp42_push_action act = vp42_recheck_decide(&o);
    BOOL is_ru = vp42_detect_is_ru(top, parent);

    if (act == VP42_ACT_LEAVE && vp42_has_sufficient_about_content(&o) &&
        (o.is_about_class || o.title_is_about)) {
        char okbuf[128];
        snprintf(okbuf, sizeof(okbuf), "About visible native rows=%u labels=%u",
            o.table_rows, o.non_empty_labels);
        vp42_log_raw(okbuf);
        vp42_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)top, VP42_STAGE_POPULATED);
        return;
    }

    if (act == VP42_ACT_NATIVE_FIRST) {
        vp42_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)top, VP42_STAGE_NATIVE_WAIT1);
        id native_vc = vp42_try_make_native_about_vc(nav, parent);
        if (native_vc != nil && stack != nil && stack.count >= 2 && stack.lastObject == top) {
            NSMutableArray *next = [NSMutableArray arrayWithArray:stack];
            [next removeLastObject];
            [next addObject:native_vc];
            vp42_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)native_vc, VP42_STAGE_NATIVE_WAIT1);
            if (orig_nav_set != NULL) {
                ((void (*)(id, SEL, id, BOOL))orig_nav_set)(
                    nav, sel_registerName("setViewControllers:animated:"), next, NO);
            } else {
                ((void (*)(id, SEL, id, BOOL))objc_msgSend)(
                    nav, sel_registerName("setViewControllers:animated:"), next, NO);
            }
            vp42_schedule_recheck(nav, native_vc, VP42_RECHECK1_MS);
            return;
        }
        if (vp42_populate_inset_table(top, is_ru)) {
            vp42_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)top, VP42_STAGE_POPULATED);
        }
    } else if (act == VP42_ACT_WAIT_SECOND_RECHECK) {
        /* 450 ms check saw async PSGAboutController still loading -> schedule 900 ms check */
        vp42_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)top, VP42_STAGE_NATIVE_WAIT2);
        vp42_schedule_recheck(nav, top, VP42_RECHECK2_DELTA_MS);
    } else if (act == VP42_ACT_POPULATE) {
        /* 900 ms still empty -> swap cleanly to 3-section VayuAboutViewController */
        if (stack != nil && stack.count >= 2 && stack.lastObject == top) {
            id about_vc = vp42_make_vayu_about_vc(is_ru);
            if (about_vc != nil) {
                NSMutableArray *next = [NSMutableArray arrayWithArray:stack];
                [next removeLastObject];
                [next addObject:about_vc];
                if (orig_nav_set != NULL) {
                    ((void (*)(id, SEL, id, BOOL))orig_nav_set)(
                        nav, sel_registerName("setViewControllers:animated:"), next, NO);
                } else {
                    ((void (*)(id, SEL, id, BOOL))objc_msgSend)(
                        nav, sel_registerName("setViewControllers:animated:"), next, NO);
                }
                return;
            }
        }
        if (vp42_populate_inset_table(top, is_ru)) {
            vp42_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)top, VP42_STAGE_POPULATED);
        }
    }
}

static void
vp42_schedule_recheck(id nav, id watched_vc, int delay_ms)
{
    __weak id wnav = nav;
    __weak id wvc = watched_vc;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ms * NSEC_PER_MSEC),
        dispatch_get_main_queue(), ^{
        id snav = wnav;
        id svc = wvc;
        if (snav != nil && svc != nil) {
            @try {
                vp42_run_recheck(snav, svc);
            } @catch (NSException *ex) {
                vp42_log("about-recheck.ex", [[ex reason] UTF8String]);
            }
        }
    });
}

static void
vp42_schedule_tap_verify(id nav, id parent, uint64_t seq, BOOL is_ru, const char *push_msg)
{
    __weak id wnav = nav;
    __weak id wparent = parent;
    NSString *msgCopy = push_msg ? [NSString stringWithUTF8String:push_msg] : nil;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)VP42_TAP_VERIFY_MS * NSEC_PER_MSEC),
        dispatch_get_main_queue(), ^{
        id snav = wnav;
        id sparent = wparent;
        if (snav == nil) return;
        @try {
            id top = vp42_get(snav, sel_registerName("topViewController"));
            NSArray *stack = (NSArray *)vp42_get(snav, sel_registerName("viewControllers"));
            unsigned cur_depth = stack ? (unsigned)stack.count : 0u;
            int top_is_about = vp42_nav_top_is_about(snav, top);

            if (vp42_tap_needs_fallback_push(&g_tap_state, seq, g_native_push,
                (uintptr_t)(__bridge void *)top, cur_depth, top_is_about)) {
                vp42_push_about_on_nav(snav, sparent, is_ru,
                    msgCopy ? [msgCopy UTF8String] : "About tap fallback -> pushing About");
            }
        } @catch (NSException *ex) {
            vp42_log("about-tap-verify.ex", [[ex reason] UTF8String]);
        }
    });
}

/* =========================================================================
 * Edge Cases 1, 2, 3: SwiftUI row ancestor walker + UIWindow -sendEvent:
 * ========================================================================= */

static id
vp42_find_about_row_ancestor(id startView, struct vp42_text_scan *outScan)
{
    vp42_text_scan_init(outScan);
    if (startView == nil) return nil;

    /* Pass 1: Walk up to 24 hops looking for an explicit UIKit/SwiftUI cell class first
     * (stops immediately at UIScrollView / UICollectionView / UITableView / UIWindow). */
    id cur = startView;
    for (int hop = 0; cur != nil && hop < VP42_SUPERVIEW_MAX_HOPS; hop++) {
        const char *cn = object_getClassName(cur);
        if (vp42_class_is_row_stop_container(cn)) {
            break;
        }
        if (vp42_class_is_cell_like(cn)) {
            struct vp42_text_scan sc;
            vp42_scan_view_for_about(cur, &sc);
            *outScan = sc;
            return sc.matched_about ? cur : nil;
        }
        cur = vp42_get(cur, sel_registerName("superview"));
    }

    /* Pass 2: Pure SwiftUI row not inheriting from UI*Cell -> walk up to 24 hops
     * for a row-sized container (28..120 pt height x >= 180 pt width). */
    cur = startView;
    id innerRowView = nil;
    double innerRowW = 0.0;
    double innerRowH = 0.0;
    size_t innerRowStrings = 0u;

    for (int hop = 0; cur != nil && hop < VP42_SUPERVIEW_MAX_HOPS; hop++) {
        const char *cn = object_getClassName(cur);
        if (vp42_class_is_row_stop_container(cn)) {
            break;
        }
        VP42Rect b = vp42_view_bounds(cur);
        if (vp42_bounds_is_settings_row(b.w, b.h)) {
            if (innerRowView == nil) {
                struct vp42_text_scan sc;
                vp42_scan_view_for_about(cur, &sc);
                *outScan = sc;
                if (sc.matched_about) return cur;
                innerRowView = cur;
                innerRowW = b.w;
                innerRowH = b.h;
                innerRowStrings = sc.total_strings;
            } else if (vp42_row_step_up_allowed(innerRowStrings, innerRowW, innerRowH, b.w, b.h)) {
                struct vp42_text_scan sc;
                vp42_scan_view_for_about(cur, &sc);
                *outScan = sc;
                if (sc.matched_about) return cur;
                innerRowW = b.w;
                innerRowH = b.h;
                innerRowStrings = sc.total_strings;
            } else {
                break;
            }
        }
        cur = vp42_get(cur, sel_registerName("superview"));
    }
    return nil;
}

static void
swizzled_win_sendEvent(id self, SEL _cmd, id event)
{
    typedef void (*Fn)(id, SEL, id);
    if (g_about_fix && g_native_push && event != nil &&
        [event respondsToSelector:sel_registerName("allTouches")]) {
        @try {
            NSSet *touches = ((id (*)(id, SEL))objc_msgSend)(event, sel_registerName("allTouches"));
            uint64_t now = vp42_now_ms();
            for (id touch in touches) {
                NSInteger phase = [touch respondsToSelector:sel_registerName("phase")]
                    ? ((NSInteger (*)(id, SEL))objc_msgSend)(touch, sel_registerName("phase")) : -1;
                uintptr_t tptr = (uintptr_t)(__bridge void *)touch;
                VP42Point pt = vp42_touch_location(touch, self);

                if (phase == 0) { /* UITouchPhaseBegan */
                    vp42_touch_began(&g_touch_tracker, tptr, pt.x, pt.y, now);
                    continue;
                }
                if (phase == 1) { /* UITouchPhaseMoved */
                    vp42_touch_moved(&g_touch_tracker, tptr, pt.x, pt.y);
                    continue;
                }
                if (phase == 4) { /* UITouchPhaseCancelled */
                    vp42_touch_cancelled(&g_touch_tracker, tptr);
                    continue;
                }
                if (phase != 3) { /* UITouchPhaseEnded */
                    continue;
                }

                /* Edge Case 2: Reject drags > 12.0 pt or unmatched touchEnded */
                if (!vp42_touch_ended_is_tap(&g_touch_tracker, tptr, pt.x, pt.y, now)) {
                    continue;
                }

                id v = vp42_get(touch, sel_registerName("view"));
                if (v == nil) continue;

                /* Edge Case 4: Find exact owning UINavigationController */
                id nav = vp42_app_active_nav(v);
                id top = nav ? vp42_get(nav, sel_registerName("topViewController")) : nil;
                if (nav == nil || top == nil) continue;

                /* Edge Case 2: Require top_is_general && !top_is_about */
                int top_is_general = vp42_nav_top_is_general(nav, top);
                int top_is_about = vp42_nav_top_is_about(nav, top);
                if (!vp42_context_allows_about_tap(top_is_general, top_is_about)) {
                    continue;
                }

                /* Edge Cases 1 & 3: 24-hop walk + multi-string scan + pure SwiftUI row bounds */
                struct vp42_text_scan scan;
                id rowView = vp42_find_about_row_ancestor(v, &scan);
                if (rowView != nil && scan.matched_about) {
                    id rowNav = vp42_app_active_nav(rowView);
                    if (rowNav != nil) {
                        nav = rowNav;
                        top = vp42_get(nav, sel_registerName("topViewController"));
                    }
                    if (nav != nil && top != nil &&
                        (!vp42_tap_is_active(&g_tap_state, now, (uintptr_t)(__bridge void *)nav) ||
                         (now - g_tap_state.tap_ms) > 100u)) {
                        NSArray *stack = (NSArray *)vp42_get(nav, sel_registerName("viewControllers"));
                        unsigned depth = stack ? (unsigned)stack.count : 0u;
                        BOOL is_ru = vp42_detect_is_ru(nil, top);
                        vp42_tap_arm(&g_tap_state, now, (uintptr_t)(__bridge void *)nav,
                            (uintptr_t)(__bridge void *)top, depth, is_ru ? 1 : 0);
                        vp42_schedule_tap_verify(nav, top, g_tap_state.seq, is_ru,
                            "touchEnded on About row -> pushing About");
                    }
                }
            }
        } @catch (NSException *ex) {
            (void)ex;
        }
    }
    if (orig_win_send_event != NULL) {
        ((Fn)orig_win_send_event)(self, _cmd, event);
    }
}

/* =========================================================================
 * SwiftUI UpdateCoalescingCollectionView / Delegate / UITableView selection hooks
 * ========================================================================= */

static void
vp42_observe_list_selection(const char *tag, id listView, id cell, id indexPath)
{
    if (!g_about_fix || listView == nil || indexPath == nil) return;
    @try {
        id nav = vp42_app_active_nav(cell ? cell : listView);
        id top = nav ? vp42_get(nav, sel_registerName("topViewController")) : nil;
        int top_is_general = vp42_nav_top_is_general(nav, top);
        int top_is_about = vp42_nav_top_is_about(nav, top);
        if (top_is_about) return;

        struct vp42_text_scan scan;
        vp42_scan_view_for_about(cell, &scan);
        const char *a11y_label = vp42_utf8(cell, sel_registerName("accessibilityLabel"));
        const char *a11y_id = vp42_utf8(cell, sel_registerName("accessibilityIdentifier"));

        NSInteger sec = [indexPath respondsToSelector:sel_registerName("section")]
            ? ((NSInteger (*)(id, SEL))objc_msgSend)(indexPath, sel_registerName("section")) : -1;
        NSInteger row = [indexPath respondsToSelector:sel_registerName("row")]
            ? ((NSInteger (*)(id, SEL))objc_msgSend)(indexPath, sel_registerName("row")) : -1;
        NSInteger sec_cnt = [listView respondsToSelector:sel_registerName("numberOfSections")]
            ? ((NSInteger (*)(id, SEL))objc_msgSend)(listView, sel_registerName("numberOfSections")) : 0;

        int is_about = vp42_selection_is_about(top_is_general, &scan, a11y_label, a11y_id,
            (long)sec, (long)row, (long)sec_cnt);

        if (is_about && g_native_push && nav != nil && top != nil) {
            uint64_t now = vp42_now_ms();
            if (!vp42_tap_is_active(&g_tap_state, now, (uintptr_t)(__bridge void *)nav) ||
                (now - g_tap_state.tap_ms) > 100u) {
                NSArray *stack = (NSArray *)vp42_get(nav, sel_registerName("viewControllers"));
                unsigned depth = stack ? (unsigned)stack.count : 0u;
                BOOL is_ru = vp42_detect_is_ru(nil, top);
                char reason[128];
                snprintf(reason, sizeof(reason), "%s on About row -> pushing About", tag ? tag : "listSelect");
                vp42_tap_arm(&g_tap_state, now, (uintptr_t)(__bridge void *)nav,
                    (uintptr_t)(__bridge void *)top, depth, is_ru ? 1 : 0);
                vp42_schedule_tap_verify(nav, top, g_tap_state.seq, is_ru, reason);
            }
        }
    } @catch (NSException *ex) {
        vp42_log("list-select.ex", [[ex reason] UTF8String]);
    }
}

static void
swizzled_cv_delegate_didSelect(id self, SEL _cmd, id cv, id indexPath)
{
    typedef void (*Fn)(id, SEL, id, id);
    IMP orig = NULL;
    Class cls = object_getClass(self);
    for (Class c = cls; c != Nil && orig == NULL; c = class_getSuperclass(c)) {
        for (size_t i = 0; i < g_delegate_hook_count; i++) {
            if (g_delegate_hooks[i].cls == c) {
                orig = g_delegate_hooks[i].orig_did_select;
                break;
            }
        }
    }

    int outer = vp42_reentry_enter(&tl_in_sel_hook);
    if (outer && cv != nil && indexPath != nil) {
        id cell = [cv respondsToSelector:sel_registerName("cellForItemAtIndexPath:")]
            ? ((id (*)(id, SEL, id))objc_msgSend)(cv, sel_registerName("cellForItemAtIndexPath:"), indexPath)
            : nil;
        vp42_observe_list_selection("UICVDelegate.didSelectItem", cv, cell, indexPath);
    }
    if (orig != NULL) {
        ((Fn)orig)(self, _cmd, cv, indexPath);
    }
    if (outer) vp42_reentry_leave(&tl_in_sel_hook);
}

static void
vp42_hook_cv_delegate_class(id delegate)
{
    if (delegate == nil || g_delegate_hook_count >= VP42_MAX_DELEGATE_HOOKS) return;
    Class cls = object_getClass(delegate);
    if (cls == Nil) return;
    SEL sel = sel_registerName("collectionView:didSelectItemAtIndexPath:");
    Method m = class_getInstanceMethod(cls, sel);
    if (m == NULL) return;

    Class owner = cls;
    while (owner != Nil) {
        Class sup = class_getSuperclass(owner);
        if (sup == Nil || class_getInstanceMethod(sup, sel) != m) break;
        owner = sup;
    }
    for (size_t i = 0; i < g_delegate_hook_count; i++) {
        if (g_delegate_hooks[i].cls == owner) return;
    }
    IMP prev = method_setImplementation(m, (IMP)swizzled_cv_delegate_didSelect);
    if (prev != NULL && prev != (IMP)swizzled_cv_delegate_didSelect) {
        g_delegate_hooks[g_delegate_hook_count].cls = owner;
        g_delegate_hooks[g_delegate_hook_count].orig_did_select = prev;
        g_delegate_hook_count++;
    }
}

static void
swizzled_cv_setDelegate(id self, SEL _cmd, id delegate)
{
    typedef void (*Fn)(id, SEL, id);
    if (g_about_fix && delegate != nil) {
        vp42_hook_cv_delegate_class(delegate);
    }
    ((Fn)orig_cv_set_delegate)(self, _cmd, delegate);
}

static void
swizzled_cv_selectItem(id self, SEL _cmd, id indexPath, BOOL animated, NSUInteger scrollPos)
{
    typedef void (*Fn)(id, SEL, id, BOOL, NSUInteger);
    int outer = vp42_reentry_enter(&tl_in_sel_hook);
    if (outer && indexPath != nil) {
        id cell = [self respondsToSelector:sel_registerName("cellForItemAtIndexPath:")]
            ? ((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("cellForItemAtIndexPath:"), indexPath)
            : nil;
        vp42_observe_list_selection("UICV.selectItem", self, cell, indexPath);
    }
    ((Fn)orig_cv_select)(self, _cmd, indexPath, animated, scrollPos);
    if (outer) vp42_reentry_leave(&tl_in_sel_hook);
}

static void
swizzled_cv_userSelectItem(id self, SEL _cmd, id indexPath)
{
    typedef void (*Fn)(id, SEL, id);
    int outer = vp42_reentry_enter(&tl_in_sel_hook);
    if (outer && indexPath != nil) {
        id cell = [self respondsToSelector:sel_registerName("cellForItemAtIndexPath:")]
            ? ((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("cellForItemAtIndexPath:"), indexPath)
            : nil;
        vp42_observe_list_selection("UICV._userSelectItem", self, cell, indexPath);
    }
    ((Fn)orig_cv_user_select)(self, _cmd, indexPath);
    if (outer) vp42_reentry_leave(&tl_in_sel_hook);
}

static void
swizzled_tv_selectRow(id self, SEL _cmd, id indexPath, BOOL animated, NSInteger scrollPos)
{
    typedef void (*Fn)(id, SEL, id, BOOL, NSInteger);
    int outer = vp42_reentry_enter(&tl_in_sel_hook);
    if (outer && indexPath != nil) {
        id cell = [self respondsToSelector:sel_registerName("cellForRowAtIndexPath:")]
            ? ((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("cellForRowAtIndexPath:"), indexPath)
            : nil;
        vp42_observe_list_selection("UITV.selectRow", self, cell, indexPath);
    }
    ((Fn)orig_tv_select)(self, _cmd, indexPath, animated, scrollPos);
    if (outer) vp42_reentry_leave(&tl_in_sel_hook);
}

static void
swizzled_tv_userSelectRow(id self, SEL _cmd, id indexPath)
{
    typedef void (*Fn)(id, SEL, id);
    int outer = vp42_reentry_enter(&tl_in_sel_hook);
    if (outer && indexPath != nil) {
        id cell = [self respondsToSelector:sel_registerName("cellForRowAtIndexPath:")]
            ? ((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("cellForRowAtIndexPath:"), indexPath)
            : nil;
        vp42_observe_list_selection("UITV._userSelectRow", self, cell, indexPath);
    }
    ((Fn)orig_tv_user_select)(self, _cmd, indexPath);
    if (outer) vp42_reentry_leave(&tl_in_sel_hook);
}

/* =========================================================================
 * PSListController hooks
 * ========================================================================= */

static int
vp42_inspect_specifier_is_about(id spec)
{
    if (spec == nil) return 0;

    const char *sid = vp42_utf8(spec, sel_registerName("identifier"));
    const char *sname = vp42_utf8(spec, sel_registerName("name"));
    const char *bundle = NULL;
    const char *dcls = NULL;

    if ([spec respondsToSelector:sel_registerName("propertyForKey:")]) {
        typedef id (*PropFn)(id, SEL, id);
        id bp = ((PropFn)objc_msgSend)(spec, sel_registerName("propertyForKey:"), @"bundle");
        bundle = vp42_str_utf8(bp);
        if (sid == NULL) {
            id pid = ((PropFn)objc_msgSend)(spec, sel_registerName("propertyForKey:"), @"id");
            sid = vp42_str_utf8(pid);
        }
    }
    if ([spec respondsToSelector:sel_registerName("detailControllerClass")]) {
        Class dc = ((Class (*)(id, SEL))objc_msgSend)(spec, sel_registerName("detailControllerClass"));
        if (dc != Nil) dcls = class_getName(dc);
    }
    return vp42_specifier_is_about(sid, sname, bundle, dcls);
}

static void
swizzled_ps_didSelectRow(id self, SEL _cmd, id tableView, id indexPath)
{
    typedef void (*Fn)(id, SEL, id, id);
    int outer = vp42_reentry_enter(&tl_in_ps_hook);
    int is_about = 0;
    id nav = nil;
    uint64_t armed_seq = 0;
    BOOL is_ru = NO;

    if (outer && g_about_fix) {
        id spec = nil;
        if ([self respondsToSelector:sel_registerName("specifierAtIndexPath:")]) {
            spec = ((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("specifierAtIndexPath:"), indexPath);
        }
        is_about = vp42_inspect_specifier_is_about(spec);

        if (!is_about && tableView != nil &&
            [tableView respondsToSelector:sel_registerName("cellForRowAtIndexPath:")]) {
            id cell = ((id (*)(id, SEL, id))objc_msgSend)(tableView, sel_registerName("cellForRowAtIndexPath:"), indexPath);
            struct vp42_text_scan scan;
            vp42_scan_view_for_about(cell, &scan);
            if (scan.matched_about) is_about = 1;
        }

        if (is_about && g_native_push) {
            nav = vp42_get(self, sel_registerName("navigationController"));
            if (nav == nil) nav = vp42_app_active_nav(tableView);
            NSArray *stack = nav ? (NSArray *)vp42_get(nav, sel_registerName("viewControllers")) : nil;
            unsigned depth = stack ? (unsigned)stack.count : 0u;
            is_ru = vp42_detect_is_ru(nil, self);
            vp42_tap_arm(&g_tap_state, vp42_now_ms(), (uintptr_t)(__bridge void *)nav,
                (uintptr_t)(__bridge void *)self, depth, is_ru ? 1 : 0);
            armed_seq = g_tap_state.seq;
        }
    }

    @try {
        ((Fn)orig_ps_didselect)(self, _cmd, tableView, indexPath);
    } @catch (NSException *ex) {
        vp42_log("PSListController.didSelectRow.ex", [[ex reason] UTF8String]);
    }

    if (outer) {
        if (is_about && armed_seq != 0 && nav != nil) {
            vp42_schedule_tap_verify(nav, self, armed_seq, is_ru,
                "PSListController.didSelectRow on About -> pushing About");
        }
        vp42_reentry_leave(&tl_in_ps_hook);
    }
}

static id
swizzled_ps_selectSpecifier(id self, SEL _cmd, id spec)
{
    typedef id (*Fn)(id, SEL, id);
    int is_about = g_about_fix ? vp42_inspect_specifier_is_about(spec) : 0;

    id nav = nil;
    uint64_t armed_seq = 0;
    BOOL is_ru = NO;
    if (is_about && g_native_push) {
        nav = vp42_get(self, sel_registerName("navigationController"));
        if (nav == nil) nav = vp42_app_active_nav(nil);
        NSArray *stack = nav ? (NSArray *)vp42_get(nav, sel_registerName("viewControllers")) : nil;
        unsigned depth = stack ? (unsigned)stack.count : 0u;
        is_ru = vp42_detect_is_ru(nil, self);
        vp42_tap_arm(&g_tap_state, vp42_now_ms(), (uintptr_t)(__bridge void *)nav,
            (uintptr_t)(__bridge void *)self, depth, is_ru ? 1 : 0);
        armed_seq = g_tap_state.seq;
    }

    id res = nil;
    @try {
        res = ((Fn)orig_ps_select_spec)(self, _cmd, spec);
    } @catch (NSException *ex) {
        vp42_log("PSListController.selectSpecifier.ex", [[ex reason] UTF8String]);
        res = nil;
    }

    if (is_about && armed_seq != 0 && nav != nil) {
        vp42_schedule_tap_verify(nav, self, armed_seq, is_ru,
            "PSListController.selectSpecifier on About -> pushing About");
    }
    return res;
}

static void
swizzled_ps_showController(id self, SEL _cmd, id vc, BOOL animate)
{
    typedef void (*Fn)(id, SEL, id, BOOL);
    id nav = vp42_get(self, sel_registerName("navigationController"));
    if (vp42_show_nil_needs_substitute(&g_tap_state, vp42_now_ms(), g_native_push,
        (uintptr_t)(__bridge void *)nav, (uintptr_t)(__bridge void *)vc)) {
        BOOL is_ru = vp42_detect_is_ru(nil, self);
        id sub = vp42_try_make_native_about_vc(nav, self);
        if (sub == nil) sub = vp42_make_vayu_about_vc(is_ru);
        if (sub != nil) {
            vp42_log_raw("PSListController.showController(nil) -> substituted About");
            vc = sub;
        }
    }
    @try {
        ((Fn)orig_ps_show_ctrl)(self, _cmd, vc, animate);
    } @catch (NSException *ex) {
        vp42_log("PSListController.showController.ex", [[ex reason] UTF8String]);
    }
}

/* =========================================================================
 * UINavigationController / UIViewController / UIApplication hooks
 * ========================================================================= */

static void
vp42_maybe_watch_push(id nav, id vc, unsigned depth_after, id parent)
{
    if (!g_native_push || nav == nil || vc == nil) return;
    struct vp42_observation o;
    memset(&o, 0, sizeof(o));
    const char *cls = object_getClassName(vc);
    const char *t1 = vp42_utf8(vc, sel_registerName("title"));
    const char *t2 = vp42_utf8(vp42_get(vc, sel_registerName("navigationItem")), sel_registerName("title"));

    o.native_push_on = g_native_push;
    o.is_hosting = vp42_class_is_swiftui_hosting(cls);
    o.is_exhost = vp42_class_is_exhost(cls);
    o.is_about_class = vp42_class_is_about_like(cls);
    o.title_is_about = vp42_title_is_about(t1) || vp42_title_is_about(t2);
    o.title_is_other_nonempty = !o.title_is_about &&
        ((t1 != NULL && t1[0] != '\0') || (t2 != NULL && t2[0] != '\0'));
    o.parent_is_general = vp42_vc_is_general(parent);
    o.general_loaded = g_general_loaded;
    o.active_about_tap = vp42_tap_is_active(&g_tap_state, vp42_now_ms(), (uintptr_t)(__bridge void *)nav);
    o.vc_stage = vp42_vc_stage_get(&g_vc_ring, (uintptr_t)(__bridge void *)vc);
    o.depth_after = depth_after;

    if (vp42_push_decide(&o) == VP42_ACT_WATCH) {
        vp42_schedule_recheck(nav, vc, VP42_RECHECK1_MS);
    }
}

static void
swizzled_nav_pushViewController(id self, SEL _cmd, id vc, BOOL animated)
{
    typedef void (*Fn)(id, SEL, id, BOOL);
    id parent = nil;
    unsigned depth_after = 0;
    int outer = vp42_reentry_enter(&tl_in_nav_hook);

    if (outer) {
        NSArray *stack = (NSArray *)vp42_get(self, sel_registerName("viewControllers"));
        depth_after = (stack ? (unsigned)stack.count : 0u) + 1u;
        parent = stack.lastObject;
        vp42_tap_note_push(&g_tap_state, (uintptr_t)(__bridge void *)self);
    }
    ((Fn)orig_nav_push)(self, _cmd, vc, animated);
    if (outer) {
        if (g_native_push && vc != nil) {
            vp42_maybe_watch_push(self, vc, depth_after, parent);
        }
        vp42_reentry_leave(&tl_in_nav_hook);
    }
}

static void
swizzled_nav_setViewControllers(id self, SEL _cmd, id list, BOOL animated)
{
    typedef void (*Fn)(id, SEL, id, BOOL);
    id last = nil, parent = nil;
    unsigned depth_after = 0;
    int outer = vp42_reentry_enter(&tl_in_nav_hook);

    if (outer && [list isKindOfClass:[NSArray class]]) {
        NSArray *arr = (NSArray *)list;
        depth_after = (unsigned)arr.count;
        last = arr.lastObject;
        parent = depth_after >= 2u ? arr[depth_after - 2u] : nil;
        vp42_tap_note_push(&g_tap_state, (uintptr_t)(__bridge void *)self);
    }
    ((Fn)orig_nav_set)(self, _cmd, list, animated);
    if (outer) {
        if (g_native_push && last != nil) {
            vp42_maybe_watch_push(self, last, depth_after, parent);
        }
        vp42_reentry_leave(&tl_in_nav_hook);
    }
}

static void
swizzled_nav_showViewController(id self, SEL _cmd, id vc, id sender)
{
    typedef void (*Fn)(id, SEL, id, id);
    int outer = vp42_reentry_enter(&tl_in_nav_hook);

    if (outer) {
        if (vp42_show_nil_needs_substitute(&g_tap_state, vp42_now_ms(), g_native_push,
            (uintptr_t)(__bridge void *)self, (uintptr_t)(__bridge void *)vc)) {
            id top = vp42_get(self, sel_registerName("topViewController"));
            BOOL is_ru = vp42_detect_is_ru(nil, top);
            id sub = vp42_try_make_native_about_vc(self, top);
            if (sub == nil) sub = vp42_make_vayu_about_vc(is_ru);
            if (sub != nil) vc = sub;
        }
        vp42_tap_note_push(&g_tap_state, (uintptr_t)(__bridge void *)self);
    }
    ((Fn)orig_nav_show)(self, _cmd, vc, sender);
    if (outer) {
        if (g_native_push && vc != nil) {
            NSArray *stack = (NSArray *)vp42_get(self, sel_registerName("viewControllers"));
            unsigned depth = stack ? (unsigned)stack.count : 0u;
            id parent = depth >= 2u ? stack[depth - 2u] : nil;
            vp42_maybe_watch_push(self, vc, depth, parent);
        }
        vp42_reentry_leave(&tl_in_nav_hook);
    }
}

static void
swizzled_vc_showViewController(id self, SEL _cmd, id vc, id sender)
{
    typedef void (*Fn)(id, SEL, id, id);
    id nav = vp42_get(self, sel_registerName("navigationController"));
    if (vp42_show_nil_needs_substitute(&g_tap_state, vp42_now_ms(), g_native_push,
        (uintptr_t)(__bridge void *)nav, (uintptr_t)(__bridge void *)vc)) {
        BOOL is_ru = vp42_detect_is_ru(nil, self);
        id sub = vp42_try_make_native_about_vc(nav, self);
        if (sub == nil) sub = vp42_make_vayu_about_vc(is_ru);
        if (sub != nil) vc = sub;
    }
    ((Fn)orig_vc_show)(self, _cmd, vc, sender);
}

static void
swizzled_app_openURL(id self, SEL _cmd, id url, id options, id completion)
{
    typedef void (*Fn)(id, SEL, id, id, id);
    const char *ustr = vp42_utf8(url, sel_registerName("absoluteString"));
    int is_about = vp42_url_is_about(ustr);

    id nav = nil;
    id top = nil;
    uint64_t armed_seq = 0;
    BOOL is_ru = NO;
    if (is_about && g_native_push) {
        nav = vp42_app_active_nav(nil);
        if (nav != nil) {
            top = vp42_get(nav, sel_registerName("topViewController"));
            NSArray *stack = (NSArray *)vp42_get(nav, sel_registerName("viewControllers"));
            unsigned depth = stack ? (unsigned)stack.count : 0u;
            is_ru = vp42_detect_is_ru(nil, top);
            vp42_tap_arm(&g_tap_state, vp42_now_ms(), (uintptr_t)(__bridge void *)nav,
                (uintptr_t)(__bridge void *)top, depth, is_ru ? 1 : 0);
            armed_seq = g_tap_state.seq;
        }
    }
    ((Fn)orig_app_openurl)(self, _cmd, url, options, completion);
    if (is_about && armed_seq != 0 && nav != nil) {
        vp42_schedule_tap_verify(nav, top, armed_seq, is_ru,
            "openURL About -> pushing About");
    }
}

static void
vp42_install_all_hooks_on_main(void)
{
    Class navCls = objc_lookUpClass("UINavigationController");
    if (navCls != Nil) {
        if (orig_nav_push == NULL) {
            Method m = class_getInstanceMethod(navCls, sel_registerName("pushViewController:animated:"));
            if (m != NULL) orig_nav_push = method_setImplementation(m, (IMP)swizzled_nav_pushViewController);
        }
        if (orig_nav_set == NULL) {
            Method m = class_getInstanceMethod(navCls, sel_registerName("setViewControllers:animated:"));
            if (m != NULL) orig_nav_set = method_setImplementation(m, (IMP)swizzled_nav_setViewControllers);
        }
        if (orig_nav_show == NULL) {
            Method m = class_getInstanceMethod(navCls, sel_registerName("showViewController:sender:"));
            if (m != NULL) orig_nav_show = method_setImplementation(m, (IMP)swizzled_nav_showViewController);
        }
    }
    Class vcCls = objc_lookUpClass("UIViewController");
    if (vcCls != Nil && orig_vc_show == NULL) {
        Method m = class_getInstanceMethod(vcCls, sel_registerName("showViewController:sender:"));
        if (m != NULL && m != (navCls ? class_getInstanceMethod(navCls, sel_registerName("showViewController:sender:")) : NULL)) {
            orig_vc_show = method_setImplementation(m, (IMP)swizzled_vc_showViewController);
        }
    }
    Class appCls = objc_lookUpClass("UIApplication");
    if (appCls != Nil && orig_app_openurl == NULL) {
        Method m = class_getInstanceMethod(appCls, sel_registerName("openURL:options:completionHandler:"));
        if (m != NULL) orig_app_openurl = method_setImplementation(m, (IMP)swizzled_app_openURL);
    }
    Class psCls = objc_lookUpClass("PSListController");
    if (psCls != Nil) {
        if (orig_ps_didselect == NULL) {
            Method m = class_getInstanceMethod(psCls, sel_registerName("tableView:didSelectRowAtIndexPath:"));
            if (m != NULL) orig_ps_didselect = method_setImplementation(m, (IMP)swizzled_ps_didSelectRow);
        }
        if (orig_ps_select_spec == NULL) {
            Method m = class_getInstanceMethod(psCls, sel_registerName("selectSpecifier:"));
            if (m != NULL) orig_ps_select_spec = method_setImplementation(m, (IMP)swizzled_ps_selectSpecifier);
        }
        if (orig_ps_show_ctrl == NULL) {
            Method m = class_getInstanceMethod(psCls, sel_registerName("showController:animate:"));
            if (m != NULL) orig_ps_show_ctrl = method_setImplementation(m, (IMP)swizzled_ps_showController);
        }
    }
    Class cvCls = objc_lookUpClass("UICollectionView");
    if (cvCls != Nil) {
        if (orig_cv_set_delegate == NULL) {
            Method m = class_getInstanceMethod(cvCls, sel_registerName("setDelegate:"));
            if (m != NULL) orig_cv_set_delegate = method_setImplementation(m, (IMP)swizzled_cv_setDelegate);
        }
        if (orig_cv_select == NULL) {
            Method m = class_getInstanceMethod(cvCls, sel_registerName("selectItemAtIndexPath:animated:scrollPosition:"));
            if (m != NULL) orig_cv_select = method_setImplementation(m, (IMP)swizzled_cv_selectItem);
        }
        if (orig_cv_user_select == NULL) {
            Method m = class_getInstanceMethod(cvCls, sel_registerName("_userSelectItemAtIndexPath:"));
            if (m != NULL) orig_cv_user_select = method_setImplementation(m, (IMP)swizzled_cv_userSelectItem);
        }
    }
    Class tvCls = objc_lookUpClass("UITableView");
    if (tvCls != Nil) {
        if (orig_tv_select == NULL) {
            Method m = class_getInstanceMethod(tvCls, sel_registerName("selectRowAtIndexPath:animated:scrollPosition:"));
            if (m != NULL) orig_tv_select = method_setImplementation(m, (IMP)swizzled_tv_selectRow);
        }
        if (orig_tv_user_select == NULL) {
            Method m = class_getInstanceMethod(tvCls, sel_registerName("_userSelectRowAtPendingSelectionIndexPath:"));
            if (m != NULL) orig_tv_user_select = method_setImplementation(m, (IMP)swizzled_tv_userSelectRow);
        }
    }
    Class winCls = objc_lookUpClass("UIWindow");
    if (winCls != Nil && orig_win_send_event == NULL) {
        Method m = class_getInstanceMethod(winCls, sel_registerName("sendEvent:"));
        if (m != NULL) orig_win_send_event = method_setImplementation(m, (IMP)swizzled_win_sendEvent);
    }
    vp42_install_dynamic_about_hooks_on_main();
}

__attribute__((constructor))
static void
vayu_prefs27_f42_start(void)
{
    size_t size = sizeof(cached_bootargs) - 1;
    memset(cached_bootargs, 0, sizeof(cached_bootargs));
    errno = 0;
    int rc = sysctlbyname("kern.bootargs", cached_bootargs, &size, NULL, 0);
    if (rc == 0) {
        cached_bootargs[size < sizeof(cached_bootargs) ? size : sizeof(cached_bootargs) - 1] = '\0';
    } else {
        cached_bootargs[0] = '\0';
    }

    struct vp42_gate_state gs = vp42_resolve_gate(rc, cached_bootargs);
    g_on = gs.on;
    g_about_fix = gs.about_fix;
    g_native_push = gs.native_push;
    g_mg_patch = gs.mg_patch;
    g_cell27 = gs.cell27;

    if (g_mg_patch) {
        vp42_install_mg_patch();
    }
    if (!g_on) {
        vp42_log_raw("loaded (disabled by bootargs)");
        return;
    }

    char msg[160];
    snprintf(msg, sizeof(msg), "loaded (f42 pid=%d fail_open=%d mg_patch=%d)",
        (int)getpid(), gs.failed_open, g_mg_patch);
    vp42_log_raw(msg);

    dispatch_async(dispatch_get_main_queue(), ^{
        vp42_install_all_hooks_on_main();
    });
    [[NSNotificationCenter defaultCenter]
        addObserverForName:NSBundleDidLoadNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *note) {
        NSBundle *b = (NSBundle *)note.object;
        const char *bp = b ? [b.bundlePath UTF8String] : NULL;
        if (bp != NULL && strstr(bp, "GeneralSettingsUI") != NULL) {
            g_general_loaded = 1;
        }
        vp42_install_all_hooks_on_main();
    }];
}
