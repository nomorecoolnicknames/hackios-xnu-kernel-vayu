/*
 * libhakios-prefs27.dylib (f31) -- Universal arm64+arm64e.v1 Settings shim for iOS 27.
 *
 * Keeps all f29c fixes (char args[8192], PSSimStatusCache.subscriptionContexts,
 * PSUICoreTelephonySubscriberCache.mobileEquipmentInfoLength, @try/@catch on
 * PSGAboutDataSource / PSGAboutController) and adds:
 *   - Unfiltered unique UIViewController.viewDidLoad class logging (catches
 *     PreferencesControllerErrorHostingController, _EXHostViewController, etc.)
 *   - NSBundle loadAndReturnError: / load / bundleWithPath: / bundleWithURL:
 *     hooks for About / General / PreferenceBundles / Settings bundles
 *   - Uncaught NSException logger
 *
 * f31 adds the one thing __DATA,__interpose cannot reach: About's MobileGestalt answers. On iOS 27
 * MGGetBoolAnswer's callers (Preferences' About pane, and QuartzCore, TelephonyUtilities, ...) are in
 * the dyld shared cache and bound to libMobileGestalt directly, so the interposed copy below is never
 * called (an f29 run proved it). f31 therefore patches the function's own 16-byte prologue, on
 * arm64 and on arm64e (the target stripped of its PAC), to branch here:
 *
 *   vayu_about27_mg_patch=1 (default 0)  the patch, and with it the answers About needs
 *                                        (DeviceSupportsBatteryInformation yes, and -- on a phone
 *                                        with no line -- cellular-data and SecureElement no), the
 *                                        first 32 unique keys seen logged, and a full rollback if
 *                                        anything about the prologue is not what this expects.
 *
 * The patch is decoded, encoded and validated by vayu_mg27_prologue.h, which the host tests
 * (test_f31_userland.c) exercise without a phone: an instruction it does not know is refused, and
 * the function is left exactly as it was.
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_mg27_prologue.h"
#include "vayu_prefs27_logic.h"

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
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
static char cached_bootargs[8192];
static int log_fd = -1;
static char log_path_used[256];
static struct vp27_seen seen_keys;
static struct vp27_seen seen_services;
static struct vp27_seen seen_uivc;
static struct vp27_seen seen_bundles;
static char tag[64];
/* f31: the prologue patch and the keys it saw */
static int mg_patch_on;
static int mg_patched;
#define MG_KEYS_MAX     32
static char mg_keys[MG_KEYS_MAX][VP27_KEY_MAX];
static int mg_keys_seen;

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
	char line[384];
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
	char line[384];
	int length;

	if (strcmp(event, "no-service") == 0) {
		table = &seen_services;
	} else if (strcmp(event, "uivc") == 0) {
		table = &seen_uivc;
	} else if (strcmp(event, "bundle-path") == 0) {
		table = &seen_bundles;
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
	char args[8192];
	char val[32];
	size_t size = sizeof(args);
	int rc;
	int saved_errno = 0;

	if (__atomic_load_n(&decided, __ATOMIC_ACQUIRE)) {
		return on;
	}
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
			if (vp27_arg(args, "vayu_prefs27_backoff", val, sizeof(val)) && atoi(val) != 0) {
				backoff_on = 1;
			}
			about_fix_on = vp27_about_fix_on(args);
			if (vp27_arg(args, "vayu_cell27", val, sizeof(val)) && atoi(val) != 0) {
				cell27_on = 1;
			}
		}
	}
	__atomic_store_n(&decided, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&state_lock);

	char msg[220];
	snprintf(msg, sizeof(msg), "f30 sysctl_rc=%d errno=%d len=%zu on=%d about=%d cell27=%d log=%s",
	    rc, saved_errno, size, on, about_fix_on, cell27_on, log_path_used[0] ? log_path_used : "none");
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
	enum vp27_answer ans = vp27_answer_for(name, &why);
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

static bool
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
 * MobileGestalt answers it, and the first 32 of them are logged once each.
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

/* (the phone has no line of its own; vayu_cell27=1 is this shim pretending it has one) */
static int
mg_no_cell(void)
{
	return cell27_on == 0;
}

/* the answers this patch gives, by the key's name; 0 -> it is not one of them */
static int
mg_answer_for(const char *name, int *answer, const char **why)
{
	if (name == NULL) {
		return 0;
	}
	if (strcmp(name, "DeviceSupportsBatteryInformation") == 0) {
		*answer = 1;
		*why = "the battery's information: yes";
		return 1;
	}
	if (mg_no_cell()) {
		if (strcmp(name, "cellular-data") == 0 || strcmp(name, "CellularData") == 0) {
			*answer = 0;
			*why = "no line on this phone: no cellular data";
			return 1;
		}
		if (strcmp(name, "SecureElement") == 0) {
			*answer = 0;
			*why = "no line on this phone: no secure element";
			return 1;
		}
	}
	return 0;
}

/* the first 32 unique keys asked of the patched function, each logged once */
static void
mg_note_key(const char *name)
{
	char detail[96];
	int fresh = 0;
	int i;

	if (name == NULL || *name == 0) {
		return;
	}
	pthread_mutex_lock(&state_lock);
	if (mg_keys_seen < MG_KEYS_MAX) {
		for (i = 0; i < mg_keys_seen; i++) {
			if (strcmp(mg_keys[i], name) == 0) {
				break;
			}
		}
		if (i == mg_keys_seen) {
			snprintf(mg_keys[mg_keys_seen], VP27_KEY_MAX, "%s", name);
			mg_keys_seen++;
			fresh = 1;
		}
	}
	pthread_mutex_unlock(&state_lock);
	if (fresh) {
		snprintf(detail, sizeof(detail), "asked, answered by MobileGestalt (%d of %d)", mg_keys_seen,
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
	int answer = 0;
	bool yes;

	if (key != NULL && CFGetTypeID(key) == CFStringGetTypeID() && key_text(key, name, sizeof(name))) {
		if (vp27_bool_override(cached_bootargs, name, &answer, &why)) {
			say("mg27-answer", name, why != NULL ? why : "boot argument");
			return answer != 0;
		}
		if (mg_answer_for(name, &answer, &why)) {
			say("mg27-answer", name, why != NULL ? why : "safe answer");
			return answer != 0;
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
 * f30 ObjC swizzles: VC + NSBundle + AboutSettings / PreferencesExtended
 * ========================================================================= */
static pthread_mutex_t hook_lock = PTHREAD_MUTEX_INITIALIZER;
static int hooked_sim_ctx, hooked_mei_len, hooked_about_load, hooked_about_values, hooked_about_vdl;
static int hooked_uivc, hooked_bundle_load_err, hooked_bundle_load, hooked_bundle_with_path;
static IMP orig_sim_ctx, orig_mei_len, orig_about_load, orig_about_values, orig_about_vdl;
static IMP orig_uivc_vdl, orig_bundle_load_err, orig_bundle_load, orig_bundle_with_path;
static int about_load_is_void;

static void install_about_hooks(const char *why);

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
			pthread_mutex_unlock(&hook_lock);
			say_always("objc-hook", "PSGAboutController.viewDidLoad", why);
			pthread_mutex_lock(&hook_lock);
		}
	}
	pthread_mutex_unlock(&hook_lock);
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
		install_about_hooks("ctor");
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
		                install_about_hooks("NSBundleDidLoad");
		            }];
	}
}
