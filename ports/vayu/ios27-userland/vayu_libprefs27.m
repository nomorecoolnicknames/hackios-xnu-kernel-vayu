/*
 * libhakios-prefs27.dylib (f33) -- arm64 / arm64e Settings shim for iOS 27.
 *
 * WHAT KILLED f32, IN ONE PARAGRAPH
 *
 *   The f32f run (vayu_prefs27=1 vayu_about27_fix=1 vayu_about27_native_push=1) stopped logging
 *   after "mg27-key #4 TouchDelivery120Hz" and Settings went back to the Home Screen.  f32d, the
 *   same build with vayu_prefs27=0, logged 40 MobileGestalt keys and worked -- and the only
 *   difference between the two runs is that f32f installed seven ObjC hooks and f32d installed
 *   none.  So the shim did not die in MobileGestalt: it died in the hook layer, at the first
 *   bundle load of the launch, which on Preferences happens between the fourth and the fifth MG
 *   key.
 *
 *   Four of those seven hooks were on NSBundle (-load, -loadAndReturnError:, +bundleWithPath:,
 *   +bundleWithURL:).  Two of them called install_about_hooks() from inside the framework call
 *   they replaced (f32.m:816, 834), and the UIViewController.viewDidLoad hook called it again on
 *   every single view controller (f32.m:863) -- and could never finish doing so in Preferences,
 *   because PSGAboutDataSource and PSGAboutController are not in that process: they arrive with
 *   AboutSettings.bundle, when About is opened.  install_about_hooks() then took hook_lock and,
 *   holding it, called class_getInstanceMethod()/class_getClassMethod()/
 *   method_setImplementation() (f32.m:1495-1549) -- our lock around the objc runtime's global
 *   lock, taken from *inside* an NSBundle load, i.e. from under CFBundle's own bundle lock, which
 *   is the lock Foundation's bundle loading holds across the code it calls out to.  It also
 *   dropped hook_lock around every say_always() (f32.m:1502-1504, 1513-1515, 1524-1526,
 *   1535-1537), so the "install atomically" it was written to be, it was not.
 *
 *   Preferences loads its PreferenceBundles off the main thread.  One thread inside
 *   -[NSBundle loadAndReturnError:] -> our hook -> hook_lock -> runtimeLock, the main thread in a
 *   bundle lookup -> our hook -> hook_lock, and the main thread is also the one that has to answer
 *   the next MobileGestalt key at that moment.  hook_lock -> runtimeLock on one thread and
 *   runtimeLock -> hook_lock on the other is a deadlock; the main thread never returns to its run
 *   loop, the launch watchdog kills Preferences with no crash log and no exception, and the log
 *   ends exactly where f32f's does: after key #4, before the first viewDidLoad.
 *
 *   Three more defects in the same layer, all of them fixed here:
 *    - vayu_about27_measure() called -view on the pushed controller from inside
 *      -pushViewController:animated: (f32.m:998 via 1044), forcing loadView/viewDidLoad in the
 *      middle of a navigation transaction.
 *    - say()/say_always() held state_lock across write(2) (f32.m:199-205, 230-237), so every MG
 *      answer on every thread queued behind a file write.
 *    - no orig_* IMP was NULL-checked (f32.m:800, 826, 866, 1385, 1414): a swizzle whose original
 *      was not captured was a jump to address 0, which is also a silent death with no log line.
 *
 * WHAT f33 IS
 *
 *   * Three hooks, not seven, and none of them on NSBundle: -[UIViewController viewDidLoad],
 *     -[UINavigationController pushViewController:animated:] and -setViewControllers:animated:.
 *   * The hooks never install anything.  The installer runs once, in the constructor, before any
 *     hook can be entered, and every original is captured with method_getImplementation() and
 *     checked for NULL (and for being ours) before anything is replaced.
 *   * A hook body holds no lock another thread can want while it calls into a framework: the log
 *     is one write(2) of a stack buffer with no lock at all, and the only mutex in the file (the
 *     dedup table) is entered with pthread_mutex_trylock() around pure memory work.
 *   * Each hook has its own _Thread_local re-entrancy guard; a nested entry forwards to the
 *     original and returns without logging, installing or allocating.
 *   * Every hook body is wrapped in @try/@catch, and every UIKit object it touches is checked.
 *   * A push only logs and arms a 600 ms recheck (dispatch_after_f: no blocks, nothing captured).
 *     Nothing touches UIKit while a UIKit call is on the stack.
 *   * At 600 ms, if an About pane was pushed and is still blank: native first -- load
 *     /System/Library/PreferenceBundles/AboutSettings.bundle and place its PSGAboutController --
 *     and if that does not produce a filled pane, draw a UITableViewStyleInsetGrouped inside the
 *     pushed About view controller with facts read from the running kernel (sysctlbyname, uname,
 *     UIDevice, statfs("/"), getifaddrs en0).  No placeholders, no fake strings: a fact that
 *     cannot be read is not a row.
 *
 * BOOT ARGUMENTS -- all default off, read once from kern.bootargs into char bootargs[8192]:
 *
 *   vayu_prefs27=1                  the shim itself; nothing below happens without it
 *   vayu_about27_fix=1              the About diagnostics and the 600 ms fill.  Needs the gate;
 *                                   absent (with the gate on) means on; =0 turns it off.
 *   vayu_about27_mg_patch=1         the MGGetBoolAnswer prologue patch, independent of the gate
 *                                   (f31's argument, kept: it answers a different question, and a
 *                                   run with only this one is how we know the interpose never ran)
 *   vayu_about27_native_push=1      the PSGAboutController-then-table fill; needs the about fix
 *   vayu_cell27=1                   pretend this phone has a line
 *   vayu_bool_<MGGetBoolAnswer key>=0|1   answer one key from the boot arguments
 *
 * Gone from f33, on purpose: the __DATA,__interpose over MGCopyAnswer and bootstrap_look_up
 * (self-interposition, and a 5 ms usleep() in the launch path for diagnostics nobody needs), the
 * four NSBundle swizzles, and the NSNotificationCenter block observer (a block captured in a
 * constructor and called back on whatever thread loaded a bundle).
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_mg27_prologue.h"
#include "vayu_prefs27_f33_logic.h"

#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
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
#include <net/if.h>
#include <net/if_dl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define VAYU_PTRAUTH 1
#endif
#endif

/*
 * (Nothing here imports UIKit: every view controller, table and cell is an id, every private
 * selector goes through objc_msgSend, and the library keeps no link dependency on a framework it
 * only talks to dynamically.  The one exception is the CGRect-shaped struct below, declared
 * locally because a dylib that also lands in processes without UIKit must not link UIKit to find
 * it.)
 */
typedef struct {
	double x;
	double y;
} vayu_cgpoint;
typedef struct {
	double width;
	double height;
} vayu_cgsize;
typedef struct {
	vayu_cgpoint origin;
	vayu_cgsize size;
} vayu_cgrect;

/* (CGRect is a CGPoint and a CGSize of CGFloat, and CGFloat is double on every arm64 target) */
_Static_assert(sizeof(double) == 8, "CGFloat must be 8 bytes");
_Static_assert(sizeof(vayu_cgrect) == 32, "CGRect must be two CGFloat pairs");

extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unused, int *error)
    __attribute__((weak_import));
extern const char *getprogname(void);

#define VAYU_ROW_MAX		16
#define VAYU_LABEL_MAX		48
#define VAYU_VALUE_MAX		192
#define VAYU_WALK_DEPTH		6u
#define VAYU_WALK_MAX		400u
#define VAYU_REARM_MAX		8

/* UITableViewStyleInsetGrouped (iOS 13+): the style every Settings pane uses */
#define VAYU_TABLE_STYLE_INSET_GROUPED	2L
/* UITableViewCellStyleValue1: the label on the left, the value on the right */
#define VAYU_CELL_STYLE_VALUE1		1L
/* UITableViewCellSelectionStyleNone */
#define VAYU_CELL_SELECTION_NONE	0L
/* UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight */
#define VAYU_AUTORESIZE_FLEX		18UL

/* =========================================================================
 * 1. The log: one write(2) per line, no lock, never a blocking wait
 *
 * f32 held state_lock across write().  Everything here is the opposite: the fd is opened once in
 * the constructor (before any other thread exists), a line is built in a stack buffer and written
 * with a single write(2) -- O_APPEND, one buffer, so two threads writing at once produce two whole
 * lines and never a mixed one.  The dedup table is entered with trylock and holds no syscall:
 * under contention a line is logged twice rather than lost, or waited for.
 * ========================================================================= */

static int vayu_log_fd = -1;
static int vayu_console_fd = -1;
static char vayu_tag[64];
static struct vp33_rate_limit vayu_console_rl;
static struct vp33_seen vayu_seen;
static pthread_mutex_t vayu_seen_lock = PTHREAD_MUTEX_INITIALIZER;

static int64_t
vayu_now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* (ctor only: one thread, before dyld has started anything else) */
static void
vayu_log_init(void)
{
	const char *name = getprogname();
	const char *tmp;

	snprintf(vayu_tag, sizeof(vayu_tag), "%s[%d]", name != NULL ? name : "prefs",
	    (int)getpid());
	vayu_log_fd = open("/private/var/mobile/Library/Preferences/vayu-prefs27.log",
	    O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (vayu_log_fd < 0) {
		vayu_log_fd = open("/private/var/mobile/Library/Logs/vayu-prefs27.log",
		    O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	}
	if (vayu_log_fd < 0) {
		tmp = getenv("TMPDIR");
		if (tmp != NULL && *tmp != 0) {
			char path[256];

			snprintf(path, sizeof(path), "%s/vayu-prefs27.log", tmp);
			vayu_log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
			    0644);
		}
	}
	if (vayu_log_fd < 0) {
		vayu_log_fd = open("/tmp/vayu-prefs27.log",
		    O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	}
	vayu_console_fd = open("/dev/console", O_WRONLY | O_CLOEXEC);
	vp33_rate_limit_init(&vayu_console_rl);
}

static void
vayu_write_line(const char *line, int len)
{
	if (line == NULL || len <= 0) {
		return;
	}
	if (vayu_log_fd >= 0) {
		(void)write(vayu_log_fd, line, (size_t)len);
	}
	if (vayu_console_fd >= 0 &&
	    vp33_rate_limit_allow(&vayu_console_rl, vayu_now_ms(), 30, 1000)) {
		(void)write(vayu_console_fd, line, (size_t)len);
	}
}

/* 1 = this (event, key) is new; never blocks, never allocates, never calls out */
static int
vayu_dedup_take(const char *event, const char *key)
{
	char dkey[VP33_KEY_MAX];
	int fresh;

	snprintf(dkey, sizeof(dkey), "%.32s|%.92s", event != NULL ? event : "?",
	    key != NULL ? key : "?");
	if (pthread_mutex_trylock(&vayu_seen_lock) != 0) {
		return 1;	/* (someone else is logging: log too, rather than wait for them) */
	}
	fresh = vp33_seen_take(&vayu_seen, dkey);
	pthread_mutex_unlock(&vayu_seen_lock);
	return fresh;
}

static void
vayu_emit(const char *event, const char *key, const char *detail, int dedup)
{
	char line[VP33_LINE_MAX];
	int length;

	if (dedup && !vayu_dedup_take(event, key)) {
		return;
	}
	length = vp33_line(line, sizeof(line), vayu_tag[0] != 0 ? vayu_tag : "prefs", event,
	    key, detail);
	vayu_write_line(line, length);
}

/* once per (event, key) for the life of the process */
static void
vayu_say(const char *event, const char *key, const char *detail)
{
	vayu_emit(event, key, detail, 1);
}

/* every time: state changes, exceptions, and the lines a diagnosis is read from */
static void
vayu_say_always(const char *event, const char *key, const char *detail)
{
	vayu_emit(event, key, detail, 0);
}

static void
vayu_log_exception(const char *where, NSException *ex)
{
	const char *name = NULL;
	const char *reason = NULL;

	if (ex != nil) {
		@try {
			name = [[ex name] UTF8String];
			reason = [[ex reason] UTF8String];
		} @catch (NSException *inner) {
			(void)inner;
			name = NULL;
			reason = NULL;
		}
	}
	vayu_say_always("objc-exception", where != NULL ? where : "?",
	    reason != NULL ? reason : (name != NULL ? name : "no exception object"));
}

static void
vayu_uncaught(NSException *ex)
{
	vayu_log_exception("uncaught", ex);
}

/* =========================================================================
 * 2. Boot arguments and the two gates, read once, in the constructor
 *
 * No hook reads kern.bootargs and no hook takes a lock to learn whether it is on: every flag
 * below is written once, before the first hook exists, and read afterwards as a plain int.
 * ========================================================================= */

static char vayu_bootargs[VP33_BOOTARGS_MAX];
static int vayu_gate;
static int vayu_about_fix;
static int vayu_native_push;
static int vayu_cell27;

static void
vayu_read_bootargs(void)
{
	size_t size = sizeof(vayu_bootargs);

	memset(vayu_bootargs, 0, sizeof(vayu_bootargs));
	if (sysctlbyname("kern.bootargs", vayu_bootargs, &size, NULL, 0) != 0) {
		vayu_bootargs[0] = 0;
	}
	vayu_bootargs[sizeof(vayu_bootargs) - 1] = 0;
	vayu_gate = vp33_gate(vayu_bootargs);
	vayu_about_fix = vayu_gate ? vp33_about_fix_on(vayu_bootargs) : 0;
	vayu_native_push = vayu_gate ? vp33_native_push_on(vayu_bootargs) : 0;
	vayu_cell27 = vayu_gate ? vp33_cell27_on(vayu_bootargs) : 0;
}

/* =========================================================================
 * 3. The MGGetBoolAnswer prologue patch (f31's, kept: it is the only thing that reaches the
 *    shared cache's callers, and it is the one part of f32 that f32d proved harmless)
 * ========================================================================= */

static struct vp33_keystore vayu_mg_keys;
static int vayu_mg_patched;

static bool
vayu_mg_forward(CFStringRef key)
{
	CFTypeRef value;
	bool yes;

	if (MGCopyAnswerWithError == NULL) {
		return false;
	}
	value = MGCopyAnswerWithError(key, NULL, NULL);
	yes = (value == kCFBooleanTrue);
	if (value != NULL) {
		CFRelease(value);
	}
	return yes;
}

/* the first 64 unique keys, each logged once (trylock: a contended log is dropped, not waited on) */
static void
vayu_mg_note(const char *name)
{
	char detail[96];
	int fresh;
	int n;

	if (name == NULL || *name == 0) {
		return;
	}
	if (pthread_mutex_trylock(&vayu_seen_lock) != 0) {
		return;
	}
	fresh = vp33_keystore_note(&vayu_mg_keys, name);
	n = vp33_keystore_count(&vayu_mg_keys);
	pthread_mutex_unlock(&vayu_seen_lock);
	if (fresh) {
		snprintf(detail, sizeof(detail), "asked, answered by MobileGestalt (%d of %d)", n,
		    VP33_MG_KEYS_MAX);
		vayu_say("mg27-key", name, detail);
	}
}

/*
 * What MGGetBoolAnswer is made to be.  Three things it must never do, and does not: take a lock
 * another thread can want while MobileGestalt is running, call anything ObjC, or re-enter itself
 * (the _Thread_local guard: a query MobileGestalt makes while answering one of ours is forwarded,
 * unlogged and unoverridden).
 */
static bool
vayu_mg_answer(CFStringRef key)
{
	static _Thread_local int in_mg;
	char name[VP33_KEY_MAX];
	bool answer = false;
	const char *why = NULL;

	if (key == NULL || CFGetTypeID(key) != CFStringGetTypeID()) {
		return vayu_mg_forward(key);
	}
	if (in_mg) {
		return vayu_mg_forward(key);
	}
	name[0] = 0;
	if (!CFStringGetCString(key, name, (CFIndex)sizeof(name), kCFStringEncodingUTF8)) {
		return vayu_mg_forward(key);
	}
	if (name[0] == 0) {
		return vayu_mg_forward(key);
	}
	in_mg = 1;
	if (vp33_mg_resolve(vayu_bootargs, name, vayu_cell27, &answer, &why)) {
		in_mg = 0;
		vayu_say("mg27-answer", name, why != NULL ? why : "safe answer");
		return answer;
	}
	in_mg = 0;
	vayu_mg_note(name);
	return vayu_mg_forward(key);
}

/* the other threads, stopped for the write and started again (only the ones this stopped) */
#define VAYU_THREADS_MAX	4096

struct vayu_threads {
	thread_act_array_t	list;
	mach_msg_type_number_t	count;
	mach_port_t		self;
	char			mine[VAYU_THREADS_MAX];
};

static void
vayu_threads_stop(struct vayu_threads *t)
{
	if (task_threads(mach_task_self(), &t->list, &t->count) != KERN_SUCCESS ||
	    t->list == NULL) {
		t->count = 0;
		return;
	}
	t->self = mach_thread_self();
	memset(t->mine, 0, sizeof(t->mine));
	if (t->count > VAYU_THREADS_MAX) {
		return;		/* (too many to stop: written with them running) */
	}
	for (mach_msg_type_number_t i = 0; i < t->count; i++) {
		if (t->list[i] != t->self && thread_suspend(t->list[i]) == KERN_SUCCESS) {
			t->mine[i] = 1;
		}
	}
}

static void
vayu_threads_go(struct vayu_threads *t)
{
	if (t->list != NULL) {
		for (mach_msg_type_number_t i = 0; i < t->count; i++) {
			if (i < VAYU_THREADS_MAX && t->mine[i]) {
				(void)thread_resume(t->list[i]);
			}
			(void)mach_port_deallocate(mach_task_self(), t->list[i]);
		}
		(void)vm_deallocate(mach_task_self(), (vm_address_t)t->list,
		    t->count * sizeof(thread_t));
		t->list = NULL;
	}
	if (t->self != MACH_PORT_NULL) {
		(void)mach_port_deallocate(mach_task_self(), t->self);
		t->self = MACH_PORT_NULL;
	}
}

/* the 16 bytes over the four at WHERE, or nothing of ours left there and 0 */
static int
vayu_mg_write(uintptr_t where, const struct vmg_prologue *pro,
    const uint32_t words[VMG_PATCH_WORDS])
{
	vm_address_t page = (vm_address_t)(where & ~(uintptr_t)(vm_page_size - 1));
	vm_size_t len = (vm_size_t)(((where + VMG_PATCH_BYTES + (uintptr_t)vm_page_size - 1) &
	    ~(uintptr_t)(vm_page_size - 1)) - page);
	struct vayu_threads threads;
	kern_return_t kr;

	vayu_threads_stop(&threads);
	kr = vm_protect(mach_task_self(), page, len, 0,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		vayu_threads_go(&threads);
		vayu_say_always("mg27", "MGGetBoolAnswer",
		    "the page will not turn writable: left alone");
		return 0;
	}
	memcpy((void *)where, words, VMG_PATCH_BYTES);
	kr = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	if (kr != KERN_SUCCESS) {
		memcpy((void *)where, pro->saved, VMG_PATCH_BYTES);
		(void)vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
		sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
		vayu_threads_go(&threads);
		vayu_say_always("mg27", "MGGetBoolAnswer",
		    "the page will not turn executable again: left alone");
		return 0;
	}
	sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
	vayu_threads_go(&threads);
	return 1;
}

static void
vayu_mg_install(void)
{
	struct vmg_prologue pro;
	const char *why = NULL;
	uint32_t words[VMG_PATCH_WORDS];
	uintptr_t where;
	void *at;
	void *target;
	char line[192];

	if (vayu_mg_patched) {
		return;
	}
	if (MGCopyAnswerWithError == NULL) {
		vayu_say_always("mg27", "MGGetBoolAnswer",
		    "no MGCopyAnswerWithError: left alone");
		return;
	}
	at = dlsym(RTLD_DEFAULT, "MGGetBoolAnswer");
	if (at == NULL) {
		vayu_say_always("mg27", "MGGetBoolAnswer", "not in this process: left alone");
		return;
	}
#if defined(VAYU_PTRAUTH)
	where = (uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	target = ptrauth_strip((void *)&vayu_mg_answer, ptrauth_key_function_pointer);
#else
	where = (uintptr_t)at;
	target = (void *)&vayu_mg_answer;
#endif
	{
		uintptr_t own_page = (uintptr_t)target & ~(uintptr_t)(vm_page_size - 1);
		uintptr_t tgt_page = where & ~(uintptr_t)(vm_page_size - 1);
		Dl_info di;

		memset(&di, 0, sizeof(di));
		(void)dladdr((const void *)where, &di);
		snprintf(line, sizeof(line), "f33 resolved where=0x%lx img=%s (own_page=0x%lx)",
		    (unsigned long)where, di.dli_fname ? di.dli_fname : "?",
		    (unsigned long)own_page);
		vayu_say_always("mg27", "MGGetBoolAnswer", line);
		if (tgt_page == own_page) {
			vayu_say_always("mg27", "MGGetBoolAnswer",
			    "GUARD: target is on our own __TEXT page, refusing vm_protect");
			return;
		}
	}
	if (!vmg_decode((const uint32_t *)where, &pro, &why)) {
		snprintf(line, sizeof(line), "not patched: %s", why != NULL ? why : "?");
		vayu_say_always("mg27", "MGGetBoolAnswer", line);
		return;
	}
	vmg_encode_branch((uint64_t)(uintptr_t)target, words);
	if (!vayu_mg_write(where, &pro, words)) {
		return;		/* (vayu_mg_write said why) */
	}
	vayu_mg_patched = 1;
	snprintf(line, sizeof(line), "patched over %s%s: MobileGestalt answered here",
	    vmg_kind_name(pro.kind), pro.pac ? " (arm64e, PAC stripped)" : "");
	vayu_say_always("mg27", "MGGetBoolAnswer", line);
}

/* =========================================================================
 * 4. ObjC plumbing: no UIKit methods declared anywhere, every call through objc_msgSend
 * ========================================================================= */

static id
vayu_get(id obj, SEL sel)
{
	if (obj == nil) {
		return nil;
	}
	return ((id (*)(id, SEL))objc_msgSend)(obj, sel);
}

/* the count of a collection, without asking it for another collection first */
static unsigned long
vayu_array_count(id list)
{
	if (list == nil) {
		return 0;
	}
	return (unsigned long)((unsigned long (*)(id, SEL))objc_msgSend)(list,
	    @selector(count));
}

/* the collection returned by obj's selector, counted */
static unsigned long
vayu_count(id obj, SEL sel)
{
	return obj != nil ? vayu_array_count(vayu_get(obj, sel)) : 0;
}

static const char *
vayu_utf8(id obj, SEL sel)
{
	id s;

	if (obj == nil) {
		return NULL;
	}
	s = ((id (*)(id, SEL))objc_msgSend)(obj, sel);
	if (s == nil) {
		return NULL;
	}
	return ((const char *(*)(id, SEL))objc_msgSend)(s, @selector(UTF8String));
}

static BOOL
vayu_flag(id obj, SEL sel)
{
	if (obj == nil) {
		return NO;
	}
	return ((BOOL (*)(id, SEL))objc_msgSend)(obj, sel);
}

static BOOL
vayu_responds(id obj, SEL sel)
{
	if (obj == nil) {
		return NO;
	}
	return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(obj, @selector(respondsToSelector:), sel);
}

static int
vayu_is_main(void)
{
	@try {
		id thread_class = (id)objc_getClass("NSThread");

		if (thread_class == nil) {
			return 0;
		}
		return ((BOOL (*)(id, SEL))objc_msgSend)(thread_class,
		    @selector(isMainThread)) ? 1 : 0;
	} @catch (NSException *ex) {
		(void)ex;
		return 0;
	}
}

/* the image a class lives in: no ObjC, no allocation, and it is the bundle a VC came from */
static const char *
vayu_image_path(Class cls)
{
	if (cls == Nil) {
		return NULL;
	}
	return class_getImageName(cls);
}

/* the walkers, declared here because the log and the decisions both use them */
static void vayu_walk_content(id view, unsigned depth, unsigned *nodes, unsigned *list,
    unsigned *text);
static unsigned long vayu_table_rows(id view, unsigned depth, unsigned *nodes);
static unsigned long vayu_pane_rows(id view);
static void vayu_log_vc(const char *event, id vc);
static int vayu_populate(id vc);
static int vayu_try_native_about(id nav, id blank);
static void vayu_arm_recheck(id nav, id vc);
static enum vp33_push_action vayu_observe(id nav, id vc, unsigned depth_after, int at_push);

/* main thread only: set while this file itself changes a navigation stack */
static int vayu_suppress_nav;

/* =========================================================================
 * 5. Every pushed / loaded view controller, in one line
 * ========================================================================= */

static void
vayu_log_vc(const char *event, id vc)
{
	char key[VP33_KEY_MAX];
	char detail[VP33_DETAIL_MAX];
	const char *cls;
	const char *title = NULL;
	const char *ntitle = NULL;
	const char *image = NULL;
	unsigned children = 0;
	unsigned nodes = 0;
	unsigned subs = 0;
	unsigned list = 0;
	unsigned text = 0;
	unsigned long rows = 0;
	int loaded = 0;
	int main_thread = vayu_is_main();

	if (vc == nil) {
		return;
	}
	cls = object_getClassName(vc);
	if (cls == NULL || *cls == 0) {
		cls = "?";
	}
	image = vayu_image_path(object_getClass(vc));
	if (main_thread) {
		@try {
			id view = nil;

			title = vayu_utf8(vc, @selector(title));
			ntitle = vayu_utf8(vayu_get(vc, @selector(navigationItem)),
			    @selector(title));
			loaded = vayu_flag(vc, @selector(isViewLoaded)) ? 1 : 0;
			children = (unsigned)vayu_count(vc, @selector(children));
			if (loaded) {
				/* (never forces a view load: the pane's own load is its own) */
				view = vayu_get(vc, @selector(view));
			}
			if (view != nil) {
				subs = (unsigned)vayu_count(view, @selector(subviews));
				vayu_walk_content(view, 0, &nodes, &list, &text);
				rows = vayu_pane_rows(view);
			}
		} @catch (NSException *ex) {
			vayu_log_exception(event, ex);
		}
	}
	snprintf(key, sizeof(key), "%s", cls);
	snprintf(detail, sizeof(detail),
	    "title=%s navtitle=%s bundle=%s loaded=%d subviews=%u list=%u text=%u rows=%lu "
	    "children=%u",
	    title != NULL && *title != 0 ? title : "-",
	    ntitle != NULL && *ntitle != 0 ? ntitle : "-",
	    image != NULL ? image : "-", loaded, subs, list, text, rows, children);
	vayu_say(event, key, detail);
}

/* =========================================================================
 * 6. Real device facts
 *
 * Every row is read from the running kernel at the moment the pane is drawn.  A helper that
 * cannot answer returns 0 and its row is not added: there is no default string anywhere in this
 * section.
 * ========================================================================= */

struct vayu_row {
	char label[VAYU_LABEL_MAX];
	char value[VAYU_VALUE_MAX];
};

static struct vayu_row vayu_rows[VAYU_ROW_MAX];
static int vayu_row_count;

static void
vayu_row_reset(void)
{
	memset(vayu_rows, 0, sizeof(vayu_rows));
	vayu_row_count = 0;
}

static void
vayu_row_add(const char *label, const char *value)
{
	if (label == NULL || *label == 0 || value == NULL || *value == 0) {
		return;
	}
	if (vayu_row_count >= VAYU_ROW_MAX) {
		return;
	}
	snprintf(vayu_rows[vayu_row_count].label, VAYU_LABEL_MAX, "%s", label);
	snprintf(vayu_rows[vayu_row_count].value, VAYU_VALUE_MAX, "%s", value);
	vayu_row_count++;
}

static int
vayu_sysctl_string(const char *name, char *out, size_t size)
{
	size_t len = size;

	if (name == NULL || out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	if (sysctlbyname(name, out, &len, NULL, 0) != 0 || len == 0) {
		out[0] = 0;
		return 0;
	}
	out[size - 1] = 0;
	return (int)strlen(out);
}

static int
vayu_sysctl_u64(const char *name, uint64_t *out)
{
	uint64_t value = 0;
	size_t len = sizeof(value);

	if (name == NULL || out == NULL) {
		return 0;
	}
	if (sysctlbyname(name, &value, &len, NULL, 0) != 0 || len != sizeof(value)) {
		return 0;
	}
	*out = value;
	return 1;
}

/* one string property of +[UIDevice currentDevice] */
static int
vayu_device_string(const char *selector_name, char *out, size_t size)
{
	id device;
	const char *value = NULL;

	if (out == NULL || size == 0 || selector_name == NULL) {
		return 0;
	}
	out[0] = 0;
	@try {
		device = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("UIDevice"),
		    @selector(currentDevice));
		if (device != nil) {
			value = vayu_utf8(device, sel_registerName(selector_name));
		}
	} @catch (NSException *ex) {
		(void)ex;
		value = NULL;
	}
	if (value == NULL || *value == 0) {
		return 0;
	}
	snprintf(out, size, "%s", value);
	return (int)strlen(out);
}

static int
vayu_kernel_release(char *out, size_t size)
{
	struct utsname u;

	if (out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	if (uname(&u) != 0 || u.release[0] == 0) {
		return 0;
	}
	snprintf(out, size, "%s", u.release);
	return (int)strlen(out);
}

static int
vayu_disk(uint64_t *total, uint64_t *available)
{
	struct statfs fs;

	if (total == NULL || available == NULL) {
		return 0;
	}
	memset(&fs, 0, sizeof(fs));
	if (statfs("/", &fs) != 0 || fs.f_bsize == 0) {
		return 0;
	}
	*total = (uint64_t)fs.f_blocks * (uint64_t)fs.f_bsize;
	*available = (uint64_t)fs.f_bavail * (uint64_t)fs.f_bsize;
	return *total > 0 ? 1 : 0;
}

/* the real en0 hardware address, from the interface list (six bytes, nothing else) */
static int
vayu_wifi_mac(uint8_t mac[6])
{
	struct ifaddrs *list = NULL;
	struct ifaddrs *ifa;
	int found = 0;

	if (mac == NULL) {
		return 0;
	}
	memset(mac, 0, 6);
	if (getifaddrs(&list) != 0 || list == NULL) {
		return 0;
	}
	for (ifa = list; ifa != NULL && !found; ifa = ifa->ifa_next) {
		const struct sockaddr_dl *sdl;

		if (ifa->ifa_name == NULL || strcmp(ifa->ifa_name, "en0") != 0 ||
		    ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_LINK) {
			continue;
		}
		sdl = (const struct sockaddr_dl *)(const void *)ifa->ifa_addr;
		if (sdl->sdl_alen == 6) {
			memcpy(mac, LLADDR(sdl), 6);
			found = 1;
		}
	}
	freeifaddrs(list);
	return found;
}

static void
vayu_collect_rows(void)
{
	char value[VAYU_VALUE_MAX];
	char product[64];
	char build[64];
	uint64_t number = 0;
	uint64_t total = 0;
	uint64_t available = 0;
	uint8_t mac[6];

	vayu_row_reset();
	if (vayu_device_string("name", value, sizeof(value)) > 0) {
		vayu_row_add("Name", value);
	}
	product[0] = 0;
	build[0] = 0;
	(void)vayu_device_string("systemVersion", product, sizeof(product));
	(void)vayu_sysctl_string("kern.osversion", build, sizeof(build));
	if (vp33_format_software_version(product[0] != 0 ? product : NULL,
	    build[0] != 0 ? build : NULL, value, sizeof(value)) > 0) {
		vayu_row_add("iOS Version", value);
	}
	if (vayu_sysctl_string("hw.machine", value, sizeof(value)) > 0) {
		vayu_row_add("Model", value);
	}
	if (vayu_sysctl_u64("hw.ncpu", &number) && number > 0) {
		snprintf(value, sizeof(value), "%llu", (unsigned long long)number);
		vayu_row_add("CPU Cores", value);
	}
	if (vayu_sysctl_u64("hw.memsize", &number) && number > 0 &&
	    vp33_format_gib(number, value, sizeof(value)) > 0) {
		vayu_row_add("Memory", value);
	}
	if (vayu_disk(&total, &available)) {
		if (vp33_format_capacity(total, value, sizeof(value)) > 0) {
			vayu_row_add("Capacity", value);
		}
		if (vp33_format_available(available, value, sizeof(value)) > 0) {
			vayu_row_add("Available", value);
		}
	}
	if (vayu_wifi_mac(mac) && vp33_mac_is_usable(mac) &&
	    vp33_format_mac(mac, value, sizeof(value)) > 0) {
		vayu_row_add("Wi-Fi Address", value);
	}
	if (vayu_kernel_release(value, sizeof(value)) > 0) {
		vayu_row_add("Kernel", value);
	}
}

/* =========================================================================
 * 7. The table an empty About pane gets: a real UITableView, inset grouped, with a data source
 *    built at runtime (no UIKit in the link, no block, no reuse queue to get wrong)
 * ========================================================================= */

static void *
vayu_about_source(void);

static long
vayu_src_sections(id self, SEL _cmd, id table)
{
	(void)self;
	(void)_cmd;
	(void)table;
	return 1;	/* every row of this pane is in section 0 */
}

static unsigned long
vayu_src_rows(id self, SEL _cmd, id table)
{
	(void)self;
	(void)_cmd;
	(void)table;
	return (unsigned long)vayu_row_count;
}

static id
vayu_src_cell(id self, SEL _cmd, id table, id indexPath)
{
	long row = 0;
	id cell = nil;
	id label;
	id detail;

	(void)self;
	(void)_cmd;
	(void)table;
	@try {
		row = ((long (*)(id, SEL))objc_msgSend)(indexPath, @selector(row));
		if (row < 0 || row >= (long)vayu_row_count) {
			row = 0;
		}
		cell = ((id (*)(id, SEL, long, id))objc_msgSend)(
		    ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("UITableViewCell"),
			@selector(alloc)),
		    @selector(initWithStyle:reuseIdentifier:), VAYU_CELL_STYLE_VALUE1, nil);
		if (cell == nil) {
			return nil;
		}
		label = vayu_get(cell, @selector(textLabel));
		if (label != nil) {
			id text = ((id (*)(id, SEL, const char *))objc_msgSend)(
			    (id)objc_getClass("NSString"),
			    @selector(stringWithUTF8String:), vayu_rows[row].label);

			if (text != nil) {
				((void (*)(id, SEL, id))objc_msgSend)(label, @selector(setText:),
				    text);
			}
		}
		detail = vayu_get(cell, @selector(detailTextLabel));
		if (detail != nil) {
			id text = ((id (*)(id, SEL, const char *))objc_msgSend)(
			    (id)objc_getClass("NSString"),
			    @selector(stringWithUTF8String:), vayu_rows[row].value);

			if (text != nil) {
				((void (*)(id, SEL, id))objc_msgSend)(detail,
				    @selector(setText:), text);
			}
		}
		((void (*)(id, SEL, long))objc_msgSend)(cell, @selector(setSelectionStyle:),
		    VAYU_CELL_SELECTION_NONE);
	} @catch (NSException *ex) {
		vayu_log_exception("about-cell", ex);
		return nil;
	}
	return cell;
}

/* the data source: one object, made once, kept for the life of the process */
static void *
vayu_about_source(void)
{
	static void *kept;

	if (kept != NULL) {
		return kept;
	}
	@try {
		Class cls = (Class)objc_getClass("VayuPrefs27AboutSource");

		if (cls == Nil) {
			cls = objc_allocateClassPair((Class)objc_getClass("NSObject"),
			    "VayuPrefs27AboutSource", 0);
			if (cls == Nil) {
				return NULL;
			}
			/* ("q@:@" / "Q@:@@q" / "@@:@@" -- NSInteger out, id out, id out) */
			class_addMethod(cls, @selector(numberOfSectionsInTableView:),
			    (IMP)vayu_src_sections, "q@:@");
			class_addMethod(cls, @selector(tableView:numberOfRowsInSection:),
			    (IMP)vayu_src_rows, "Q@:@@q");
			class_addMethod(cls, @selector(tableView:cellForRowAtIndexPath:),
			    (IMP)vayu_src_cell, "@@:@@");
			objc_registerClassPair(cls);
		}
		{
			id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, @selector(alloc));

			obj = ((id (*)(id, SEL))objc_msgSend)(obj, @selector(init));
			if (obj == nil) {
				return NULL;
			}
			kept = (__bridge_retained void *)obj;
		}
	} @catch (NSException *ex) {
		vayu_log_exception("about-source", ex);
		return NULL;
	}
	return kept;
}

static char vayu_table_key;

static int
vayu_build_table(id vc)
{
	Class table_class;
	id view;
	void *source;
	id table;
	vayu_cgrect frame;

	if (vc == nil) {
		return 0;
	}
	table_class = (Class)objc_getClass("UITableView");
	if (table_class == Nil || objc_getClass("UITableViewCell") == Nil) {
		vayu_say_always("about-fill", "UITableView", "not in this process: nothing drawn");
		return 0;
	}
	source = vayu_about_source();
	if (source == NULL) {
		vayu_say_always("about-fill", "dataSource", "the data source could not be made");
		return 0;
	}
	view = vayu_get(vc, @selector(view));
	if (view == nil) {
		vayu_say_always("about-fill", "view", "no view (not loaded): nothing drawn");
		return 0;
	}
	frame = ((vayu_cgrect (*)(id, SEL))objc_msgSend)(view, @selector(bounds));
	table = ((id (*)(id, SEL, vayu_cgrect, long))objc_msgSend)(
	    ((id (*)(id, SEL))objc_msgSend)((id)table_class, @selector(alloc)),
	    @selector(initWithFrame:style:), frame, VAYU_TABLE_STYLE_INSET_GROUPED);
	if (table == nil) {
		vayu_say_always("about-fill", "initWithFrame:style:", "returned nil");
		return 0;
	}
	((void (*)(id, SEL, id))objc_msgSend)(table, @selector(setDataSource:),
	    (__bridge id)source);
	((void (*)(id, SEL, id))objc_msgSend)(table, @selector(setDelegate:),
	    (__bridge id)source);
	((void (*)(id, SEL, unsigned long))objc_msgSend)(table,
	    @selector(setAutoresizingMask:), VAYU_AUTORESIZE_FLEX);
	((void (*)(id, SEL))objc_msgSend)(table, @selector(reloadData));
	((void (*)(id, SEL, id))objc_msgSend)(view, @selector(addSubview:), table);
	objc_setAssociatedObject(vc, &vayu_table_key, table,
	    OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return 1;
}

/* the walkers: bounded in depth and in nodes, no view load, no allocation */

static unsigned long
vayu_table_rows(id view, unsigned depth, unsigned *nodes)
{
	unsigned long rows = 0;
	id kids;
	unsigned long n;
	unsigned long i;

	if (view == nil || nodes == NULL || depth > VAYU_WALK_DEPTH ||
	    *nodes >= VAYU_WALK_MAX) {
		return 0;
	}
	(*nodes)++;
	@try {
		Class table_class = (Class)objc_getClass("UITableView");

		if (table_class != Nil &&
		    ((BOOL (*)(id, SEL, Class))objc_msgSend)(view, @selector(isKindOfClass:),
			table_class)) {
			long sections = 0;
			long section;

			if (vayu_responds(view, @selector(numberOfSections))) {
				sections = ((long (*)(id, SEL))objc_msgSend)(view,
				    @selector(numberOfSections));
			}
			if (sections > 4) {
				sections = 4;
			}
			for (section = 0; section < sections; section++) {
				rows += (unsigned long)((long (*)(id, SEL, long))objc_msgSend)(
				    view, @selector(numberOfRowsInSection:), section);
			}
		}
	} @catch (NSException *ex) {
		(void)ex;
	}
	kids = vayu_get(view, @selector(subviews));
	n = vayu_array_count(kids);
	for (i = 0; i < n; i++) {
		id kid = nil;

		@try {
			kid = ((id (*)(id, SEL, unsigned long))objc_msgSend)(kids,
			    @selector(objectAtIndex:), i);
		} @catch (NSException *ex) {
			(void)ex;
			kid = nil;
		}
		rows += vayu_table_rows(kid, depth + 1, nodes);
	}
	return rows;
}

static void
vayu_walk_content(id view, unsigned depth, unsigned *nodes, unsigned *list, unsigned *text)
{
	id kids;
	unsigned long n;
	unsigned long i;

	if (view == nil || nodes == NULL || list == NULL || text == NULL ||
	    depth > VAYU_WALK_DEPTH || *nodes >= VAYU_WALK_MAX) {
		return;
	}
	(*nodes)++;
	switch (vp33_view_kind_for_class(object_getClassName(view))) {
	case VP33_VIEW_LIST:
		(*list)++;
		break;
	case VP33_VIEW_TEXT:
		(*text)++;
		break;
	case VP33_VIEW_OTHER:
	default:
		break;
	}
	kids = vayu_get(view, @selector(subviews));
	n = vayu_array_count(kids);
	for (i = 0; i < n; i++) {
		id kid = nil;

		@try {
			kid = ((id (*)(id, SEL, unsigned long))objc_msgSend)(kids,
			    @selector(objectAtIndex:), i);
		} @catch (NSException *ex) {
			(void)ex;
			kid = nil;
		}
		vayu_walk_content(kid, depth + 1, nodes, list, text);
	}
}

static unsigned long
vayu_pane_rows(id view)
{
	unsigned nodes = 0;

	return vayu_table_rows(view, 0, &nodes);
}

/* =========================================================================
 * 8. Fill the pushed About pane, if and only if it is still blank
 * ========================================================================= */

static int
vayu_populate(id vc)
{
	unsigned long pane_rows;
	int already;
	char line[VP33_DETAIL_MAX];
	char detail[VAYU_VALUE_MAX];
	int i;

	if (vc == nil) {
		return 0;
	}
	if (!vayu_flag(vc, @selector(isViewLoaded))) {
		vayu_say_always("about-fill", "skipped",
		    "the pane has not loaded its view: not forcing it");
		return 0;
	}
	already = objc_getAssociatedObject(vc, &vayu_table_key) != nil ? 1 : 0;
	pane_rows = vayu_pane_rows(vayu_get(vc, @selector(view)));
	vayu_collect_rows();
	if (!vp33_table_population_ok(vayu_row_count, already, pane_rows)) {
		snprintf(line, sizeof(line), "not filled: rows=%d already=%d pane_rows=%lu",
		    vayu_row_count, already, pane_rows);
		vayu_say_always("about-fill", "skipped", line);
		return 0;
	}
	if (!vayu_build_table(vc)) {
		return 0;
	}
	snprintf(line, sizeof(line), "filled: style=insetGrouped rows=%d", vayu_row_count);
	vayu_say_always("about-fill", object_getClassName(vc), line);
	for (i = 0; i < vayu_row_count && i < 3; i++) {
		snprintf(detail, sizeof(detail), "%s = %s", vayu_rows[i].label,
		    vayu_rows[i].value);
		vayu_say_always("about-fact", vayu_rows[i].label, detail);
	}
	return 1;
}

/* =========================================================================
 * 9. Native first: AboutSettings.bundle's own PSGAboutController
 *
 * Deliberately not called from a hooked UIKit frame: it runs from the 600 ms block, on the main
 * queue, with nothing on the stack that holds a bundle lock -- which is exactly the position f32
 * was not in when it called -[NSBundle loadAndReturnError:] from its own hook.
 * ========================================================================= */

static int vayu_native_tried;

static int
vayu_try_native_about(id nav, id blank)
{
	NSBundle *bundle = nil;
	NSError *error = nil;
	Class cls = Nil;
	id vc = nil;
	id stack;
	id next;
	id parent = nil;
	unsigned long count;
	unsigned long i;

	if (nav == nil) {
		return 0;
	}
	if (vayu_native_tried) {
		vayu_say_always("about-native", "skipped", "already tried once in this process");
		return 0;
	}
	vayu_native_tried = 1;
	@try {
		cls = (Class)objc_getClass("PSGAboutController");
		if (cls == Nil) {
			bundle = [NSBundle bundleWithPath:
			    @"/System/Library/PreferenceBundles/AboutSettings.bundle"];
			if (bundle == nil) {
				vayu_say_always("about-native", "bundle",
				    "AboutSettings.bundle not found");
				return 0;
			}
			if (![bundle isLoaded] && ![bundle loadAndReturnError:&error]) {
				vayu_say_always("about-native", "load",
				    error != nil
				        ? (const char *)[[error localizedDescription] UTF8String]
				        : "loadAndReturnError: failed");
				return 0;
			}
			cls = [bundle principalClass];
			if (cls == Nil) {
				cls = (Class)objc_getClass("PSGAboutController");
			}
		}
		if (cls == Nil) {
			vayu_say_always("about-native", "PSGAboutController",
			    "the bundle loaded without one");
			return 0;
		}
		vc = ((id (*)(id, SEL))objc_msgSend)(
		    ((id (*)(id, SEL))objc_msgSend)((id)cls, @selector(alloc)),
		    @selector(init));
		if (vc == nil) {
			vayu_say_always("about-native", "PSGAboutController",
			    "alloc/init returned nil");
			return 0;
		}
		if (vayu_responds(vc, @selector(setRootController:))) {
			((void (*)(id, SEL, id))objc_msgSend)(vc,
			    @selector(setRootController:), nav);
		}
		stack = vayu_get(nav, @selector(viewControllers));
		count = vayu_array_count(stack);
		if (count >= 2) {
			parent = ((id (*)(id, SEL, unsigned long))objc_msgSend)(stack,
			    @selector(objectAtIndex:), count - 2);
		}
		if (parent != nil && parent != blank &&
		    vayu_responds(vc, @selector(setParentController:))) {
			((void (*)(id, SEL, id))objc_msgSend)(vc,
			    @selector(setParentController:), parent);
		}
		if (vayu_responds(vc, @selector(reloadSpecifiers))) {
			((void (*)(id, SEL))objc_msgSend)(vc, @selector(reloadSpecifiers));
		}
		/* the same stack, with this pane where the blank one was */
		next = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSMutableArray"),
		    @selector(alloc));
		next = ((id (*)(id, SEL))objc_msgSend)(next, @selector(init));
		if (next == nil) {
			return 0;
		}
		for (i = 0; i < count; i++) {
			id member = ((id (*)(id, SEL, unsigned long))objc_msgSend)(stack,
			    @selector(objectAtIndex:), i);

			if (member != blank) {
				((void (*)(id, SEL, id))objc_msgSend)(next,
				    @selector(addObject:), member);
			}
		}
		((void (*)(id, SEL, id))objc_msgSend)(next, @selector(addObject:), vc);
		vayu_suppress_nav = 1;
		((void (*)(id, SEL, id, BOOL))objc_msgSend)(nav,
		    @selector(setViewControllers:animated:), next, NO);
		vayu_suppress_nav = 0;
		(void)vayu_get(vc, @selector(view));
		vayu_say_always("about-native", "PSGAboutController",
		    "placed in the About stack (native first)");
		vayu_arm_recheck(nav, vc);	/* (and fill it too, if it drew nothing) */
		return 1;
	} @catch (NSException *ex) {
		vayu_suppress_nav = 0;
		vayu_log_exception("about-native", ex);
		return 0;
	}
}

/* =========================================================================
 * 10. The 600 ms look, on the main queue, through dispatch_after_f (no blocks)
 * ========================================================================= */

struct vayu_after {
	void	*nav;
	void	*vc;
	int	attempt;
};

static int vayu_armed;

static void
vayu_after_fire(void *context)
{
	struct vayu_after *a = (struct vayu_after *)context;
	id nav;
	id vc;
	enum vp33_push_action action = VP33_ACT_LEAVE;

	if (a == NULL) {
		return;
	}
	nav = (__bridge id)a->nav;
	vc = (__bridge id)a->vc;
	@try {
		id top = nav != nil ? vayu_get(nav, @selector(topViewController)) : nil;

		if (top != nil && top != vc) {
			vayu_say_always("about-recheck", "stale",
			    "the pane is no longer on top: left alone");
		} else if (vc != nil) {
			action = vayu_observe(nav, vc,
			    (unsigned)vayu_count(nav, @selector(viewControllers)), 0);
			if (action == VP33_ACT_NATIVE_FIRST && !vayu_try_native_about(nav, vc)) {
				action = VP33_ACT_POPULATE;
			}
			if (action == VP33_ACT_POPULATE) {
				(void)vayu_populate(vc);
			}
		}
	} @catch (NSException *ex) {
		vayu_log_exception("about-recheck", ex);
	}
	if (a->nav != NULL) {
		CFRelease(a->nav);
	}
	if (a->vc != NULL) {
		CFRelease(a->vc);
	}
	free(a);
}

static void
vayu_arm_recheck(id nav, id vc)
{
	struct vayu_after *a;

	if (nav == nil || vc == nil) {
		return;
	}
	if (!vayu_is_main()) {
		return;		/* (nav pushes are main-thread; a background one is not ours) */
	}
	if (vayu_armed >= VAYU_REARM_MAX) {
		return;
	}
	a = (struct vayu_after *)calloc(1, sizeof(*a));
	if (a == NULL) {
		return;
	}
	a->nav = (void *)(__bridge_retained CFTypeRef)nav;
	a->vc = (void *)(__bridge_retained CFTypeRef)vc;
	a->attempt = 1;
	vayu_armed++;
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW,
	    (int64_t)VP33_RECHECK_MS * NSEC_PER_MSEC), dispatch_get_main_queue(), a,
	    vayu_after_fire);
}

/* =========================================================================
 * 11. The observation and its decision (one log line, one answer, no UIKit mutation)
 * ========================================================================= */

static enum vp33_push_action
vayu_observe(id nav, id vc, unsigned depth_after, int at_push)
{
	struct vp33_observation o;
	enum vp33_push_action action = VP33_ACT_LEAVE;
	char key[VP33_KEY_MAX];
	char detail[VP33_DETAIL_MAX];
	const char *cls;
	const char *title = NULL;
	const char *ntitle = NULL;
	unsigned nodes = 0;

	(void)nav;
	if (vc == nil) {
		return VP33_ACT_LEAVE;
	}
	cls = object_getClassName(vc);
	if (cls == NULL || *cls == 0) {
		cls = "?";
	}
	memset(&o, 0, sizeof(o));
	o.native_push_on = vayu_native_push;
	o.is_about_class = vp33_class_is_about_like(cls);
	o.is_hosting = vp33_class_is_swiftui_hosting(cls);
	o.is_nav_hosting = vp33_class_is_swiftui_nav_hosting(cls);
	o.is_exhost = vp33_class_is_exhost(cls);
	o.depth_after = depth_after;
	o.about_loaded = objc_getClass("PSGAboutController") != Nil ? 1 : 0;
	if (vayu_is_main()) {
		@try {
			id view = nil;

			title = vayu_utf8(vc, @selector(title));
			ntitle = vayu_utf8(vayu_get(vc, @selector(navigationItem)),
			    @selector(title));
			o.title_is_about = vp33_title_is_about(title) ||
			    vp33_title_is_about(ntitle);
			if (vayu_flag(vc, @selector(isViewLoaded))) {
				view = vayu_get(vc, @selector(view));
			}
			if (view != nil) {
				o.subviews = (unsigned)vayu_count(view, @selector(subviews));
				vayu_walk_content(view, 0, &nodes, &o.list_like, &o.labels);
				o.table_rows = (unsigned)vayu_pane_rows(view);
			}
			action = at_push ? vp33_push_decide(&o) : vp33_recheck_decide(&o);
		} @catch (NSException *ex) {
			vayu_log_exception("about-observe", ex);
			return VP33_ACT_LEAVE;
		}
	}
	snprintf(key, sizeof(key), "%s", cls);
	snprintf(detail, sizeof(detail),
	    "%s title=%s navtitle=%s depth=%u subviews=%u list=%u text=%u rows=%u about=%d "
	    "native=%d decide=%s",
	    at_push ? "push" : "recheck", title != NULL && *title != 0 ? title : "-",
	    ntitle != NULL && *ntitle != 0 ? ntitle : "-", depth_after, o.subviews,
	    o.list_like, o.labels, o.table_rows, o.about_loaded, o.native_push_on,
	    vp33_push_action_name(action));
	vayu_say_always(at_push ? "about-push" : "about-recheck", key, detail);
	return action;
}

/* =========================================================================
 * 12. The three hooks
 *
 * Each one: its own _Thread_local guard, no lock, no allocation in the common path, the original
 * forwarded untouched, and every line this file adds wrapped in @try/@catch.
 * ========================================================================= */

static IMP vayu_orig_vdl;
static IMP vayu_orig_push;
static IMP vayu_orig_set;
static int vayu_hooked;
static _Thread_local int vayu_in_vdl;
static _Thread_local int vayu_in_push;
static _Thread_local int vayu_in_set;

static void
vayu_vdl(id self, SEL _cmd)
{
	int outer;

	if (vayu_orig_vdl == NULL) {
		return;
	}
	outer = vp33_reentry_enter(&vayu_in_vdl);
	if (outer && vayu_about_fix) {
		@try {
			vayu_say("nav-vdl", object_getClassName(self), "viewDidLoad");
		} @catch (NSException *ex) {
			vayu_log_exception("nav-vdl", ex);
		}
	}
	((void (*)(id, SEL))vayu_orig_vdl)(self, _cmd);
	if (outer && vayu_about_fix) {
		@try {
			vayu_log_vc("uivc", self);
		} @catch (NSException *ex) {
			vayu_log_exception("uivc", ex);
		}
	}
	vp33_reentry_leave(&vayu_in_vdl);
}

static void
vayu_push(id self, SEL _cmd, id vc, BOOL animated)
{
	enum vp33_push_action action = VP33_ACT_LEAVE;
	unsigned depth = 0;
	int outer;

	if (vayu_orig_push == NULL) {
		return;
	}
	if (vayu_suppress_nav) {
		((void (*)(id, SEL, id, BOOL))vayu_orig_push)(self, _cmd, vc, animated);
		return;
	}
	outer = vp33_reentry_enter(&vayu_in_push);
	if (outer && vayu_about_fix) {
		@try {
			depth = (unsigned)vayu_count(self, @selector(viewControllers)) + 1u;
			vayu_say("nav-class", object_getClassName(self), "pushed a controller");
		} @catch (NSException *ex) {
			vayu_log_exception("nav-class", ex);
		}
		action = vayu_observe(self, vc, depth, 1);
	}
	((void (*)(id, SEL, id, BOOL))vayu_orig_push)(self, _cmd, vc, animated);
	if (outer) {
		if (vayu_about_fix) {
			@try {
				vayu_log_vc("about-pushed", vc);
			} @catch (NSException *ex) {
				vayu_log_exception("about-pushed", ex);
			}
		}
		if (action == VP33_ACT_WATCH) {
			vayu_arm_recheck(self, vc);
		}
	}
	vp33_reentry_leave(&vayu_in_push);
}

static void
vayu_set_stack(id self, SEL _cmd, id list, BOOL animated)
{
	enum vp33_push_action action = VP33_ACT_LEAVE;
	id last = nil;
	unsigned depth = 0;
	int outer;

	if (vayu_orig_set == NULL) {
		return;
	}
	if (vayu_suppress_nav) {
		((void (*)(id, SEL, id, BOOL))vayu_orig_set)(self, _cmd, list, animated);
		return;
	}
	outer = vp33_reentry_enter(&vayu_in_set);
	if (outer && vayu_about_fix) {
		@try {
			depth = (unsigned)vayu_array_count(list);
			if (depth > 0) {
				last = ((id (*)(id, SEL))objc_msgSend)(list,
				    @selector(lastObject));
			}
		} @catch (NSException *ex) {
			vayu_log_exception("nav-set", ex);
			last = nil;
		}
		if (last != nil) {
			action = vayu_observe(self, last, depth, 1);
		}
	}
	((void (*)(id, SEL, id, BOOL))vayu_orig_set)(self, _cmd, list, animated);
	if (outer) {
		if (last != nil && vayu_about_fix) {
			@try {
				vayu_log_vc("about-pushed", last);
			} @catch (NSException *ex) {
				vayu_log_exception("about-pushed", ex);
			}
		}
		if (action == VP33_ACT_WATCH) {
			vayu_arm_recheck(self, last);
		}
	}
	vp33_reentry_leave(&vayu_in_set);
}

/*
 * One install, in the constructor, and never again.  The original IMP is read first and checked:
 * a method that is not there is left alone, a method whose IMP is NULL is left alone, and a method
 * already carrying our own IMP is not wrapped twice (f32 could do none of the three).
 */
static int
vayu_hook_one(const char *cls_name, const char *sel_name, IMP replacement, IMP *original,
    int is_class_method)
{
	char detail[192];

	if (original == NULL || replacement == NULL || cls_name == NULL || sel_name == NULL) {
		return 0;
	}
	@try {
		Class cls = (Class)objc_getClass(cls_name);
		SEL sel = sel_registerName(sel_name);
		Method method;
		IMP old;

		if (cls == Nil) {
			snprintf(detail, sizeof(detail), "%-34s class not in this process",
			    sel_name);
			vayu_say_always("objc-hook", cls_name, detail);
			return 0;
		}
		method = is_class_method ? class_getClassMethod(cls, sel)
		                         : class_getInstanceMethod(cls, sel);
		if (method == NULL) {
			snprintf(detail, sizeof(detail), "%-34s no such method", sel_name);
			vayu_say_always("objc-hook", cls_name, detail);
			return 0;
		}
		old = method_getImplementation(method);
		if (old == NULL) {
			snprintf(detail, sizeof(detail), "%-34s the IMP is NULL: not replaced",
			    sel_name);
			vayu_say_always("objc-hook", cls_name, detail);
			return 0;
		}
		if (old == replacement) {
			snprintf(detail, sizeof(detail), "%-34s already ours", sel_name);
			vayu_say_always("objc-hook", cls_name, detail);
			return 0;
		}
		*original = old;
		(void)method_setImplementation(method, replacement);
		snprintf(detail, sizeof(detail), "%-34s in", sel_name);
		vayu_say_always("objc-hook", cls_name, detail);
		return 1;
	} @catch (NSException *ex) {
		vayu_log_exception(cls_name, ex);
		return 0;
	}
}

static void
vayu_install_hooks(void)
{
	if (vayu_hooked) {
		return;
	}
	vayu_hooked = 1;	/* (this only ever runs from the constructor) */
	vayu_hook_one("UIViewController", "viewDidLoad", (IMP)vayu_vdl, &vayu_orig_vdl, 0);
	vayu_hook_one("UINavigationController", "pushViewController:animated:", (IMP)vayu_push,
	    &vayu_orig_push, 0);
	vayu_hook_one("UINavigationController", "setViewControllers:animated:",
	    (IMP)vayu_set_stack, &vayu_orig_set, 0);
}

/* =========================================================================
 * 13. The constructor
 * ========================================================================= */

__attribute__((constructor)) static void
vayu_prefs27_start(void)
{
	char detail[320];

	vayu_log_init();
	vayu_read_bootargs();
	snprintf(detail, sizeof(detail),
	    "f33 on=%d about=%d native=%d cell27=%d keys=%d log=%s", vayu_gate, vayu_about_fix,
	    vayu_native_push, vayu_cell27, VP33_MG_KEYS_MAX,
	    vayu_log_fd >= 0 ? "open" : "none");
	vayu_say_always("ctor", "prefs27", detail);
	/*
	 * The prologue patch has its own boot argument and does not need the gate (f31's argument,
	 * kept): a pane that asks MobileGestalt while it loads already gets the answers.
	 */
	if (vp33_mg_patch_on(vayu_bootargs)) {
		vayu_mg_install();
	}
	if (!vayu_gate) {
		return;
	}
	if (vayu_about_fix) {
		NSSetUncaughtExceptionHandler(vayu_uncaught);
		/*
		 * The one install.  No hook below can install, replace or uninstall anything, which
		 * is the structural fix for f32: its installers ran from inside the very framework
		 * calls they had replaced, holding their own lock across the objc runtime's.
		 */
		vayu_install_hooks();
	}
}
