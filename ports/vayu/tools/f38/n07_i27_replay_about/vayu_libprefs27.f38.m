/*
 * libhakios-prefs27.f38.dylib -- Universal arm64 + arm64e PAC-safe Settings/About shim for iOS 27.
 *
 * Root causes of "Settings -> General -> About" ("Настройки -> Основные -> Об этом устройстве")
 * failure fixed in Round f38:
 *   1. ZERO NSBundle swizzling & ZERO lock held across ObjC runtime calls (completely eliminates
 *      f32's CFBundle lock -> hook_lock -> objc runtimeLock deadlock on launch).
 *   2. ZERO synchronous [vc view] calls or nav-stack mutations inside pushViewController:animated: /
 *      setViewControllers:animated:.  Push only inspects lightweight metadata and arms a deferred
 *      main-queue recheck at 600 ms (and 1200 ms after Stage 1).
 *   3. Recognizes iOS 27 untitled SwiftUI UIHostingController / ExtensionKit EXHostViewController
 *      pushed under "General" / "Основные" (where title==nil at push time, which caused f33's
 *      vp33_push_candidate() to return LEAVE and never arm the recheck!).
 *   4. Fixes f32's PSDataSourceClassKey bug: resolves Apple's real constant value @"dataSourceClass"
 *      via dlsym(RTLD_DEFAULT, "PSDataSourceClassKey") (fallback @"dataSourceClass") instead of
 *      passing the broken literal string @"PSDataSourceClassKey", and passes NSInteger (64-bit)
 *      for PSCellType on arm64/arm64e.
 *   5. Per-controller tracking ring (vp38_vc_ring) replaces f32's once-per-process limit: works
 *      every time the user taps Back and re-enters About, while never mutating the same VC twice.
 *   6. Stage 2 native UITableView (UITableViewStyleInsetGrouped) fallback if PSGAboutController
 *      still produces 0 rows on iOS 27, populated solely from real live Darwin/iOS APIs (sysctl,
 *      statfs, getifaddrs, SystemVersion.plist, UIDevice, MGCopyAnswer).
 *   7. Strictly opt-in behind default-off (=0) boot-args:
 *        vayu_i27_f38=1 vayu_prefs27_f38=1 [vayu_about27_mg_patch=1] [vayu_about27_native_push=1]
 *
 * Build (macbuild, clang, iOS SDK):
 *   clang -arch arm64 -arch arm64e -dynamiclib -fobjc-arc -fmodules \
 *         -miphoneos-version-min=16.0 -isysroot <iPhoneOS.sdk> \
 *         -install_name /private/bootstrap/lib/libprefs27.dylib \
 *         -framework Foundation -framework CoreFoundation \
 *         -I . vayu_libprefs27.f38.m -o libhakios-prefs27.f38.dylib
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_mg27_prologue.h"
#include "vayu_prefs27_f38_logic.h"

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
#include <unistd.h>

#if defined(__has_feature) && __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define VP38_STRIP_FN(p) ptrauth_strip((const void *)(p), ptrauth_key_function_pointer)
#else
#define VP38_STRIP_FN(p) ((const void *)(p))
#endif

extern CFTypeRef MGCopyAnswer(CFStringRef key) __attribute__((weak_import));
extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unused, int *error)
    __attribute__((weak_import));
extern const char *getprogname(void);

static char cached_bootargs[VP38_BOOTARGS_MAX];
static int g_on;
static int g_about_fix;
static int g_native_push;
static int g_mg_patch;
static int g_cell27;
static int g_general_loaded;
static int g_mg_patched;

static int g_log_fd = -1;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vp38_vc_ring g_vc_ring;

static IMP orig_nav_push;
static IMP orig_nav_set;
static IMP orig_sim_ctx;
static IMP orig_mei_len;
static IMP orig_about_load;
static IMP orig_about_values;
static IMP orig_about_vdl;
static int g_about_load_void;

static _Thread_local int tl_in_nav_hook;

static void
vp38_log_open(void)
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
vp38_log(const char *event, const char *detail)
{
	char line[VP38_LINE_MAX];
	int n = snprintf(line, sizeof(line), "%s[%d]: %s: %s\n",
	    VP38_PREFIX, (int)getpid(), event ? event : "?", detail ? detail : "");
	if (n <= 0) return;
	if ((size_t)n >= sizeof(line)) {
		line[sizeof(line) - 2] = '\n';
		line[sizeof(line) - 1] = '\0';
		n = (int)sizeof(line) - 1;
	}
	pthread_mutex_lock(&g_log_lock);
	if (g_log_fd < 0) vp38_log_open();
	if (g_log_fd >= 0) (void)write(g_log_fd, line, (size_t)n);
	(void)write(STDERR_FILENO, line, (size_t)n);
	pthread_mutex_unlock(&g_log_lock);
}

static id
vp38_get(id obj, SEL sel)
{
	if (obj == nil || ![obj respondsToSelector:sel]) return nil;
	return ((id (*)(id, SEL))objc_msgSend)(obj, sel);
}

static const char *
vp38_utf8(id obj, SEL sel)
{
	id s = vp38_get(obj, sel);
	return (s != nil && [s isKindOfClass:[NSString class]]) ? [(NSString *)s UTF8String] : NULL;
}

static bool
vp38_cfstr_utf8(CFStringRef s, char *out, size_t size)
{
	return s != NULL && size > 0 && CFGetTypeID(s) == CFStringGetTypeID() &&
	    CFStringGetCString(s, out, (CFIndex)size, kCFStringEncodingUTF8);
}

/* =========================================================================
 * arm64e PAC-safe MGGetBoolAnswer prologue patch
 * ========================================================================= */

static bool
our_MGGetBoolAnswer(CFStringRef key)
{
	char name[VP38_KEY_MAX];
	bool answer = false;
	const char *why = NULL;

	if (vp38_cfstr_utf8(key, name, sizeof(name)) &&
	    vp38_mg_resolve(cached_bootargs, name, g_cell27, &answer, &why)) {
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
vp38_install_mg_patch(void)
{
	if (g_mg_patched || MGCopyAnswerWithError == NULL) return;
	void *sym = dlsym(RTLD_DEFAULT, "MGGetBoolAnswer");
	if (sym == NULL) return;

	uintptr_t where = (uintptr_t)VP38_STRIP_FN(sym);
	uintptr_t own_page = (uintptr_t)VP38_STRIP_FN(&vp38_install_mg_patch) & ~(uintptr_t)(vm_page_size - 1);
	if ((where & ~(uintptr_t)(vm_page_size - 1)) == own_page) {
		vp38_log("mg27", "GUARD: target shares own __TEXT page; refusing");
		return;
	}
	struct vmg_prologue pro;
	const char *why = NULL;
	if (!vmg_decode((const uint32_t *)where, &pro, &why)) {
		vp38_log("mg27", why ? why : "decode refused");
		return;
	}
	uint32_t words[VMG_PATCH_WORDS];
	vmg_encode_branch((uint64_t)(uintptr_t)VP38_STRIP_FN(our_MGGetBoolAnswer), words);

	vm_address_t page = (vm_address_t)(where & ~(uintptr_t)(vm_page_size - 1));
	vm_size_t len = (vm_size_t)(((where + VMG_PATCH_BYTES + (uintptr_t)vm_page_size - 1) &
	    ~(uintptr_t)(vm_page_size - 1)) - page);
	kern_return_t kr = vm_protect(mach_task_self(), page, len, 0,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		vp38_log("mg27", "vm_protect RW|COPY failed");
		return;
	}
	memcpy((void *)where, words, VMG_PATCH_BYTES);
	kr = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	if (kr != KERN_SUCCESS) {
		memcpy((void *)where, pro.saved, VMG_PATCH_BYTES);
		(void)vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
		sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
		vp38_log("mg27", "vm_protect RX failed; restored");
		return;
	}
	sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
	g_mg_patched = 1;
	vp38_log("mg27", "MGGetBoolAnswer patched cleanly (PAC-safe)");
}

/* =========================================================================
 * Guarded CoreTelephony + PSGAboutDataSource swizzles (installed lock-free on main queue)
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
swizzled_about_loadSpecifiers_void(id self, SEL _cmd)
{
	typedef void (*Fn)(id, SEL);
	@try {
		((Fn)orig_about_load)(self, _cmd);
	} @catch (NSException *ex) {
		vp38_log("PSGAboutDataSource.loadSpecifiers(void)", [[ex reason] UTF8String]);
	}
}

static id
swizzled_about_loadSpecifiers_id(id self, SEL _cmd)
{
	typedef id (*Fn)(id, SEL);
	@try {
		return ((Fn)orig_about_load)(self, _cmd);
	} @catch (NSException *ex) {
		vp38_log("PSGAboutDataSource.loadSpecifiers(id)", [[ex reason] UTF8String]);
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
		vp38_log("PSGAboutDataSource._loadValues", [[ex reason] UTF8String]);
	}
}

static void
swizzled_about_viewDidLoad(id self, SEL _cmd)
{
	typedef void (*Fn)(id, SEL);
	@try {
		((Fn)orig_about_vdl)(self, _cmd);
	} @catch (NSException *ex) {
		vp38_log("PSGAboutController.viewDidLoad", [[ex reason] UTF8String]);
	}
}

/* Main-queue-only, lock-free, idempotent hook installer for dynamically loaded About/CT classes */
static void
vp38_install_dynamic_about_hooks_on_main(void)
{
	if (!g_about_fix) return;
	if (orig_sim_ctx == NULL) {
		Class c = objc_lookUpClass("PSSimStatusCache");
		Method m = c ? class_getInstanceMethod(c, @selector(subscriptionContexts)) : NULL;
		if (m != NULL) orig_sim_ctx = method_setImplementation(m, (IMP)swizzled_subscriptionContexts);
	}
	if (orig_mei_len == NULL) {
		Class c = objc_lookUpClass("PSUICoreTelephonySubscriberCache");
		Method m = c ? class_getInstanceMethod(c, @selector(mobileEquipmentInfoLength)) : NULL;
		if (m != NULL) orig_mei_len = method_setImplementation(m, (IMP)swizzled_mobileEquipmentInfoLength);
	}
	if (orig_about_load == NULL) {
		Class c = objc_lookUpClass("PSGAboutDataSource");
		Method m = c ? class_getInstanceMethod(c, @selector(loadSpecifiers)) : NULL;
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
		Method m = c ? class_getInstanceMethod(c, @selector(_loadValues)) : NULL;
		if (m != NULL) orig_about_values = method_setImplementation(m, (IMP)swizzled_about_loadValues);
	}
	if (orig_about_vdl == NULL) {
		Class c = objc_lookUpClass("PSGAboutController");
		Method m = c ? class_getInstanceMethod(c, @selector(viewDidLoad)) : NULL;
		if (m != NULL) orig_about_vdl = method_setImplementation(m, (IMP)swizzled_about_viewDidLoad);
	}
}

/* =========================================================================
 * Stage 2 native UITableViewDataSource backed by real live Darwin/iOS device facts
 * ========================================================================= */

@interface VayuAboutTableDataSource : NSObject
@property (nonatomic, strong) NSArray<NSDictionary<NSString *, NSString *> *> *rows;
@end

@implementation VayuAboutTableDataSource
- (NSInteger)numberOfSectionsInTableView:(id)tv { (void)tv; return 1; }
- (NSInteger)tableView:(id)tv numberOfRowsInSection:(NSInteger)sec { (void)tv; (void)sec; return (NSInteger)self.rows.count; }
- (id)tableView:(id)tv cellForRowAtIndexPath:(NSIndexPath *)ip
{
	(void)tv;
	Class cellCls = objc_lookUpClass("UITableViewCell");
	if (cellCls == Nil) return nil;
	/* UITableViewCellStyleValue1 = 1 */
	id cell = ((id (*)(id, SEL, NSInteger, id))objc_msgSend)([cellCls alloc],
	    sel_registerName("initWithStyle:reuseIdentifier:"), (NSInteger)1, @"VayuAboutCell");
	if (cell == nil) return nil;
	NSUInteger idx = (NSUInteger)((NSInteger (*)(id, SEL))objc_msgSend)(ip, sel_registerName("row"));
	if (idx < self.rows.count) {
		NSDictionary *row = self.rows[idx];
		id tl = vp38_get(cell, sel_registerName("textLabel"));
		id dl = vp38_get(cell, sel_registerName("detailTextLabel"));
		if (tl != nil) ((void (*)(id, SEL, id))objc_msgSend)(tl, sel_registerName("setText:"), row[@"k"]);
		if (dl != nil) ((void (*)(id, SEL, id))objc_msgSend)(dl, sel_registerName("setText:"), row[@"v"]);
	}
	/* UITableViewCellSelectionStyleNone = 0 */
	((void (*)(id, SEL, NSInteger))objc_msgSend)(cell, sel_registerName("setSelectionStyle:"), (NSInteger)0);
	return cell;
}
@end

static NSString *
vp38_sysctl_str(const char *name)
{
	char buf[256] = "";
	size_t len = sizeof(buf) - 1;
	if (sysctlbyname(name, buf, &len, NULL, 0) == 0 && buf[0] != '\0') {
		return [NSString stringWithUTF8String:buf];
	}
	return nil;
}

static NSString *
vp38_mg_str(CFStringRef key)
{
	if (MGCopyAnswer == NULL) return nil;
	CFTypeRef v = MGCopyAnswer(key);
	if (v == NULL) return nil;
	NSString *out = nil;
	if (CFGetTypeID(v) == CFStringGetTypeID()) {
		out = [(__bridge NSString *)v copy];
	}
	CFRelease(v);
	return out;
}

static NSString *
vp38_wifi_mac(void)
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

static NSArray<NSDictionary<NSString *, NSString *> *> *
vp38_collect_real_about_rows(BOOL is_ru)
{
	NSMutableArray *rows = [NSMutableArray array];
	void (^add)(NSString *, NSString *) = ^(NSString *k, NSString *v) {
		if (v != nil && v.length > 0 && rows.count < VP38_ROWS_MAX) {
			[rows addObject:@{ @"k": k, @"v": v }];
		}
	};

	NSString *devName = nil;
	Class uiDevCls = objc_lookUpClass("UIDevice");
	if (uiDevCls != Nil) {
		id dev = vp38_get((id)uiDevCls, sel_registerName("currentDevice"));
		devName = vp38_get(dev, sel_registerName("name"));
	}
	if (devName == nil) devName = vp38_sysctl_str("kern.hostname");
	add(is_ru ? @"Имя" : @"Name", devName);

	NSDictionary *sv = [NSDictionary dictionaryWithContentsOfFile:
	    @"/System/Library/CoreServices/SystemVersion.plist"];
	NSString *prodVer = sv[@"ProductVersion"];
	NSString *buildVer = sv[@"ProductBuildVersion"];
	if (prodVer != nil && buildVer != nil) {
		add(is_ru ? @"Версия iOS" : @"iOS Version",
		    [NSString stringWithFormat:@"%@ (%@)", prodVer, buildVer]);
	} else if (prodVer != nil) {
		add(is_ru ? @"Версия iOS" : @"iOS Version", prodVer);
	}

	NSString *mkt = vp38_mg_str(CFSTR("MarketingName"));
	NSString *mach = vp38_sysctl_str("hw.machine");
	add(is_ru ? @"Название модели" : @"Model Name", mkt ?: mach);
	add(is_ru ? @"Номер модели" : @"Model Number", vp38_mg_str(CFSTR("ModelNumber")) ?: mach);

	struct statfs sfs;
	if (statfs("/private/var", &sfs) == 0 || statfs("/", &sfs) == 0) {
		char cap[32], avail[32];
		uint64_t total = (uint64_t)sfs.f_blocks * (uint64_t)sfs.f_bsize;
		uint64_t freeb = (uint64_t)sfs.f_bavail * (uint64_t)sfs.f_bsize;
		if (total > 0 && vp38_format_gb(total, cap, sizeof(cap)) > 0) {
			add(is_ru ? @"Емкость" : @"Capacity", [NSString stringWithUTF8String:cap]);
		}
		if (vp38_format_gb(freeb, avail, sizeof(avail)) > 0) {
			add(is_ru ? @"Доступно" : @"Available", [NSString stringWithUTF8String:avail]);
		}
	}

	uint64_t memsize = 0;
	size_t mlen = sizeof(memsize);
	if (sysctlbyname("hw.memsize", &memsize, &mlen, NULL, 0) == 0 && memsize > 0) {
		char ram[32];
		if (vp38_format_gib(memsize, ram, sizeof(ram)) > 0) {
			add(is_ru ? @"Память" : @"Memory", [NSString stringWithUTF8String:ram]);
		}
	}

	add(is_ru ? @"Адрес Wi-Fi" : @"Wi-Fi Address", vp38_wifi_mac());
	add(@"Bluetooth", vp38_mg_str(CFSTR("BluetoothAddress")));
	add(is_ru ? @"Ядро" : @"Kernel", vp38_sysctl_str("kern.osversion"));
	return rows;
}

static BOOL
vp38_populate_inset_table(id vc, BOOL is_ru)
{
	Class tvCls = objc_lookUpClass("UITableView");
	if (vc == nil || tvCls == Nil) return NO;
	id view = vp38_get(vc, sel_registerName("view"));
	if (view == nil) return NO;

	NSArray *rows = vp38_collect_real_about_rows(is_ru);
	if (!vp38_table_population_ok((int)rows.count, 0, 0)) return NO;

	VayuAboutTableDataSource *ds = [[VayuAboutTableDataSource alloc] init];
	ds.rows = rows;
	objc_setAssociatedObject(vc, @selector(vp38_populate_inset_table), ds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

	struct CGRect { double x, y, w, h; } bounds;
	bounds = ((struct CGRect (*)(id, SEL))objc_msgSend)(view, sel_registerName("bounds"));
	/* UITableViewStyleInsetGrouped = 2 */
	id tv = ((id (*)(id, SEL, struct CGRect, NSInteger))objc_msgSend)([tvCls alloc],
	    sel_registerName("initWithFrame:style:"), bounds, (NSInteger)2);
	if (tv == nil) return NO;
	/* UIViewAutoresizingFlexibleWidth (2) | UIViewAutoresizingFlexibleHeight (16) = 18 */
	((void (*)(id, SEL, NSUInteger))objc_msgSend)(tv, sel_registerName("setAutoresizingMask:"), (NSUInteger)18);
	((void (*)(id, SEL, id))objc_msgSend)(tv, sel_registerName("setDataSource:"), ds);
	((void (*)(id, SEL, id))objc_msgSend)(view, sel_registerName("addSubview:"), tv);
	((void (*)(id, SEL))objc_msgSend)(tv, sel_registerName("reloadData"));

	NSString *title = is_ru ? @"Об этом устройстве" : @"About";
	((void (*)(id, SEL, id))objc_msgSend)(vc, sel_registerName("setTitle:"), title);
	vp38_log("about-populate", "native UITableViewStyleInsetGrouped populated with real device facts");
	return YES;
}

/* =========================================================================
 * View inspection + Stage 1 native PSGAboutController loader
 * ========================================================================= */

static void
vp38_walk_view(id view, unsigned depth, unsigned *table_rows, unsigned *non_empty_labels, unsigned *nodes)
{
	if (view == nil || depth > 8 || *nodes >= 512) return;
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
	} else if (cls != NULL && strstr(cls, "Label") != NULL) {
		const char *t = vp38_utf8(view, sel_registerName("text"));
		if (t != NULL && t[0] != '\0') (*non_empty_labels)++;
	}
	NSArray *subs = (NSArray *)vp38_get(view, sel_registerName("subviews"));
	for (id sub in subs) {
		vp38_walk_view(sub, depth + 1, table_rows, non_empty_labels, nodes);
	}
}

static NSString *
vp38_ps_datasource_key(void)
{
	NSString * __unsafe_unretained *sym =
	    (NSString * __unsafe_unretained *)dlsym(RTLD_DEFAULT, "PSDataSourceClassKey");
	if (sym != NULL && *sym != nil) {
		return *sym;
	}
	return @"dataSourceClass";	/* Apple's real Preferences.framework key (NOT @"PSDataSourceClassKey"!) */
}

static id
vp38_try_make_native_about_vc(id nav, id parent)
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
		vp38_log("about-native", "PSGAboutController class unavailable");
		return nil;
	}
	vp38_install_dynamic_about_hooks_on_main();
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
			/* NSInteger (64-bit) for PSCellType on arm64/arm64e! */
			id spec = ((id (*)(id, SEL, id, id, SEL, SEL, Class, NSInteger, Class))objc_msgSend)(
			    (id)specCls,
			    sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
			    @"About", nil, (SEL)NULL, (SEL)NULL, cls, (NSInteger)0, Nil);
			if (spec != nil && [spec respondsToSelector:sel_registerName("setProperty:forKey:")]) {
				((void (*)(id, SEL, id, id))objc_msgSend)(spec,
				    sel_registerName("setProperty:forKey:"), @"PSGAboutDataSource",
				    vp38_ps_datasource_key());
				((void (*)(id, SEL, id, id))objc_msgSend)(spec,
				    sel_registerName("setProperty:forKey:"), @"ABOUT", @"id");
				if ([vc respondsToSelector:sel_registerName("setSpecifier:")]) {
					((void (*)(id, SEL, id))objc_msgSend)(vc,
					    sel_registerName("setSpecifier:"), spec);
				}
			}
		}
	} @catch (NSException *ex) {
		vp38_log("about-native.init", [[ex reason] UTF8String]);
		return nil;
	}
	return vc;
}

static void vp38_schedule_recheck(id nav, id watched_vc, int delay_ms);

static void
vp38_run_recheck(id nav, id watched_vc)
{
	if (!g_native_push || nav == nil || watched_vc == nil) return;
	id top = vp38_get(nav, sel_registerName("topViewController"));
	if (top != watched_vc) return;

	NSArray *stack = (NSArray *)vp38_get(nav, sel_registerName("viewControllers"));
	unsigned depth = stack ? (unsigned)stack.count : 0;
	id parent = (depth >= 2) ? stack[depth - 2] : nil;

	struct vp38_observation o;
	memset(&o, 0, sizeof(o));
	const char *cls = object_getClassName(top);
	const char *t1 = vp38_utf8(top, sel_registerName("title"));
	const char *t2 = vp38_utf8(vp38_get(top, sel_registerName("navigationItem")), sel_registerName("title"));
	const char *pt1 = vp38_utf8(parent, sel_registerName("title"));
	const char *pt2 = vp38_utf8(vp38_get(parent, sel_registerName("navigationItem")), sel_registerName("title"));
	const char *pcls = parent ? object_getClassName(parent) : NULL;

	o.native_push_on = g_native_push;
	o.is_hosting = vp38_class_is_swiftui_hosting(cls);
	o.is_exhost = vp38_class_is_exhost(cls);
	o.is_about_class = vp38_class_is_about_like(cls);
	o.title_is_about = vp38_title_is_about(t1) || vp38_title_is_about(t2);
	o.title_is_other_nonempty = !o.title_is_about &&
	    ((t1 != NULL && t1[0] != '\0') || (t2 != NULL && t2[0] != '\0'));
	o.parent_is_general = vp38_title_is_general(pt1) || vp38_title_is_general(pt2) ||
	    vp38_class_is_general_like(pcls);
	o.general_loaded = g_general_loaded;
	o.depth_after = depth;

	uint8_t st = vp38_vc_stage_get(&g_vc_ring, (uintptr_t)(__bridge void *)top);
	o.native_tried_for_vc = (st >= 1);
	o.populated_for_vc = (st >= 2);

	id view = vp38_get(top, sel_registerName("viewIfLoaded"));
	if (view == nil) view = vp38_get(top, sel_registerName("view"));
	if (view != nil) {
		NSArray *subs = (NSArray *)vp38_get(view, sel_registerName("subviews"));
		o.subviews = subs ? (unsigned)subs.count : 0;
		unsigned nodes = 0;
		vp38_walk_view(view, 0, &o.table_rows, &o.non_empty_labels, &nodes);
	}

	enum vp38_push_action act = vp38_recheck_decide(&o);
	BOOL is_ru = (pt1 && strstr(pt1, "\xD0\x9E") != NULL) ||
	    (t1 && strstr(t1, "\xD0\x9E") != NULL) ||
	    [[[NSLocale preferredLanguages] firstObject] hasPrefix:@"ru"];

	if (act == VP38_ACT_NATIVE_FIRST) {
		vp38_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)top, 1);
		id native_vc = vp38_try_make_native_about_vc(nav, parent);
		if (native_vc != nil && stack != nil && stack.count >= 2 && stack.lastObject == top) {
			NSMutableArray *next = [NSMutableArray arrayWithArray:stack];
			[next removeLastObject];
			[next addObject:native_vc];
			vp38_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)native_vc, 1);
			if (orig_nav_set != NULL) {
				((void (*)(id, SEL, id, BOOL))orig_nav_set)(
				    nav, sel_registerName("setViewControllers:animated:"), next, NO);
			}
			vp38_log("about-native", "swapped blank host for PSGAboutController; verifying in 600ms");
			vp38_schedule_recheck(nav, native_vc, VP38_RECHECK_MS);
			return;
		}
		/* Native bundle unavailable -> fall through to real-facts table */
		if (vp38_populate_inset_table(top, is_ru)) {
			vp38_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)top, 2);
		}
	} else if (act == VP38_ACT_POPULATE) {
		if (vp38_populate_inset_table(top, is_ru)) {
			vp38_vc_stage_set(&g_vc_ring, (uintptr_t)(__bridge void *)top, 2);
		}
	}
}

static void
vp38_schedule_recheck(id nav, id watched_vc, int delay_ms)
{
	__weak id wnav = nav;
	__weak id wvc = watched_vc;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ms * NSEC_PER_MSEC),
	    dispatch_get_main_queue(), ^{
		id snav = wnav;
		id svc = wvc;
		if (snav != nil && svc != nil) {
			@try {
				vp38_run_recheck(snav, svc);
			} @catch (NSException *ex) {
				vp38_log("about-recheck.ex", [[ex reason] UTF8String]);
			}
		}
	});
}

static void
vp38_maybe_watch_push(id nav, id vc, unsigned depth_after, id parent)
{
	if (!g_native_push || nav == nil || vc == nil) return;
	struct vp38_observation o;
	memset(&o, 0, sizeof(o));
	const char *cls = object_getClassName(vc);
	const char *t1 = vp38_utf8(vc, sel_registerName("title"));
	const char *t2 = vp38_utf8(vp38_get(vc, sel_registerName("navigationItem")), sel_registerName("title"));
	const char *pt1 = vp38_utf8(parent, sel_registerName("title"));
	const char *pt2 = vp38_utf8(vp38_get(parent, sel_registerName("navigationItem")), sel_registerName("title"));
	const char *pcls = parent ? object_getClassName(parent) : NULL;

	o.native_push_on = g_native_push;
	o.is_hosting = vp38_class_is_swiftui_hosting(cls);
	o.is_exhost = vp38_class_is_exhost(cls);
	o.is_about_class = vp38_class_is_about_like(cls);
	o.title_is_about = vp38_title_is_about(t1) || vp38_title_is_about(t2);
	o.title_is_other_nonempty = !o.title_is_about &&
	    ((t1 != NULL && t1[0] != '\0') || (t2 != NULL && t2[0] != '\0'));
	o.parent_is_general = vp38_title_is_general(pt1) || vp38_title_is_general(pt2) ||
	    vp38_class_is_general_like(pcls);
	o.general_loaded = g_general_loaded;
	o.depth_after = depth_after;
	o.populated_for_vc = (vp38_vc_stage_get(&g_vc_ring, (uintptr_t)(__bridge void *)vc) >= 2);

	/* NEVER call [vc view] here! Only decide WATCH. */
	if (vp38_push_decide(&o) == VP38_ACT_WATCH) {
		vp38_schedule_recheck(nav, vc, VP38_RECHECK_MS);
	}
}

static void
swizzled_nav_pushViewController(id self, SEL _cmd, id vc, BOOL animated)
{
	typedef void (*Fn)(id, SEL, id, BOOL);
	id parent = nil;
	unsigned depth_after = 0;
	int outer = vp38_reentry_enter(&tl_in_nav_hook);

	if (outer && g_native_push && vc != nil) {
		NSArray *stack = (NSArray *)vp38_get(self, sel_registerName("viewControllers"));
		depth_after = (stack ? (unsigned)stack.count : 0u) + 1u;
		parent = stack.lastObject;
	}
	((Fn)orig_nav_push)(self, _cmd, vc, animated);
	if (outer) {
		if (g_native_push && vc != nil) {
			vp38_maybe_watch_push(self, vc, depth_after, parent);
		}
		vp38_reentry_leave(&tl_in_nav_hook);
	}
}

static void
swizzled_nav_setViewControllers(id self, SEL _cmd, id list, BOOL animated)
{
	typedef void (*Fn)(id, SEL, id, BOOL);
	id last = nil, parent = nil;
	unsigned depth_after = 0;
	int outer = vp38_reentry_enter(&tl_in_nav_hook);

	if (outer && g_native_push && [list isKindOfClass:[NSArray class]]) {
		NSArray *arr = (NSArray *)list;
		depth_after = (unsigned)arr.count;
		last = arr.lastObject;
		parent = depth_after >= 2 ? arr[depth_after - 2] : nil;
	}
	((Fn)orig_nav_set)(self, _cmd, list, animated);
	if (outer) {
		if (g_native_push && last != nil) {
			vp38_maybe_watch_push(self, last, depth_after, parent);
		}
		vp38_reentry_leave(&tl_in_nav_hook);
	}
}

static void
vp38_install_nav_hooks_on_main(void)
{
	Class navCls = objc_lookUpClass("UINavigationController");
	if (navCls == Nil) return;
	if (orig_nav_push == NULL) {
		Method m = class_getInstanceMethod(navCls, sel_registerName("pushViewController:animated:"));
		if (m != NULL) orig_nav_push = method_setImplementation(m, (IMP)swizzled_nav_pushViewController);
	}
	if (orig_nav_set == NULL) {
		Method m = class_getInstanceMethod(navCls, sel_registerName("setViewControllers:animated:"));
		if (m != NULL) orig_nav_set = method_setImplementation(m, (IMP)swizzled_nav_setViewControllers);
	}
}

__attribute__((constructor))
static void
vayu_prefs27_f38_start(void)
{
	size_t size = sizeof(cached_bootargs) - 1;
	memset(cached_bootargs, 0, sizeof(cached_bootargs));
	if (sysctlbyname("kern.bootargs", cached_bootargs, &size, NULL, 0) != 0) {
		cached_bootargs[0] = '\0';
		return;
	}
	cached_bootargs[sizeof(cached_bootargs) - 1] = '\0';

	g_mg_patch = vp38_mg_patch_on(cached_bootargs);
	g_on = vp38_gate(cached_bootargs);
	g_about_fix = vp38_about_fix_on(cached_bootargs);
	g_native_push = vp38_native_push_on(cached_bootargs);
	g_cell27 = vp38_cell27_on(cached_bootargs);

	if (g_mg_patch) {
		vp38_install_mg_patch();
	}
	if (!g_on) {
		return;	/* strictly inert unless vayu_i27_f38=1 vayu_prefs27_f38=1 */
	}
	vp38_log("ctor", "armed (lock-free, no NSBundle swizzle, PAC-safe)");
	dispatch_async(dispatch_get_main_queue(), ^{
		vp38_install_nav_hooks_on_main();
		vp38_install_dynamic_about_hooks_on_main();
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
		vp38_install_dynamic_about_hooks_on_main();
	}];
}
