/*
 * libhakios-prefs27.dylib (f32) -- Universal arm64+arm64e.v1 Settings shim for iOS 27.
 *
 * f32 builds on f31b and changes nothing it proved on vayu. What f31b did on that phone is
 * kept word for word: the ARM64e prologue patch on MGGetBoolAnswer (with its dladdr and own_page
 * guard, vayu_about27_mg_patch=1), the PSSimStatusCache.subscriptionContexts and
 * PSUICoreTelephonySubscriberCache.mobileEquipmentInfoLength swizzles, the
 * PSGAboutDataSource/PSGAboutController @try/@catch, the NSBundle loadAndReturnError:/load/
 * +bundleWithPath: hooks, the unfiltered unique UIViewController.viewDidLoad log and the
 * bootstrap_look_up miss log. It worked: 0 crashes, Cellular gone, Settings and General clean.
 *
 * What f32 adds is the answer to the one thing that run could not see. Tapping About pushed a
 * blank white SwiftUI page with a back button, AboutSettings.bundle was never loaded, no
 * table-style view controller ever got a viewDidLoad, and the log stopped at "32 of 32"
 * MobileGestalt keys -- three separate blind spots, all of them f31b's:
 *
 *  1. Swift's Bundle(url:) and the Settings framework's plugin loading call +[NSBundle
 *     bundleWithURL:], which f31b did not hook. GeneralSettingsUI resolves the About pane through
 *     Settings.PluginLocation ("SS10bundleName______8locationt So8NSBundleC8SettingsE14Plugin
 *     LocationV" in its __swift5_typeref, and the strings "bundleName location" and
 *     "Bundle '%{public}s' in location '%{public}s' does not exist, should apply '%{public}s'
 *     visibility"), so the lookup that decides whether About exists at all walked past us.
 *     f32 logs every Settings/General/About/PreferenceBundles URL it is given.
 *
 *  2. The push itself. SwiftUI's NavigationStack on iOS 27 drives a
 *     _TtGC7SwiftUI32NavigationStackHostingController, and its pushes arrive through
 *     -pushViewController:animated: and -setViewControllers:animated: -- neither of which f31b
 *     hooked, which is why "no new viewDidLoad" was all the run could say about a page that was
 *     definitely being presented. f32 logs the pushed class, its title, its navigationItem's
 *     title, its children and its view's subview/table/label counts, and logs which navigation
 *     controller class did it.
 *
 *  3. The MobileGestalt keys asked after the tap. f31b stopped at 32 unique keys and the run had
 *     already used all 32 before General was even drawn, so every key About asked was invisible
 *     (the two "no-service: com.apple.fairplayd..." lines right after GeneralSettingsUI loaded
 *     are libMobileGestalt's own lookup, made while answering a key -- which means a key was
 *     asked at exactly that moment, and f32 will name it). MG_KEYS_MAX is now 64.
 *
 * And then, opt-in and default off, vayu_about27_native_push=1 does something about it: when a
 * push is a blank About hosting controller -- GeneralSettingsUI loaded, AboutSettings.bundle not
 * loaded, a stack at least General -> About deep, a title that says About or a SwiftUI host whose
 * view holds no table, no scroll view and no text -- it loads
 * /System/Library/PreferenceBundles/AboutSettings.bundle, instantiates PSGAboutController (the
 * bundle's own NSPrincipalClass), gives it the rootController/parentController/specifier a
 * Preferences.framework PSListController expects, and replaces the blank controller on the stack
 * with it. Every step of that is inside @try/@catch and every decision it makes is in
 * vayu_prefs27_f32_logic.h, which test_f32_prefs_bt.c exercises on the host: the one thing this
 * file must never do is crash Settings.
 *
 * BOOT ARGUMENTS -- all default off, read once from kern.bootargs into char args[8192]:
 *
 *   vayu_prefs27=1                  the shim itself; nothing below happens without it
 *   vayu_about27_fix=1              the About panes' exceptions and the f32 diagnostics. Needs
 *                                   the gate; when the gate is set and this is absent it stays
 *                                   on, which is exactly what f31b ran as about=1. =0 turns it
 *                                   off.
 *   vayu_about27_mg_patch=1         the MGGetBoolAnswer prologue patch, independent of the gate
 *                                   (it answers a different question, and a run with only this
 *                                   one is what told f31 that the interpose was not being called)
 *   vayu_about27_native_push=1      replace a blank About host with PSGAboutController; needs the
 *                                   about fix on as well
 *   vayu_cell27=1                   pretend this phone has a line
 *   vayu_prefs27_backoff=1          sleep in the bootstrap_look_up hook on a repeated miss
 *   vayu_bool_<MGGetBoolAnswer key>=0|1   answer one key from the boot arguments
 *
 * The f31b run's own line, for comparison (com.vayu.prefs27=... vayu_prefs27=1
 * vayu_about27_fix=1 vayu_about27_mg_patch=1, no cell27):
 *   ctor: prefs27: f32 sysctl_rc=0 errno=0 len=3859 on=1 about=1 cell27=0 native=0 keys=64 ...
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_mg27_prologue.h"
/* f32: the successor of f31b's vayu_prefs27_logic.h -- the same vp27_* API, plus vp32_* */
#include "vayu_prefs27_f32_logic.h"

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <pthread.h>
#include <ptrauth.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>

/*
 * (Nothing here imports UIKit. f31b did not, and neither does f32: every view controller and view
 * is an id, every private selector goes through objc_msgSend, and the library keeps no link
 * dependency on a framework it only ever talks to dynamically -- which matters because this dylib
 * also lands in processes that have no UIKit at all.)
 */
extern CFTypeRef MGCopyAnswer(CFStringRef key);
extern bool MGGetBoolAnswer(CFStringRef key);
/*
 * (the lookup both MGCopyAnswer and MGGetBoolAnswer are made of -- 24B119: the key in the global
 * cache, MGGetBoolAnswer's answer being whether that is kCFBooleanTrue. Weak: a process without
 * MobileGestalt leaves the patch alone rather than dying in it.)
 */
extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unused, int *error)
    __attribute__((weak_import));
extern kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char *service,
    mach_port_t *port);
extern kern_return_t bootstrap_look_up2(mach_port_t bootstrap, const char *service,
    mach_port_t *port, pid_t target_pid, uint8_t flags);
extern const char *getprogname(void);

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static int decided;
static int on;
static int backoff_on;
static int about_fix_on;
static int cell27_on;
static char cached_bootargs[VP27_BOOTARGS_MAX];
static int log_fd = -1;
static char log_path_used[256];
static struct vp27_seen seen_keys;
static struct vp27_seen seen_services;
static struct vp27_seen seen_uivc;
static struct vp27_seen seen_bundles;
static struct vp27_seen seen_navcls;
static char tag[64];
/* f31: the prologue patch and the keys it saw (f32: 64 of them, not 32) */
static int mg_patch_on;
static int mg_patched;
#define MG_KEYS_MAX	VP27_MG_KEYS_MAX
_Static_assert(MG_KEYS_MAX == 64, "f32 logs the first 64 MGGetBoolAnswer keys");
static struct vp32_keystore mg_keystore;
/* f32: the About push */
static int native_push_on;

static void
try_open_log_path(const char *path)
{
	if (log_fd >= 0 || path == NULL || *path == 0) {
		return;
	}
	int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (fd >= 0) {
		log_fd = fd;
		snprintf(log_path_used, sizeof(log_path_used), "%s", path);
	}
}

static void
open_log(void)
{
	const char *name = getprogname();
	snprintf(tag, sizeof(tag), "%s[%d]", name != NULL ? name : "prefs", (int)getpid());
	try_open_log_path("/private/var/mobile/Library/Preferences/vayu-prefs27.log");
	try_open_log_path("/private/var/mobile/Library/Logs/vayu-prefs27.log");
	try_open_log_path("/tmp/vayu-prefs27.log");
	try_open_log_path("/private/var/tmp/vayu-prefs27.log");
	const char *tmp = getenv("TMPDIR");
	if (log_fd < 0 && tmp != NULL && *tmp != 0) {
		char buf[256];
		snprintf(buf, sizeof(buf), "%s/vayu-prefs27.log", tmp);
		try_open_log_path(buf);
	}
	const char *home = getenv("HOME");
	if (log_fd < 0 && home != NULL && *home != 0) {
		char buf[256];
		snprintf(buf, sizeof(buf), "%s/tmp/vayu-prefs27.log", home);
		try_open_log_path(buf);
		snprintf(buf, sizeof(buf), "%s/Library/Preferences/vayu-prefs27.log", home);
		try_open_log_path(buf);
	}
}

static void
write_line_raw(const char *line, int len)
{
	if (len <= 0) {
		return;
	}
	if (log_fd >= 0) {
		(void)write(log_fd, line, (size_t)len);
	}
	(void)write(STDERR_FILENO, line, (size_t)len);
}

static void
say_always(const char *event, const char *key, const char *detail)
{
	char line[VP27_LINE_MAX];
	int length;

	pthread_mutex_lock(&state_lock);
	if (log_fd < 0) {
		open_log();
	}
	length = vp27_line(line, sizeof(line), tag[0] ? tag : "prefs", event, key, detail);
	write_line_raw(line, length);
	pthread_mutex_unlock(&state_lock);
}

static void
say(const char *event, const char *key, const char *detail)
{
	struct vp27_seen *table = NULL;
	char line[VP27_LINE_MAX];
	int length;

	if (strcmp(event, "no-service") == 0) {
		table = &seen_services;
	} else if (strcmp(event, "uivc") == 0) {
		table = &seen_uivc;
	} else if (strcmp(event, "bundle-path") == 0 || strcmp(event, "bundle-url") == 0) {
		table = &seen_bundles;
	} else if (strcmp(event, "nav-class") == 0) {
		table = &seen_navcls;
	} else if (strcmp(event, "absent-boolean") == 0 || strcmp(event, "present-boolean") == 0 ||
	    strcmp(event, "missing-key") == 0 || strcmp(event, "missing-identity") == 0 ||
	    strcmp(event, "bool-override") == 0 || strcmp(event, "objc-swizzle") == 0 ||
	    strcmp(event, "mg27-answer") == 0) {
		table = &seen_keys;
	}

	pthread_mutex_lock(&state_lock);
	if (table != NULL && !vp27_seen_take(table, key)) {
		pthread_mutex_unlock(&state_lock);
		return;
	}
	length = vp27_line(line, sizeof(line), tag[0] ? tag : "prefs", event, key, detail);
	write_line_raw(line, length);
	pthread_mutex_unlock(&state_lock);
}

static int
enabled(void)
{
	char args[8192];	/* (the boot arguments: 8192, as every version of this shim has used) */
	size_t size = sizeof(args);
	int rc;
	int saved_errno = 0;

	if (__atomic_load_n(&decided, __ATOMIC_ACQUIRE)) {
		return on;
	}
	_Static_assert(sizeof(args) == VP27_BOOTARGS_MAX, "the boot arguments buffer is 8192");
	pthread_mutex_lock(&state_lock);
	if (decided) {
		pthread_mutex_unlock(&state_lock);
		return on;
	}
	open_log();
	memset(args, 0, sizeof(args));
	rc = sysctlbyname("kern.bootargs", args, &size, NULL, 0);
	if (rc != 0) {
		saved_errno = errno;
	} else if (size > 0) {
		args[sizeof(args) - 1] = 0;
		memcpy(cached_bootargs, args, sizeof(cached_bootargs));
		on = vp27_gate(args);
		if (on) {
			backoff_on = vp27_backoff_on(args);
			about_fix_on = vp27_about_fix_on(args);
			cell27_on = vp27_cell27_on(args);
			native_push_on = vp32_native_push_on(args);
		}
	}
	__atomic_store_n(&decided, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&state_lock);

	char msg[300];
	snprintf(msg, sizeof(msg),
	    "f32 sysctl_rc=%d errno=%d len=%zu on=%d about=%d cell27=%d native=%d keys=%d log=%s",
	    rc, saved_errno, size, on, about_fix_on, cell27_on, native_push_on, MG_KEYS_MAX,
	    log_path_used[0] ? log_path_used : "none");
	say_always("ctor", "prefs27", msg);
	return on;
}

static void
vayu_lookup_backoff(const char *service)
{
	static __thread char last[128];
	static __thread unsigned streak;

	if (!backoff_on || service == NULL || *service == 0) {
		return;
	}
	if (strcmp(last, service) != 0) {
		snprintf(last, sizeof(last), "%s", service);
		streak = 1;
		return;
	}
	if (++streak <= 8 || pthread_main_np()) {
		return;
	}
	usleep(5000);
}

static int
key_text(CFStringRef key, char *out, size_t size)
{
	return key != NULL && size > 0 &&
	    CFStringGetCString(key, out, (CFIndex)size, kCFStringEncodingUTF8);
}

/* the keys the patched function has seen so far, for a log line (state_lock, briefly) */
static int
mg_key_count(void)
{
	int n;

	pthread_mutex_lock(&state_lock);
	n = vp32_keystore_count(&mg_keystore);
	pthread_mutex_unlock(&state_lock);
	return n;
}

static CFTypeRef
vayu_copy_answer(CFStringRef key)
{
	char name[VP27_KEY_MAX];
	CFTypeRef value;
	const char *why = NULL;

	value = MGCopyAnswer(key);
	if (value != NULL || !enabled()) {
		return value;
	}
	if (!key_text(key, name, sizeof(name))) {
		return value;
	}
	/* (f32: the "has a line" state is passed in, not read from a static here) */
	enum vp27_answer ans = vp27_answer_for(name, cell27_on != 0, &why);
	if (ans == VP27_ANSWER_FALSE) {
		say("absent-boolean", name, why);
		return CFRetain(kCFBooleanFalse);
	}
	if (ans == VP27_ANSWER_TRUE) {
		say("present-boolean", name, why);
		return CFRetain(kCFBooleanTrue);
	}
	return value;
}

/*
 * f30's interposed answer, kept although nothing calls it any more: f31b moved the answer to the
 * prologue patch (the interpose never ran in the shared cache), and this is what a rollback to
 * __DATA,__interpose would put back. Marked unused so that a -Wall build stays quiet about it.
 */
__attribute__((unused)) static bool
vayu_get_bool_answer(CFStringRef key)
{
	char name[VP27_KEY_MAX];
	int over = 0;
	const char *why = NULL;

	if (enabled() && key_text(key, name, sizeof(name)) &&
	    vp27_bool_override(cached_bootargs, name, &over, &why)) {
		say("bool-override", name, why);
		return over != 0;
	}
	return MGGetBoolAnswer(key);
}

/* =========================================================================
 * f31: the ARM64/arm64e prologue patch on MGGetBoolAnswer (vayu_about27_mg_patch=1)
 * ========================================================================= */

/*
 * Why a patch at all. About's questions to MobileGestalt come from code in the dyld shared cache,
 * bound to libMobileGestalt directly, where __DATA,__interpose never reaches -- the interposed
 * MGGetBoolAnswer above was never called in the f29 run (105706). What is left is the function's own
 * entry: its first 16 bytes are made to branch here (vayu_mg27_prologue.h encodes the branch and
 * decides whether those words are a prologue a compiler makes, keeping them for the rollback).
 *
 * The answers. What About needs to draw a battery is yes; on this phone, which has no line, the two
 * keys that would have a pane draw a cellular one are no; and everything else goes to
 * MGCopyAnswerWithError(key, NULL, NULL) -- the lookup MGGetBoolAnswer itself is made of, its answer
 * being whether that is kCFBooleanTrue -- so a key this file does not know is answered exactly as
 * MobileGestalt answers it, and the first 64 of them are logged once each.
 *
 * The write. The page is made writable with VM_PROT_COPY: a private copy of the shared cache's page
 * for this process alone, nothing of another process's. The other threads are stopped across it --
 * 16 bytes of instructions are not written atomically, and a thread in the middle of them would run
 * half a prologue -- then the page is executable again and the instruction cache invalidated. A page
 * that will not turn writable, a prologue that is not one of the shapes the decoder knows, or a
 * re-protect that fails, and the four words are back as they were: the function is left alone, and
 * the log says which.
 */

static int mg_wanted(void);
static void mg_install(void);
static bool our_MGGetBoolAnswer(CFStringRef key);

/* the first 64 unique keys asked of the patched function, each logged once (f32: was 32) */
static void
mg_note_key(const char *name)
{
	char detail[96];
	int fresh;
	int n;

	if (name == NULL || *name == 0) {
		return;
	}
	pthread_mutex_lock(&state_lock);
	fresh = vp32_keystore_note(&mg_keystore, name);
	n = vp32_keystore_count(&mg_keystore);
	pthread_mutex_unlock(&state_lock);
	if (fresh) {
		snprintf(detail, sizeof(detail), "asked, answered by MobileGestalt (%d of %d)", n,
		    MG_KEYS_MAX);
		say("mg27-key", name, detail);
	}
}

/*
 * What MGGetBoolAnswer is made to be. The boot arguments' own overrides (vp27_bool_override(), f30's
 * way of answering a key by name) are honoured first, so that a run can put any key's answer in the
 * arguments and see what About does with it; then the two keys above; then the lookup itself.
 */
static bool
our_MGGetBoolAnswer(CFStringRef key)
{
	char name[VP27_KEY_MAX];
	CFTypeRef value;
	const char *why = NULL;
	enum vp27_answer ans;
	bool yes;

	if (key != NULL && CFGetTypeID(key) == CFStringGetTypeID() && key_text(key, name, sizeof(name))) {
		int answer = 0;

		if (vp27_bool_override(cached_bootargs, name, &answer, &why)) {
			say("mg27-answer", name, why != NULL ? why : "boot argument");
			return answer != 0;
		}
		ans = vp27_answer_for(name, cell27_on != 0, &why);
		if (ans == VP27_ANSWER_TRUE || ans == VP27_ANSWER_FALSE) {
			say("mg27-answer", name, why != NULL ? why : "safe answer");
			return ans == VP27_ANSWER_TRUE;
		}
		mg_note_key(name);
	}
	value = MGCopyAnswerWithError != NULL ? MGCopyAnswerWithError(key, NULL, NULL) : NULL;
	yes = value != NULL && value == kCFBooleanTrue;
	if (value != NULL) {
		CFRelease(value);
	}
	return yes;
}

/*
 * The other threads of this process, stopped for the write and started again: only the ones this
 * stopped are resumed (a thread someone else had suspended stays suspended), and none of the work
 * between the two calls may take a lock a stopped thread could hold -- nothing there but vm_protect,
 * the memcpy and the instruction cache's invalidation.
 */
#define MG_THREADS_MAX  4096

struct mg_threads {
	thread_act_array_t      list;
	mach_msg_type_number_t  count;
	mach_port_t             self;
};

static char mg_mine[MG_THREADS_MAX];

static void
mg_threads_stop(struct mg_threads *t)
{
	mach_msg_type_number_t n;

	t->list = NULL;
	t->count = 0;
	t->self = MACH_PORT_NULL;
	if (task_threads(mach_task_self(), &t->list, &t->count) != KERN_SUCCESS || t->list == NULL) {
		t->count = 0;
		return;
	}
	t->self = mach_thread_self();
	n = t->count < MG_THREADS_MAX ? t->count : MG_THREADS_MAX;
	for (mach_msg_type_number_t i = 0; i < n; i++) {
		mg_mine[i] = 0;
	}
	if (t->count > MG_THREADS_MAX) {
		return;                 /* (too many to stop: patched with them running, as oosex does) */
	}
	for (mach_msg_type_number_t i = 0; i < t->count; i++) {
		if (t->list[i] != t->self && thread_suspend(t->list[i]) == KERN_SUCCESS) {
			mg_mine[i] = 1;
		}
	}
}

static void
mg_threads_go(struct mg_threads *t)
{
	if (t->list != NULL) {
		for (mach_msg_type_number_t i = 0; i < t->count; i++) {
			if (i < MG_THREADS_MAX && mg_mine[i]) {
				thread_resume(t->list[i]);
			}
			mach_port_deallocate(mach_task_self(), t->list[i]);
		}
		vm_deallocate(mach_task_self(), (vm_address_t)t->list, t->count * sizeof(thread_t));
		t->list = NULL;
	}
	if (t->self != MACH_PORT_NULL) {
		mach_port_deallocate(mach_task_self(), t->self);
		t->self = MACH_PORT_NULL;
	}
}

/* the 16 bytes over the four at WHERE, or nothing of ours left there and false */
static int
mg_write(uintptr_t where, const struct vmg_prologue *pro, const uint32_t words[VMG_PATCH_WORDS])
{
	vm_address_t page = (vm_address_t)(where & ~(uintptr_t)(vm_page_size - 1));
	vm_size_t len = (vm_size_t)(((where + VMG_PATCH_BYTES + (uintptr_t)vm_page_size - 1) &
	    ~(uintptr_t)(vm_page_size - 1)) - page);
	struct mg_threads threads;
	kern_return_t kr;

	mg_threads_stop(&threads);
	kr = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		mg_threads_go(&threads);
		say_always("mg27", "MGGetBoolAnswer", "the page will not turn writable: left alone");
		return 0;
	}
	memcpy((void *)where, words, VMG_PATCH_BYTES);
	kr = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	if (kr != KERN_SUCCESS) {
		/* (nothing of ours may be left in code that is no longer executable: the words go back) */
		memcpy((void *)where, pro->saved, VMG_PATCH_BYTES);
		(void)vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
		sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
		mg_threads_go(&threads);
		say_always("mg27", "MGGetBoolAnswer", "the page will not turn executable again: left alone");
		return 0;
	}
	sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
	mg_threads_go(&threads);
	return 1;
}

/* vayu_about27_mg_patch=1 (anything else, and its absence, is off) */
static int
mg_wanted(void)
{
	char val[32];

	if (cached_bootargs[0] == 0) {
		return 0;
	}
	if (!vp27_arg(cached_bootargs, "vayu_about27_mg_patch", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

/* the patch, once, and everything about it logged */
static void
mg_install(void)
{
	struct vmg_prologue pro;
	const char *why = NULL;
	uint32_t words[VMG_PATCH_WORDS];
	uintptr_t where;
	void *at;
	char line[192];

	if (mg_patched) {
		return;
	}
	if (MGCopyAnswerWithError == NULL) {
		say_always("mg27", "MGGetBoolAnswer", "no MGCopyAnswerWithError: left alone");
		return;
	}
	at = dlsym(RTLD_DEFAULT, "MGGetBoolAnswer");
	if (at == NULL) {
		say_always("mg27", "MGGetBoolAnswer", "not in this process: left alone");
		return;
	}
	where = (uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	{
		uintptr_t own_page = (uintptr_t)ptrauth_strip((const void *)&mg_write, ptrauth_key_function_pointer) & ~(uintptr_t)(vm_page_size - 1);
		uintptr_t tgt_page = where & ~(uintptr_t)(vm_page_size - 1);
		Dl_info di;
		memset(&di, 0, sizeof(di));
		(void)dladdr((const void *)where, &di);
		snprintf(line, sizeof(line), "f31b resolved where=0x%lx img=%s (own_page=0x%lx)",
		    (unsigned long)where, di.dli_fname ? di.dli_fname : "?", (unsigned long)own_page);
		say_always("mg27", "MGGetBoolAnswer", line);
		if (tgt_page == own_page) {
			say_always("mg27", "MGGetBoolAnswer", "f31b GUARD: target is on own __TEXT page, refusing vm_protect!");
			return;
		}
	}
	if (!vmg_decode((const uint32_t *)where, &pro, &why)) {
		snprintf(line, sizeof(line), "not patched: %s", why != NULL ? why : "?");
		say_always("mg27", "MGGetBoolAnswer", line);
		return;
	}
	vmg_encode_branch((uint64_t)(uintptr_t)ptrauth_strip((const void *)our_MGGetBoolAnswer,
	    ptrauth_key_function_pointer), words);
	if (!mg_write(where, &pro, words)) {
		return;                 /* (mg_write said why) */
	}
	mg_patched = 1;
	snprintf(line, sizeof(line), "patched over %s%s: %s answered here", vmg_kind_name(pro.kind),
	    pro.pac ? " (arm64e, PAC stripped)" : "", "MobileGestalt");
	say_always("mg27", "MGGetBoolAnswer", line);
}

static kern_return_t
vayu_look_up(mach_port_t bootstrap, const char *service, mach_port_t *port)
{
	kern_return_t result = bootstrap_look_up(bootstrap, service, port);
	if (result != KERN_SUCCESS && enabled() && service != NULL) {
		say("no-service", service, "lookup miss");
		vayu_lookup_backoff(service);
	}
	return result;
}

static kern_return_t
vayu_look_up2(mach_port_t bootstrap, const char *service, mach_port_t *port, pid_t target_pid,
    uint8_t flags)
{
	kern_return_t result = bootstrap_look_up2(bootstrap, service, port, target_pid, flags);
	if (result != KERN_SUCCESS && enabled() && service != NULL) {
		say("no-service", service, "lookup2 miss");
		vayu_lookup_backoff(service);
	}
	return result;
}

/* =========================================================================
 * f30/f31 ObjC swizzles: VC + NSBundle + AboutSettings / PreferencesExtended (kept)
 * ========================================================================= */
static pthread_mutex_t hook_lock = PTHREAD_MUTEX_INITIALIZER;
static int hooked_sim_ctx, hooked_mei_len, hooked_about_load, hooked_about_values, hooked_about_vdl;
static int hooked_uivc, hooked_bundle_load_err, hooked_bundle_load, hooked_bundle_with_path;
static IMP orig_sim_ctx, orig_mei_len, orig_about_load, orig_about_values, orig_about_vdl;
static IMP orig_uivc_vdl, orig_bundle_load_err, orig_bundle_load, orig_bundle_with_path;
static int about_load_is_void;

static void install_about_hooks(const char *why);

/* f32: the f30/f31 swizzles are kept as they were; these are the additions */
static void install_deep_hooks(const char *why);
static void vayu_about27_note_loaded_path(const char *path);

static int
about_no_cell(void)
{
	return enabled() && about_fix_on && !cell27_on;
}

static int
is_interesting_bundle(const char *s)
{
	if (s == NULL) return 0;
	return strstr(s, "About") != NULL || strstr(s, "General") != NULL ||
	       strstr(s, "PreferenceBundles") != NULL || strstr(s, "PreferencesExtended") != NULL ||
	       strstr(s, "Settings") != NULL;
}

static void
log_exception(const char *where, NSException *ex)
{
	char detail[320];
	const char *ename = [[ex name] UTF8String];
	const char *ereason = [[ex reason] UTF8String];
	snprintf(detail, sizeof(detail), "name=%s reason=%s",
	    ename ? ename : "?", ereason ? ereason : "?");
	say_always("objc-exception", where, detail);
	NSArray *syms = [ex callStackSymbols];
	NSUInteger n = [syms count];
	if (n > 8) n = 8;
	for (NSUInteger i = 0; i < n; i++) {
		const char *s = [[syms objectAtIndex:i] UTF8String];
		if (s) say_always("objc-bt", where, s);
	}
}

static void
vayu_uncaught_handler(NSException *ex)
{
	log_exception("uncaught", ex);
}

static id
swizzled_subscriptionContexts(id self, SEL _cmd)
{
	typedef id (*Fn)(id, SEL);
	id res = ((Fn)orig_sim_ctx)(self, _cmd);
	if (about_no_cell() && res != nil && [res respondsToSelector:@selector(count)]) {
		if ([(NSArray *)res count] == 0) {
			say("objc-swizzle", "PSSimStatusCache.subscriptionContexts", "empty @[] -> nil");
			return nil;
		}
	}
	return res;
}

static NSUInteger
swizzled_mobileEquipmentInfoLength(id self, SEL _cmd)
{
	typedef NSUInteger (*Fn)(id, SEL);
	NSUInteger len = ((Fn)orig_mei_len)(self, _cmd);
	if (about_no_cell() && len <= 1) {
		Class simCls = objc_lookUpClass("PSSimStatusCache");
		NSUInteger ctxCount = 0;
		if (simCls != Nil) {
			id cache = ((id (*)(id, SEL))objc_msgSend)((id)simCls, @selector(sharedInstance));
			if (cache != nil) {
				id ctxs = ((id (*)(id, SEL))objc_msgSend)(cache, @selector(subscriptionContexts));
				if (ctxs != nil && [ctxs respondsToSelector:@selector(count)]) {
					ctxCount = [(NSArray *)ctxs count];
				}
			}
		}
		if (ctxCount == 0) {
			say("objc-swizzle", "PSUICoreTelephonySubscriberCache.mobileEquipmentInfoLength", "<=1 with 0 ctx -> 2");
			return 2;
		}
	}
	return len;
}

static void
swizzled_about_loadSpecifiers_void(id self, SEL _cmd)
{
	typedef void (*Fn)(id, SEL);
	say_always("objc-trace", "PSGAboutDataSource.loadSpecifiers", "enter(void)");
	@try {
		((Fn)orig_about_load)(self, _cmd);
		say_always("objc-trace", "PSGAboutDataSource.loadSpecifiers", "ok");
	} @catch (NSException *ex) {
		log_exception("PSGAboutDataSource.loadSpecifiers", ex);
	}
}

static id
swizzled_about_loadSpecifiers_id(id self, SEL _cmd)
{
	typedef id (*Fn)(id, SEL);
	say_always("objc-trace", "PSGAboutDataSource.loadSpecifiers", "enter(id)");
	@try {
		id r = ((Fn)orig_about_load)(self, _cmd);
		say_always("objc-trace", "PSGAboutDataSource.loadSpecifiers", "ok");
		return r;
	} @catch (NSException *ex) {
		log_exception("PSGAboutDataSource.loadSpecifiers", ex);
		return nil;
	}
}

static void
swizzled_about_loadValues(id self, SEL _cmd)
{
	typedef void (*Fn)(id, SEL);
	say_always("objc-trace", "PSGAboutDataSource._loadValues", "enter");
	@try {
		((Fn)orig_about_values)(self, _cmd);
		say_always("objc-trace", "PSGAboutDataSource._loadValues", "ok");
	} @catch (NSException *ex) {
		log_exception("PSGAboutDataSource._loadValues", ex);
	}
}

static void
swizzled_about_viewDidLoad(id self, SEL _cmd)
{
	typedef void (*Fn)(id, SEL);
	say_always("objc-trace", "PSGAboutController.viewDidLoad", "enter");
	@try {
		((Fn)orig_about_vdl)(self, _cmd);
		say_always("objc-trace", "PSGAboutController.viewDidLoad", "ok");
	} @catch (NSException *ex) {
		log_exception("PSGAboutController.viewDidLoad", ex);
	}
}

static BOOL
swizzled_bundle_loadAndReturnError(id self, SEL _cmd, NSError * __autoreleasing *errPtr)
{
	typedef BOOL (*Fn)(id, SEL, NSError * __autoreleasing *);
	NSError * __autoreleasing localErr = nil;
	NSError * __autoreleasing *usePtr = (errPtr != NULL) ? errPtr : &localErr;
	BOOL ok = ((Fn)orig_bundle_load_err)(self, _cmd, usePtr);
	const char *bpath = [[(NSBundle *)self bundlePath] UTF8String];
	if (is_interesting_bundle(bpath)) {
		char det[240];
		NSError *e = (usePtr != NULL) ? *usePtr : nil;
		if (!ok && e != nil) {
			const char *desc = [[e localizedDescription] UTF8String];
			snprintf(det, sizeof(det), "ok=%d err=%s", (int)ok, desc ? desc : "?");
		} else {
			snprintf(det, sizeof(det), "ok=%d", (int)ok);
		}
		say_always("bundle-loadErr", bpath ? bpath : "?", det);
		if (ok) {
			vayu_about27_note_loaded_path(bpath);	/* f32: a loaded bundle is a fact the push reads */
		}
	}
	if (ok && (!hooked_about_load || !hooked_about_vdl)) {
		install_about_hooks("bundle-loadErr");
	}
	return ok;
}

static BOOL
swizzled_bundle_load(id self, SEL _cmd)
{
	typedef BOOL (*Fn)(id, SEL);
	BOOL ok = ((Fn)orig_bundle_load)(self, _cmd);
	const char *bpath = [[(NSBundle *)self bundlePath] UTF8String];
	if (is_interesting_bundle(bpath)) {
		say_always("bundle-load", bpath ? bpath : "?", ok ? "ok=1" : "ok=0");
		if (ok) {
			vayu_about27_note_loaded_path(bpath);	/* f32: as above, for -load */
		}
	}
	if (ok && (!hooked_about_load || !hooked_about_vdl)) {
		install_about_hooks("bundle-load");
	}
	return ok;
}

static id
swizzled_bundle_withPath(id self, SEL _cmd, NSString *path)
{
	typedef id (*Fn)(id, SEL, NSString *);
	id b = ((Fn)orig_bundle_with_path)(self, _cmd, path);
	const char *p = [path UTF8String];
	if (p != NULL && (strstr(p, "About") != NULL || strstr(p, "PreferenceBundles") != NULL)) {
		say("bundle-path", p, b != nil ? "found" : "nil");
	}
	return b;
}

static void
swizzled_uivc_viewDidLoad(id self, SEL _cmd)
{
	typedef void (*Fn)(id, SEL);
	const char *cname = object_getClassName(self);
	if (cname != NULL && *cname != 0) {
		/* Log EVERY unique VC class name (catches PreferencesControllerErrorHostingController, etc.) */
		char short_name[128];
		snprintf(short_name, sizeof(short_name), "%.127s", cname);
		say("uivc", short_name, "viewDidLoad");
	}
	if (!hooked_about_load || !hooked_about_vdl || !hooked_sim_ctx || !hooked_mei_len) {
		install_about_hooks("uivc");
	}
	((Fn)orig_uivc_vdl)(self, _cmd);
}

/* =========================================================================
 * f32: the About push -- +bundleWithURL:, -pushViewController:, -setViewControllers:
 * ========================================================================= */

/*
 * Why this section exists, in one line each:
 *
 *  +bundleWithURL: is what Swift's Bundle(url:) and Settings.framework's plugin loading use, and
 *  f31b only hooked the *path* and *load* spellings -- so the one call that asks "is there an
 *  AboutSettings bundle at this location" was invisible, and so was its answer.
 *
 *  -pushViewController:animated: and -setViewControllers:animated: are what actually puts the
 *  About page on screen (SwiftUI's NavigationStack drives a UIKitNavigationController, and which
 *  of the two it uses is exactly what nobody knew). f31b saw no viewDidLoad at all after General,
 *  which is not the same thing as nothing happening.
 *
 * The three flags below are what the observation is built from; all of them are written on the
 * main thread from UIKit callbacks, so they are plain ints rather than lock-protected state.
 */
static int hooked_bundle_with_url, hooked_nav_push, hooked_nav_set;
static IMP orig_bundle_with_url, orig_nav_push, orig_nav_set;
static int general_loaded;		/* GeneralSettingsUI.framework: loaded */
static int about_bundle_loaded;		/* AboutSettings.bundle: loaded */
static int about_controller_seen;	/* PSGAboutController: a class, so the bundle is in */
static int native_push_busy;		/* (our own setViewControllers: is not watched) */
static int native_push_attempts;	/* (one replacement per process: never fight the UI) */

#define VP32_WALK_DEPTH	8u
#define VP32_WALK_MAX	1024u

/*
 * The private selectors, reached through objc_msgSend.
 *
 * f31b already did this for +sharedInstance and -subscriptionContexts, and f32 needs it for every
 * UIViewController/UINavigationController/PSListController getter it reads: this file imports
 * neither UIKit nor a Preferences header, and ARC will not let a message to an id whose selector
 * has no visible declaration through -- it cannot know what the call owns. Three small senders
 * keep the call sites readable without pulling a framework into the link (and without declaring
 * -title or -view on NSObject, which would collide with the real ones the moment anything does
 * import UIKit).
 */
static id
vayu_get(id obj, SEL sel)
{
	if (obj == nil) {
		return nil;
	}
	return ((id (*)(id, SEL))objc_msgSend)(obj, sel);
}

static unsigned long
vayu_count(id obj, SEL sel)
{
	id list = vayu_get(obj, sel);

	return list != nil ? (unsigned long)[(NSArray *)list count] : 0;
}

/* an NSString-returning getter as a C string, or NULL */
static const char *
vayu_utf8(id obj, SEL sel)
{
	id s = vayu_get(obj, sel);

	return s != nil ? [(NSString *)s UTF8String] : NULL;
}

/* the About pane's bundle, the one f31b's log proves was never asked for */
static NSString *const about_bundle_path =
    @"/System/Library/PreferenceBundles/AboutSettings.bundle";

/* a bundle that has actually loaded, by path: the two facts the push decision needs */
static void
vayu_about27_note_loaded_path(const char *path)
{
	if (path == NULL || *path == 0) {
		return;
	}
	if (strstr(path, "GeneralSettingsUI") != NULL) {
		general_loaded = 1;
	}
	if (strstr(path, "AboutSettings") != NULL) {
		about_bundle_loaded = 1;
	}
}

/*
 * How much content a view holds, by class name: lists (tables, collections, scroll views, web
 * views) and text (labels, text views, text fields). vp32_view_kind_for_class() makes the call,
 * so the "is this page blank" rule is the tested one, not a second copy of it.
 */
static void
vayu_about27_walk(id view, unsigned depth, unsigned *list, unsigned *text, unsigned *total)
{
	NSArray *kids;
	NSUInteger n;

	if (view == nil || depth > VP32_WALK_DEPTH || *total >= VP32_WALK_MAX) {
		return;
	}
	(*total)++;
	switch (vp32_view_kind_for_class(object_getClassName(view))) {
	case VP32_VIEW_LIST:
		(*list)++;
		break;
	case VP32_VIEW_TEXT:
		(*text)++;
		break;
	case VP32_VIEW_OTHER:
	default:
		break;
	}
	kids = (NSArray *)vayu_get(view, @selector(subviews));
	n = kids != nil ? [kids count] : 0;
	for (NSUInteger i = 0; i < n; i++) {
		vayu_about27_walk([kids objectAtIndex:i], depth + 1, list, text, total);
	}
}

/* the pushed view's numbers: subviews, and how much of it is content (forces the view load) */
static void
vayu_about27_measure(id vc, struct vp32_push_observation *o)
{
	id view;
	unsigned total = 0;

	if (vc == nil || o == NULL) {
		return;
	}
	view = vayu_get(vc, @selector(view));
	if (view == nil) {
		return;
	}
	o->subviews = (unsigned)vayu_count(view, @selector(subviews));
	vayu_about27_walk(view, 0, &o->list_like, &o->labels, &total);
}

static int vayu_about27_push_body(id nav, id blank, const char *why);

/*
 * One observation, one log line, one decision. The class name is the key (so a stack of pushes
 * reads as a list of classes) and everything the f31b run could not say is the detail.
 */
static enum vp32_push_action
vayu_about27_observe(id nav, id vc, const char *event, unsigned depth_after)
{
	struct vp32_push_observation o;
	enum vp32_push_action action = VP32_PUSH_LEAVE;
	char key[VP27_KEY_MAX];
	char detail[VP27_DETAIL_MAX];
	const char *cls = "?";
	const char *title = NULL;
	const char *ntitle = NULL;
	unsigned kids = 0;

	(void)nav;
	if (vc == nil || !about_fix_on) {
		return VP32_PUSH_LEAVE;
	}
	memset(&o, 0, sizeof(o));
	@try {
		cls = object_getClassName(vc);
		if (cls == NULL || *cls == 0) {
			cls = "?";
		}
		title = vayu_utf8(vc, @selector(title));
		ntitle = vayu_utf8(vayu_get(vc, @selector(navigationItem)), @selector(title));
		kids = (unsigned)vayu_count(vc, @selector(children));
		o.native_push_on = native_push_on;
		o.is_hosting = vp32_class_is_swiftui_hosting(cls);
		o.is_nav_hosting = vp32_class_is_swiftui_nav_hosting(cls);
		o.title_is_about = vp32_title_is_about(title) || vp32_title_is_about(ntitle);
		o.general_loaded = general_loaded;
		o.about_loaded = about_controller_seen || about_bundle_loaded;
		o.depth_after = depth_after;
		vayu_about27_measure(vc, &o);
		action = vp32_push_decide(&o);
	} @catch (NSException *ex) {
		log_exception("about-push", ex);
		return VP32_PUSH_LEAVE;
	}
	snprintf(key, sizeof(key), "%s", cls);
	snprintf(detail, sizeof(detail),
	    "event=%s title=%s navtitle=%s children=%u depth=%u subviews=%u list=%u text=%u "
	    "general=%d about=%d native=%d keys=%d decide=%s",
	    event != NULL ? event : "?", title != NULL ? title : "-",
	    ntitle != NULL ? ntitle : "-", kids, depth_after, o.subviews, o.list_like, o.labels,
	    o.general_loaded, o.about_loaded, o.native_push_on, mg_key_count(),
	    vp32_push_action_name(action));
	say_always("about-push", key, detail);
	return action;
}

/*
 * The bundle, asked for through f31b's own +bundleWithPath: original (so the lookup is logged
 * exactly like Settings' own would be, and this swizzle cannot re-enter itself). One attempt per
 * process: a bundle that is not there is not going to appear.
 */
static NSBundle *
vayu_about27_about_bundle(void)
{
	static NSBundle *bundle;
	static int tried;
	id result = nil;

	if (tried) {
		return bundle;
	}
	tried = 1;
	if (hooked_bundle_with_path && orig_bundle_with_path != NULL) {
		result = ((id (*)(id, SEL, id))orig_bundle_with_path)(
		    (id)objc_lookUpClass("NSBundle"), @selector(bundleWithPath:), about_bundle_path);
	} else {
		@try {
			result = [NSBundle bundleWithPath:about_bundle_path];
		} @catch (NSException *ex) {
			log_exception("about-native.bundleWithPath", ex);
			result = nil;
		}
	}
	bundle = (NSBundle *)result;
	say_always("about-native", "bundle",
	    bundle != nil ? "AboutSettings.bundle: found" : "AboutSettings.bundle: nil (not there?)");
	return bundle;
}

/*
 * The replacement. Everything that could throw is inside the caller's @try/@catch (so the answer
 * to "can this crash Settings" is no, whatever PSGAboutController does), and the one thing it will
 * not do is touch a view controller that is no longer the top of the stack.
 */
static int
vayu_about27_push_body(id nav, id blank, const char *why)
{
	NSBundle *bundle;
	NSError *err = nil;
	BOOL loaded;
	Class cls;
	Class spec_cls;
	id vc;
	id stack;
	id next;
	id parent = nil;
	id spec = nil;
	int n;

	if (nav == nil) {
		say_always("about-native", why != NULL ? why : "?", "no navigation controller");
		return 0;
	}
	if (blank != nil && vayu_get(nav, @selector(topViewController)) != blank) {
		say_always("about-native", why != NULL ? why : "?",
		    "the top view controller is no longer the blank one: left alone");
		return 0;
	}
	bundle = vayu_about27_about_bundle();
	if (bundle == nil) {
		return 0;
	}
	loaded = [bundle isLoaded] ? YES : [bundle loadAndReturnError:&err];
	if (!loaded) {
		char detail[400];
		const char *desc = err != nil ? (const char *)[[err localizedDescription] UTF8String] : NULL;
		snprintf(detail, sizeof(detail), "loadAndReturnError: failed: %s",
		    desc != NULL ? desc : "?");
		say_always("about-native", "load", detail);
		return 0;
	}
	about_bundle_loaded = 1;
	/* the bundle's own NSPrincipalClass is PSGAboutController; the name is the fallback */
	cls = [bundle principalClass];
	if (cls == Nil) {
		cls = objc_lookUpClass("PSGAboutController");
	}
	if (cls == Nil) {
		say_always("about-native", "PSGAboutController", "the bundle loaded without one");
		return 0;
	}
	about_controller_seen = 1;
	vc = [[cls alloc] init];
	if (vc == nil) {
		say_always("about-native", "PSGAboutController", "alloc/init returned nil");
		return 0;
	}

	/*
	 * The Preferences.framework conventions a PSListController needs to be a pane: the navigation
	 * controller it lives in (rootController), the pane that pushed it (parentController) and a
	 * specifier. Each one is asked for with respondsToSelector: and set in its own @try, because a
	 * build that moved one of them must not cost us the pane.
	 */
	stack = (NSArray *)vayu_get(nav, @selector(viewControllers));
	n = stack != nil ? (int)[stack count] : 0;
	parent = n >= 2 ? [stack objectAtIndex:(NSUInteger)(n - 2)] : nil;
	@try {
		if ([vc respondsToSelector:@selector(setRootController:)]) {
			((void (*)(id, SEL, id))objc_msgSend)(vc, @selector(setRootController:), nav);
		}
	} @catch (NSException *ex) {
		log_exception("about-native.setRootController", ex);
	}
	@try {
		if (parent != nil && parent != blank && parent != vc &&
		    [vc respondsToSelector:@selector(setParentController:)]) {
			((void (*)(id, SEL, id))objc_msgSend)(vc, @selector(setParentController:), parent);
		}
	} @catch (NSException *ex) {
		log_exception("about-native.setParentController", ex);
	}
	spec_cls = objc_lookUpClass("PSSpecifier");
	if (spec_cls != Nil && [spec_cls respondsToSelector:
	    @selector(preferenceSpecifierNamed:target:set:get:detail:cell:edit:)]) {
		@try {
			/* (cell 0 is PSGroupCell: the pane's own data source fills the table) */
			spec = ((id (*)(id, SEL, id, id, SEL, SEL, Class, int, Class))objc_msgSend)(
			    (id)spec_cls,
			    @selector(preferenceSpecifierNamed:target:set:get:detail:cell:edit:),
			    @"About", nil, (SEL)NULL, (SEL)NULL, Nil, 0, Nil);
		} @catch (NSException *ex) {
			log_exception("about-native.specifier", ex);
			spec = nil;
		}
	}
	if (spec != nil) {
		@try {
			if ([spec respondsToSelector:@selector(setProperty:forKey:)]) {
				((void (*)(id, SEL, id, id))objc_msgSend)(spec,
				    @selector(setProperty:forKey:), @"PSGAboutDataSource",
				    @"PSDataSourceClassKey");
			}
		} @catch (NSException *ex) {
			log_exception("about-native.setProperty", ex);
		}
		@try {
			if ([vc respondsToSelector:@selector(setSpecifier:)]) {
				((void (*)(id, SEL, id))objc_msgSend)(vc, @selector(setSpecifier:), spec);
			}
		} @catch (NSException *ex) {
			log_exception("about-native.setSpecifier", ex);
		}
	}
	@try {
		if ([vc respondsToSelector:@selector(reloadSpecifiers)]) {
			((void (*)(id, SEL))objc_msgSend)(vc, @selector(reloadSpecifiers));
		}
	} @catch (NSException *ex) {
		log_exception("about-native.reloadSpecifiers", ex);
	}
	@try {
		id t = vayu_get(vc, @selector(title));
		if (t == nil || [(NSString *)t length] == 0) {
			((void (*)(id, SEL, id))objc_msgSend)(vc, @selector(setTitle:), @"About");
		}
	} @catch (NSException *ex) {
		log_exception("about-native.setTitle", ex);
	}

	/* the stack, with the blank controller swapped for this one */
	stack = (NSArray *)vayu_get(nav, @selector(viewControllers));
	if (stack == nil || [stack count] == 0) {
		say_always("about-native", why != NULL ? why : "?", "empty stack: nothing to replace");
		return 0;
	}
	next = (id)[NSMutableArray arrayWithArray:stack];
	if (next == nil) {
		return 0;
	}
	if (blank != nil && [next lastObject] == blank) {
		[next removeLastObject];
	}
	[next addObject:vc];
	if (orig_nav_set != NULL) {
		((void (*)(id, SEL, id, BOOL))orig_nav_set)(nav,
		    @selector(setViewControllers:animated:), next, NO);
	} else {
		@try {
			((void (*)(id, SEL, id, BOOL))objc_msgSend)(nav,
			    @selector(setViewControllers:animated:), next, NO);
		} @catch (NSException *ex) {
			log_exception("about-native.setViewControllers", ex);
			return 0;
		}
	}

	/* and what it turned out to be: the next run's log answers the rest */
	{
		char detail[400];
		unsigned long specs = 0;
		const char *scls;

		(void)vayu_get(vc, @selector(view));
		@try {
			specs = vayu_count(vc, @selector(specifiers));
		} @catch (NSException *ex) {
			log_exception("about-native.specifiers", ex);
		}
		scls = object_getClassName(vc);
		snprintf(detail, sizeof(detail),
		    "%s: %s placed (stack=%lu specifiers=%lu pluginLoader=%d)",
		    why != NULL ? why : "?", scls != NULL ? scls : "?",
		    (unsigned long)[next count], specs,
		    objc_lookUpClass("_TtC13AboutSettings25AboutSettingsPluginLoader") != Nil ? 1 : 0);
		say_always("about-native", "PSGAboutController", detail);
	}
	return 1;
}

static void
vayu_about27_native_push(id nav, id blank, const char *why)
{
	int ok = 0;

	if (!native_push_on || nav == nil) {
		return;
	}
	if (native_push_busy) {
		return;
	}
	if (native_push_attempts >= 1) {
		say_always("about-native", why != NULL ? why : "?", "already tried once: left alone");
		return;
	}
	native_push_attempts = 1;
	native_push_busy = 1;
	@try {
		ok = vayu_about27_push_body(nav, blank, why);
	} @catch (NSException *ex) {
		log_exception("about-native", ex);
		ok = 0;
	}
	native_push_busy = 0;
	if (!ok) {
		say_always("about-native", why != NULL ? why : "?",
		    "the blank view controller is untouched");
	}
}

/*
 * The 0.8 s look. The block holds the navigation controller it was armed from; the alternative --
 * finding "the current stack" through UIApplication -- is a guess about which window Settings is
 * using, and a guess is worse than 0.8 s of a controller the user is looking at.
 */
static void
vayu_about27_recheck(id nav)
{
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)VP32_RECHECK_MS * NSEC_PER_MSEC),
	    dispatch_get_main_queue(), ^{
		struct vp32_push_observation o;
		enum vp32_push_action action = VP32_PUSH_LEAVE;
		const char *cls = "?";
		const char *title = NULL;
		const char *ntitle = NULL;
		char detail[VP27_DETAIL_MAX];
		id top;

		if (!native_push_on || native_push_busy || nav == nil) {
			return;
		}
		top = vayu_get(nav, @selector(topViewController));
		if (top == nil) {
			return;
		}
		memset(&o, 0, sizeof(o));
		@try {
			cls = object_getClassName(top);
			if (cls == NULL || *cls == 0) {
				cls = "?";
			}
			title = vayu_utf8(top, @selector(title));
			ntitle = vayu_utf8(vayu_get(top, @selector(navigationItem)), @selector(title));
			o.native_push_on = native_push_on;
			o.is_hosting = vp32_class_is_swiftui_hosting(cls);
			o.is_nav_hosting = vp32_class_is_swiftui_nav_hosting(cls);
			o.title_is_about = vp32_title_is_about(title) || vp32_title_is_about(ntitle);
			o.general_loaded = general_loaded;
			o.about_loaded = about_controller_seen || about_bundle_loaded;
			o.depth_after = (unsigned)vayu_count(nav, @selector(viewControllers));
			vayu_about27_measure(top, &o);
			action = vp32_recheck_decide(&o);
		} @catch (NSException *ex) {
			log_exception("about-push.recheck", ex);
			return;
		}
		snprintf(detail, sizeof(detail),
		    "recheck=%dms title=%s navtitle=%s depth=%u subviews=%u list=%u text=%u "
		    "general=%d about=%d decide=%s",
		    VP32_RECHECK_MS, title != NULL ? title : "-", ntitle != NULL ? ntitle : "-",
		    o.depth_after, o.subviews, o.list_like, o.labels, o.general_loaded, o.about_loaded,
		    vp32_push_action_name(action));
		say_always("about-push-recheck", cls, detail);
		if (action == VP32_PUSH_REPLACE) {
			vayu_about27_native_push(nav, top, "deferred");
		}
	});
}

/* the two entries into the push, kept identical in shape: observe, forward, then act */
static void
swizzled_nav_pushViewController(id self, SEL _cmd, id vc, BOOL animated)
{
	typedef void (*Fn)(id, SEL, id, BOOL);
	enum vp32_push_action action = VP32_PUSH_LEAVE;
	unsigned depth_after = 0;
	const char *navcls = object_getClassName(self);

	if (enabled() && about_fix_on && !native_push_busy) {
		say("nav-class", navcls != NULL ? navcls : "?", "drove a push");
		@try {
			depth_after = (unsigned)vayu_count(self, @selector(viewControllers)) + 1u;
		} @catch (NSException *ex) {
			log_exception("about-push.viewControllers", ex);
			depth_after = 0;
		}
		action = vayu_about27_observe(self, vc, "push", depth_after);
	}
	((Fn)orig_nav_push)(self, _cmd, vc, animated);
	if (action == VP32_PUSH_REPLACE) {
		vayu_about27_native_push(self, vc, "push");
	} else if (action == VP32_PUSH_WATCH) {
		vayu_about27_recheck(self);
	}
}

static void
swizzled_nav_setViewControllers(id self, SEL _cmd, id list, BOOL animated)
{
	typedef void (*Fn)(id, SEL, id, BOOL);
	enum vp32_push_action action = VP32_PUSH_LEAVE;
	id last = nil;
	unsigned depth_after = 0;
	const char *navcls = object_getClassName(self);

	if (enabled() && about_fix_on && !native_push_busy && list != nil) {
		say("nav-class", navcls != NULL ? navcls : "?", "set the stack");
		@try {
			depth_after = (unsigned)[(NSArray *)list count];
			last = depth_after > 0 ? [(NSArray *)list lastObject] : nil;
		} @catch (NSException *ex) {
			log_exception("about-set.viewControllers", ex);
			last = nil;
		}
		if (last != nil) {
			action = vayu_about27_observe(self, last, "set", depth_after);
		}
	}
	((Fn)orig_nav_set)(self, _cmd, list, animated);
	if (action == VP32_PUSH_REPLACE) {
		vayu_about27_native_push(self, last, "set");
	} else if (action == VP32_PUSH_WATCH) {
		vayu_about27_recheck(self);
	}
}

/* the URL the About pane's bundle is actually asked for with (Swift's Bundle(url:)) */
static id
swizzled_bundle_withURL(id self, SEL _cmd, id url)
{
	typedef id (*Fn)(id, SEL, id);
	id b = ((Fn)orig_bundle_with_url)(self, _cmd, url);

	if (enabled() && about_fix_on && url != nil) {
		@try {
			const char *p = (const char *)[(NSString *)[url path] UTF8String];
			if (vp32_bundle_url_interesting(p)) {
				char name[VP27_KEY_MAX];

				if (vp32_bundle_basename(p, name, sizeof(name)) > 0) {
					say("bundle-url", p, b != nil ? "found" : "nil");
				}
			}
		} @catch (NSException *ex) {
			log_exception("bundle-url", ex);
		}
	}
	return b;
}

static void
install_deep_hooks(const char *why)
{
	if (!enabled() || !about_fix_on) {
		return;
	}
	pthread_mutex_lock(&hook_lock);
	if (!hooked_bundle_with_url) {
		Class c = objc_lookUpClass("NSBundle");
		Method m = c ? class_getClassMethod(c, @selector(bundleWithURL:)) : NULL;
		if (m != NULL) {
			orig_bundle_with_url = method_setImplementation(m, (IMP)swizzled_bundle_withURL);
			hooked_bundle_with_url = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "NSBundle.+bundleWithURL:", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_nav_push) {
		Class c = objc_lookUpClass("UINavigationController");
		Method m = c ? class_getInstanceMethod(c, @selector(pushViewController:animated:)) : NULL;
		if (m != NULL) {
			orig_nav_push = method_setImplementation(m, (IMP)swizzled_nav_pushViewController);
			hooked_nav_push = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "UINavigationController.-pushViewController:animated:", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_nav_set) {
		Class c = objc_lookUpClass("UINavigationController");
		Method m = c ? class_getInstanceMethod(c, @selector(setViewControllers:animated:)) : NULL;
		if (m != NULL) {
			orig_nav_set = method_setImplementation(m, (IMP)swizzled_nav_setViewControllers);
			hooked_nav_set = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "UINavigationController.-setViewControllers:animated:", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	pthread_mutex_unlock(&hook_lock);
}

static void
install_about_hooks(const char *why)
{
	if (!enabled() || !about_fix_on) {
		return;
	}
	pthread_mutex_lock(&hook_lock);
	if (!hooked_uivc) {
		Class c = objc_lookUpClass("UIViewController");
		Method m = c ? class_getInstanceMethod(c, @selector(viewDidLoad)) : NULL;
		if (m != NULL) {
			orig_uivc_vdl = method_setImplementation(m, (IMP)swizzled_uivc_viewDidLoad);
			hooked_uivc = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "UIViewController.viewDidLoad", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_bundle_load_err) {
		Class c = objc_lookUpClass("NSBundle");
		Method m = c ? class_getInstanceMethod(c, @selector(loadAndReturnError:)) : NULL;
		if (m != NULL) {
			orig_bundle_load_err = method_setImplementation(m, (IMP)swizzled_bundle_loadAndReturnError);
			hooked_bundle_load_err = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "NSBundle.loadAndReturnError:", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_bundle_load) {
		Class c = objc_lookUpClass("NSBundle");
		Method m = c ? class_getInstanceMethod(c, @selector(load)) : NULL;
		if (m != NULL) {
			orig_bundle_load = method_setImplementation(m, (IMP)swizzled_bundle_load);
			hooked_bundle_load = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "NSBundle.load", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_bundle_with_path) {
		Class c = objc_lookUpClass("NSBundle");
		Method m = c ? class_getClassMethod(c, @selector(bundleWithPath:)) : NULL;
		if (m != NULL) {
			orig_bundle_with_path = method_setImplementation(m, (IMP)swizzled_bundle_withPath);
			hooked_bundle_with_path = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "NSBundle.+bundleWithPath:", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_sim_ctx) {
		Class c = objc_lookUpClass("PSSimStatusCache");
		Method m = c ? class_getInstanceMethod(c, @selector(subscriptionContexts)) : NULL;
		if (m != NULL) {
			orig_sim_ctx = method_setImplementation(m, (IMP)swizzled_subscriptionContexts);
			hooked_sim_ctx = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "PSSimStatusCache.subscriptionContexts", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_mei_len) {
		Class c = objc_lookUpClass("PSUICoreTelephonySubscriberCache");
		Method m = c ? class_getInstanceMethod(c, @selector(mobileEquipmentInfoLength)) : NULL;
		if (m != NULL) {
			orig_mei_len = method_setImplementation(m, (IMP)swizzled_mobileEquipmentInfoLength);
			hooked_mei_len = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "PSUICoreTelephonySubscriberCache.mobileEquipmentInfoLength", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_about_load) {
		Class c = objc_lookUpClass("PSGAboutDataSource");
		Method m = c ? class_getInstanceMethod(c, @selector(loadSpecifiers)) : NULL;
		if (m != NULL) {
			const char *enc = method_getTypeEncoding(m);
			about_load_is_void = (enc != NULL && enc[0] == 'v');
			orig_about_load = method_setImplementation(m,
			    about_load_is_void ? (IMP)swizzled_about_loadSpecifiers_void
			                       : (IMP)swizzled_about_loadSpecifiers_id);
			hooked_about_load = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "PSGAboutDataSource.loadSpecifiers", enc ? enc : "?");
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_about_values) {
		Class c = objc_lookUpClass("PSGAboutDataSource");
		Method m = c ? class_getInstanceMethod(c, @selector(_loadValues)) : NULL;
		if (m != NULL) {
			orig_about_values = method_setImplementation(m, (IMP)swizzled_about_loadValues);
			hooked_about_values = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "PSGAboutDataSource._loadValues", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	if (!hooked_about_vdl) {
		Class c = objc_lookUpClass("PSGAboutController");
		Method m = c ? class_getInstanceMethod(c, @selector(viewDidLoad)) : NULL;
		if (m != NULL) {
			orig_about_vdl = method_setImplementation(m, (IMP)swizzled_about_viewDidLoad);
			hooked_about_vdl = 1;
			/* f32: the class exists, so its bundle is in -- the push decision's "about_loaded" */
			about_controller_seen = 1;
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "PSGAboutController.viewDidLoad", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	pthread_mutex_unlock(&hook_lock);
	/* f32: and the three hooks that watch the push (idempotent, no-op when already in) */
	install_deep_hooks(why);
}

#define VAYU_PREFS27_INTERPOSE(replacement, replacee)                                      \
	__attribute__((used)) static struct { const void *replacement; const void *replacee; } \
	vayu_prefs27_interpose_##replacee __attribute__((section("__DATA,__interpose"))) =      \
	    { (const void *)(uintptr_t)&replacement, (const void *)(uintptr_t)&replacee }

VAYU_PREFS27_INTERPOSE(vayu_copy_answer, MGCopyAnswer);
/* f31b: removed MGGetBoolAnswer __DATA,__interpose so dlsym resolves real libMobileGestalt in dyld_shared_cache */
VAYU_PREFS27_INTERPOSE(vayu_look_up, bootstrap_look_up);
VAYU_PREFS27_INTERPOSE(vayu_look_up2, bootstrap_look_up2);

__attribute__((constructor)) static void
vayu_prefs27_start(void)
{
	int shim = enabled();   /* (the boot arguments are read once, in enabled(), for both gates) */

	/*
	 * f31: the prologue patch has its own boot argument (vayu_about27_mg_patch=1, default 0) and does
	 * not need f30's gate: About's MobileGestalt answers are a different problem from the panes'
	 * exceptions, and a run with only this one is what tells the two apart. It goes first, so that a
	 * pane which asks MobileGestalt while it loads already gets the answers.
	 */
	mg_patch_on = mg_wanted();
	if (mg_patch_on) {
		mg_install();
	}
	if (!shim) {
		return;
	}
	if (about_fix_on) {
		NSSetUncaughtExceptionHandler(vayu_uncaught_handler);
		install_about_hooks("ctor");       /* (installs the f32 deep hooks too) */
		install_deep_hooks("ctor");
		[[NSNotificationCenter defaultCenter]
		    addObserverForName:NSBundleDidLoadNotification
		                object:nil
		                 queue:nil
		            usingBlock:^(NSNotification *note) {
		                NSBundle *b = (NSBundle *)[note object];
		                const char *bp = b ? [[b bundlePath] UTF8String] : NULL;
		                if (is_interesting_bundle(bp)) {
		                    say_always("bundle-didLoad", bp ? bp : "?", "notif");
		                }
		                /* f32: a bundle that loaded is a fact the push decision reads */
		                vayu_about27_note_loaded_path(bp);
		                install_about_hooks("NSBundleDidLoad");
		                install_deep_hooks("NSBundleDidLoad");
		            }];
	}
}
