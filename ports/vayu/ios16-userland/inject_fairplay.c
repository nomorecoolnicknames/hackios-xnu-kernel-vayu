/*
 * libhakios.fairplay.dylib: code of ours inside fairplayd.H2 (see inject.c for how it gets there).
 *
 * Why. The App Store's front page never loads, and the root of that is not in the store: an
 * AppleMediaServices thread inside appstored sits in a Mach call in _AMSFairPlayGetDeviceType
 * waiting for a reply, and seventeen promises queue behind that one wait (src/inject_store.c). The
 * reply never comes because com.apple.fairplayd.H2 starts, exits 0 at once and is restarted by
 * launchd every ten seconds -- 34 times in a six-minute session, each "Service only ran for 0
 * seconds". It does not crash; it declines to work. A daemon in that state leaves no failed lookup
 * at all, which is why the shape was invisible to the method that found apsd.
 *
 * What this does. Nothing is replaced: it only watches, through dyld's interposing (__DATA,__interpose,
 * as src/inject_app.c does), the four calls that decide whether fairplayd has anything to work with:
 *   IOServiceMatching            -- THE NAME IT LOOKS FOR, which is the one thing a driver of ours
 *                                   has to answer to; the binary is obfuscated and does not carry it
 *                                   as a plain string, so it is asked for at run time instead of guessed
 *   IOServiceGetMatchingServices -- and whether anything was found
 *   IOServiceOpen                -- the user client it wants (its entitlement names
 *                                   com_apple_driver_FairPlayIOKitUserClient) and the type
 *   IOConnectCallMethod          -- every selector it then sends, which is the minimum set a stub
 *                                   would have to implement
 * and exit(), with a walk up the frame pointers, which says where it decides to leave.
 *
 * The fault reporter is here as well: an Objective-C exception ends in abort(), and iOS answers a
 * crash in a stock daemon with "Failed to send exception EXC_CORPSE_NOTIFY" and nothing else.
 *
 * WHAT IT ANSWERED, and it says the obvious next step would have been the wrong one. Over three runs:
 *   argv[0] = /usr/sbin/fairplayd.H2, one argument, as Apple's own job plist asks for (ours matches
 *     it field for field but KeepAlive, which mkjobs.py drops; MachServices are all three there)
 *   open() of the CoreFoundation and containermanagerd feature flags, and of /usr/sbin/Info.plist
 *     -- CFBundle finding its own bundle, and nothing else. WITH THE RESULTS, which is the only way
 *     to tell "it read the flags" from "it tried and got ENOENT": the four that exist on the volume
 *     are opened successfully (Global.plist, GlobalDisclosures.plist, Domain/CoreFoundation.plist,
 *     Domain/containermanagerd.plist -> fd 3), and every -1 is a file a stock iPhone has not got
 *     either (/Library/Preferences/FeatureFlags/..., Settings.plist, Profiles.plist, and
 *     /usr/sbin/Info.plist, which no unbundled daemon has). Nothing it needs is missing from this
 *     image: the feature flags are not the reason it leaves.
 *   NOT ONE IOServiceMatching, IOServiceGetMatchingService(s), IOServiceOpen or IOConnectCallMethod
 *   no xpc_connection_create_mach_service, no sysctlbyname, no dlopen, no stat or mkdir of its own
 *   the exit handler runs, so it leaves of its own accord -- and neither exit() nor _exit() nor
 *     abort() is caught, so main simply returns
 *   and the sampler: every program counter of its ~10 ms of life, 13 to 25 samples, lies inside its
 *     own binary (0x1000d9a40 to 0x1008565ac, which is 0xd9a40 to 0x8565ac into the file). Not one
 *     sample in the shared cache.
 * So it decides with code we cannot interpose, inlining whatever syscalls it makes -- which is what
 * an obfuscated FairPlay binary would do on purpose. IT NEVER ASKS IOKIT FOR ANYTHING, so a stub of
 * com_apple_driver_FairPlayIOKit in the kernel, which was the plan after the last finding, would not
 * be reached at all: the daemon gives up before that. (Its entitlement does name
 * com_apple_driver_FairPlayIOKitUserClient, which is what made the driver look like the next step.)
 * One guess checked and killed before it cost a run: not the platform-binary flag. iOS's own
 * binaries are ad hoc signed and this kernel marks exactly those as platform binaries
 * (bsd/kern/kern_minimac.c), so fairplayd is one here.
 * Two warnings for whoever reads this next.
 * AN ENTITLEMENT NAMES WHAT A PROGRAM MAY DO, NEVER WHAT IT DOES. fairplayd's signature carries
 * com.apple.security.iokit-user-client-class = com_apple_driver_FairPlayIOKitUserClient, and on that
 * evidence a kernel driver looked like the obvious next piece of work. It never opens one. The
 * entitlement is permission, not behaviour, and one run of watching beat a day of writing.
 * AND mkjobs.py DROPS KeepAlive from the job plists it makes (ours is Apple's field for field
 * otherwise, MachServices included). Harmless here -- launchd restarts fairplayd anyway, on demand,
 * 34 times in six minutes -- but worth knowing, because a daemon that is meant to stay resident and
 * is not kept alive looks exactly like a daemon that quits, and two shapes with the same log have
 * cost this project an evening once already.
 *
 * WHAT THE SYSTEM-CALL TRACE ADDS (systrace=2 systrace_name=fairplayd.H2, which logs every BSD call
 * of one process and nothing else -- a few hundred lines rather than a flood). Its whole life, by
 * census over four of its starts: open x241, write x220, close x78, mprotect x57, stat64 x54,
 * getattrlist x45, lseek x39, pread x39, SYSCTL x33, mmap x31, fcntl x24, munmap x21, kevent_qos
 * x16, sigaction x15, thread_selfid x13, proc_info x12, fsgetpath x12, __MAC_SYSCALL x12, openat
 * x12, geteuid x12. The opens are the feature flags and its own bundle, and the writes at the end
 * are OUR OWN lines, not its: it prints nothing of its own before leaving.
 * Three things follow. It touches no IOKit node, no socket and no file of its own, so those theories
 * are closed by trace and not by inference. It calls SYSCTL by number, never sysctlbyname -- which
 * is why the hook on the name caught nothing all along, the wrong-name shape once more; the numeric
 * one is hooked now. And __mac_syscall x12 is the channel to AMFI and the sandbox, so a question
 * asked there is among the few things left that it could be deciding on.
 * Mach traps are not BSD calls and so are invisible to this trace: whatever it asks over Mach --
 * including a bootstrap check-in -- would not appear here.
 *
 * AND A LIMIT WORTH KNOWING BEFORE ANYONE TRIES AGAIN: __sysctl and __mac_syscall were hooked here
 * too, and neither fired, while the kernel's own trace counted 33 and 12 of them in the same life.
 * open() and access() fire in the same build, 1300 lines of them, so the library is plainly there.
 * The reason is the mechanism, not the names this time: dyld interposing replaces a symbol where one
 * image calls ANOTHER image's stub, and these calls are made inside libsystem itself. USER-SPACE
 * INTERPOSING CANNOT SEE A LIBSYSTEM-INTERNAL SYSCALL. For arguments to those, the instrument has to
 * be the kernel: systrace already prints the call and the return, and printing the sysctl MIB and
 * the __mac_syscall policy and request beside them is a small addition in the same place
 * (xnu/hakios.patch, systrace_report). That is the next instrument, and it wants a kernel build.
 * It mattered because this kernel's AMFI stand-in answers exactly two requests, 0x5a and 0x60, and
 * returns ENOPOLICY to every other (bsd/kern/kern_minimac.c), and a daemon refused there would be
 * refused invisibly. MEASURED, AMFI IS CLEARED, and by two roads at once.
 * The kernel's own trace, once it was taught to print the policy and the return:
 *   policy "AMFI" request 90 = 0          (0x5a, the dyld policy check, answered)
 *   policy "Sandbox" request 2 = 0, request 4 = 0
 * and not one other request, not one ENOPOLICY. (That 0x5a is also the known call to check the
 * instrument against: it is dyld's, it happens at every process start, and seeing it with its
 * return proves the trace prints both halves.)
 * And a static read of the binary agrees from the other side: fairplayd.H2 imports neither
 * __mac_syscall nor sysctl, and has no svc instruction anywhere in its text, so the twelve AMFI and
 * thirty-three sysctl calls in its trace belong to dyld, libSystem and CoreFoundation -- not to it.
 * It imports no exit either, so its departure is a return from main, which is a decision and not a
 * refusal: a MAC denial forced by the kernel kills a process, it does not give a clean exit(0).
 *
 * THE EARLY CALLS (vayu_fairplay_trace=1, default 0). What the list above leaves is a shape, not a line: it
 * decides something before it asks anything, and then returns from main. The instrument for that is the one
 * thing dyld interposing can still do here -- stand between it and every call it makes ACROSS an image
 * boundary, before its main has done anything of its own -- and then be able to say, in order, which of them
 * was the last one before it left. So, with vayu_fairplay_trace=1:
 *   - getenv, dlsym, _NSGetExecutablePath and the three bootstrap_look_up's are watched beside what was
 *     already watched (open, access, stat, mkdir, sysctl, sysctlbyname, __sysctl, __mac_syscall, dlopen,
 *     MGCopyAnswer, SecTaskCopyValueForEntitlement, xpc_connection_create_mach_service, the four IOKit
 *     calls, exit, _exit, abort);
 *   - every watched call is recorded with its time since this library was loaded and with whether it came
 *     from the daemon's own code or from a framework (the return address against the main image's __TEXT,
 *     which is the only way to tell "dyld and CoreFoundation, before main" from "fairplayd asked");
 *   - at the end -- the exit handler that fires for a `return` from main, or exit/_exit/abort -- the last
 *     calls are printed in order, so the line before it left is named instead of guessed at.
 * The environment can carry the same switches as the boot-args (a job plist's EnvironmentVariables), because
 * a daemon of mobile's cannot always read kern.bootargs.
 *
 * THE NOTHING-IS-MISSING CASE, MEASURED WITH vayu_fairplay_env=1 (default 0). If it leaves because a platform
 * property it wants is missing from this image, the way to find out is to be the one that answers it. With
 * vayu_fairplay_env=1 this library asks MobileGestalt, at load, for the keys a FairPlay daemon is built
 * around and prints which of them this image answers at all; then, if the daemon asks for one it cannot
 * answer, it answers the ones this image's own files can -- ProductVersion, BuildVersion and ProductName
 * from /System/Library/CoreServices/SystemVersion.plist, DeviceName from gethostname -- and says plainly
 * which ones it will not invent (the identifiers: a serial number or a unique device id made up here would be
 * worse than none, and would be a secret in a log).
 *
 * WHAT IS DELIBERATELY NOT DONE: the container manager's calls are not interposed. `container_create` and its
 * family have no prototype in any header of this project or in the SDK this builds against (the one container
 * call with a written-down signature is container_create_or_lookup_app_group_path_by_app_group_identifier,
 * devices/poco-x3-pro/userland/src/fp_enable.m:1549-1564, and it belongs to fileproviderd, not to fairplayd),
 * and an __interpose table entry with the wrong prototype is worse than no instrument: it would corrupt the
 * very call it is meant to record. What is done instead is a read of the daemon's own binary for the names
 * (a streaming scan for "container_"), which answers whether it can be asking at all, and the dlsym hook,
 * which sees every name it resolves dynamically.
 *
 * The next instrument should therefore be on the other side of the wall: this kernel is ours, so
 * logging the system calls of the process named fairplayd.H2 sees through the inlining that defeats
 * interposing. The other way in is to read the binary, and this project has a worked path for
 * exactly that (it is what the camera work used on CMCapture): Ghidra in ~/.local/share/ghidra,
 * imported with -noanalysis because a full analysis runs for hours, a project under
 * ~/ghidra-projects whose path has no dot in it, and ~/.local/share/ghidra/tools/dec.sh to
 * decompile by symbol with the cache's island and stub names filled in; got.py, cfstr.py and
 * callers.py beside it; "ipsw dyld" only for dump, a2s and a2f, since disass runs out of memory.
 * The window is small: offsets 0xd9a40 to 0x8565ac of /usr/sbin/fairplayd.H2, and what to look for
 * is an early return from main and the strings of whatever it compared against just before -- a
 * comparison, not a failed call, since every sampled program counter is in code Apple shipped
 * precisely so that it could not be watched from outside.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <dispatch/dispatch.h>

/* (the SDK here has no xpc/xpc.h; only this one call is wanted, and only its name is read) */
typedef void *xpc_connection_t;
extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags);
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>
#include "vayu_store_f38_logic.h" /* n03_f38_fp_hdr */

extern const void *_dyld_get_shared_cache_range(size_t *length);

/* MobileGestalt and the entitlement reader, declared here because the SDK keeps no headers for them */
extern CFTypeRef MGCopyAnswer(CFStringRef key);
extern CFTypeRef SecTaskCopyValueForEntitlement(void *task, CFStringRef entitlement, CFErrorRef *error);

#define CACHE_BASE 0x180000000UL

static uintptr_t slide;
static uintptr_t own_slide;
static bool ours;
static const char *proc_tag = "fairplayd";
static bool tracing;
static bool platform;
static __thread bool in_ours;           /* (our own internal calls must not be watched by our hooks) */

static void
say(const char *format, ...)
{
	static int console_fd = -1;
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (write(2, line, (size_t)n) < 0 && errno == EBADF) {
		if (console_fd < 0) {
			bool prev = in_ours;

			in_ours = true;
			console_fd = open("/dev/console", O_WRONLY);
			in_ours = prev;
		}
		if (console_fd >= 0) {
			(void)write(console_fd, line, (size_t)n);
		}
	}
}

/* ---- the switches, and what may ask about them -------------------------------------------------- */

/*
 * Two switches, both off by default: vayu_fairplay_trace=1 (record and report the early calls) and
 * vayu_fairplay_env=1 (answer the platform properties this image cannot). They are read from the process's
 * environment first and from kern.bootargs after it: a daemon that runs as mobile may be refused the boot
 * arguments, and the job plist's EnvironmentVariables is then the only way to set them.
 */

static uint64_t
now_us(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* "name=1" in the boot-args, as a whole word: vayu_fairplay_trace=10 is not one. */
static bool
boot_arg_is_one(const char *arguments, const char *name)
{
	size_t length = strlen(name);
	const char *found = arguments;

	while ((found = strstr(found, name)) != NULL) {
		if ((found == arguments || found[-1] == ' ' || found[-1] == '\t') && found[length] == '=' &&
		    found[length + 1] == '1' && (found[length + 2] == ' ' || found[length + 2] == '\t' ||
		    found[length + 2] == 0)) {
			return true;
		}
		found += length;
	}
	return false;
}

static bool
switch_is_on(const char *name, const char *arguments)
{
	const char *value;

	in_ours = true;
	value = getenv(name);
	in_ours = false;
	if (value != NULL && strcmp(value, "1") == 0) {
		return true;
	}
	if (arguments[0] != 0) {
		return boot_arg_is_one(arguments, name);
	}
	return false;
}

/* ---- the early calls, in order ----------------------------------------------------------------- */

/*
 * The ring and why it is not a print per call: the log of a run already carries a line for each watched call
 * from the hooks below, and the question this answers is a different one -- WHICH call came last, and whether
 * it came from the daemon's own code or from dyld and CoreFoundation before its main did anything. 64 entries
 * are more than a fifth of a second of a daemon's life has ever produced, and a ring keeps the library from
 * growing with a run's length.
 */
#define EVENTS 64
#define EVENT_WHAT 32
#define EVENT_DETAIL 96

struct watched_event {
	uint64_t at_us;                 /* since this library was loaded */
	bool early;                     /* no call from the daemon's own code had been seen yet */
	char what[EVENT_WHAT];
	char detail[EVENT_DETAIL];
};

static struct watched_event events[EVENTS];
static volatile unsigned events_next;
static uintptr_t main_text_low, main_text_high;   /* the main image's __TEXT, unslid */
static uintptr_t main_slide;
static uint64_t loaded_us;

/*
 * Is the caller of a hook inside the daemon's own code? The chain is fixed on purpose -- both this function and
 * note() are noinline, so it is always: frame 0 this function, frame 1 note(), frame 2 the hook -- and the
 * return address wanted is the hook's own, the one that belongs to the daemon or to the framework that called
 * it. A frame walker that guessed its own depth would be wrong the moment the compiler inlined one of the two.
 */
static bool __attribute__((noinline))
called_from_main(void)
{
	uintptr_t here = (uintptr_t)__builtin_frame_address(0);          /* this function */
	uintptr_t note_frame, hook_frame, ret;

	if (here == 0 || (here & 7) != 0 || main_text_low == 0) {
		return false;
	}
	note_frame = ((uintptr_t *)here)[0];                            /* note() */
	if (note_frame == 0 || (note_frame & 7) != 0) {
		return false;
	}
	hook_frame = ((uintptr_t *)note_frame)[0];                      /* the hook */
	if (hook_frame == 0 || (hook_frame & 7) != 0) {
		return false;
	}
	ret = ((uintptr_t *)hook_frame)[1];
	return ret >= main_text_low + main_slide && ret < main_text_high + main_slide;
}

/*
 * One watched call: kept, not printed (the hooks print their own results). `detail' is what the call was
 * about -- a name, a path, a selector -- and is copied here because the caller's buffer is gone by the time
 * the ring is read.
 */
static void __attribute__((noinline))
note(const char *what, const char *detail)
{
	struct watched_event *event;
	unsigned idx;
	uint64_t now;

	if (!ours || !tracing || in_ours) {
		return;
	}
	idx = __sync_fetch_and_add(&events_next, 1);
	event = &events[idx % EVENTS];
	now = now_us();
	snprintf(event->what, sizeof(event->what), "%s", what);
	snprintf(event->detail, sizeof(event->detail), "%s", detail != NULL ? detail : "");
	event->at_us = now >= loaded_us ? now - loaded_us : 0;
	event->early = !called_from_main();
}

/* The ring, oldest first, and the last line named on its own: the point of the whole ring. */
static void
dump_events(const char *why)
{
	unsigned total = events_next;
	unsigned first = total > EVENTS ? total - EVENTS : 0;
	unsigned shown = total - first;

	if (!ours || !tracing) {
		return;
	}
	say("hakios: %s: %s: %u watched call(s), the last %u in order (+ms since this library loaded, "
	    "early = no call of its own code seen yet)\n", proc_tag, why, total, shown);
	for (unsigned i = first; i < total; i++) {
		const struct watched_event *event = &events[i % EVENTS];

		say("hakios: %s:   +%llu.%03llu ms%s %s%s%s\n", proc_tag, (unsigned long long)(event->at_us / 1000),
		    (unsigned long long)(event->at_us % 1000), event->early ? " early" : "", event->what,
		    event->detail[0] != 0 ? " " : "", event->detail);
	}
	if (shown != 0) {
		const struct watched_event *last = &events[(total - 1) % EVENTS];

		say("hakios: %s: the last thing it asked before it left was %s%s%s, at +%llu.%03llu ms%s\n",
		    proc_tag, last->what, last->detail[0] != 0 ? " " : "", last->detail,
		    (unsigned long long)(last->at_us / 1000), (unsigned long long)(last->at_us % 1000),
		    last->early ? " (before any call of its own code)" : "");
	} else {
		say("hakios: %s: it made no watched call at all: every program counter of its life is in its "
		    "own text\n", proc_tag);
	}
}

/* The main image's __TEXT, from image 0's own load commands: the range that says "its own code". */
static void
find_main_text(void)
{
	const struct mach_header_64 *header = (const struct mach_header_64 *)_dyld_get_image_header(0);
	const struct load_command *command;
	uintptr_t at;

	main_slide = (uintptr_t)_dyld_get_image_vmaddr_slide(0);
	if (header == NULL || header->magic != MH_MAGIC_64) {
		return;
	}
	command = (const struct load_command *)((const char *)header + sizeof(*header));
	at = (uintptr_t)command;
	for (uint32_t i = 0; i < header->ncmds; i++) {
		const struct load_command *one = (const struct load_command *)at;

		if (one->cmdsize < sizeof(*one)) {
			return;
		}
		if (one->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *segment = (const struct segment_command_64 *)one;

			if (strncmp(segment->segname, "__TEXT", sizeof(segment->segname)) == 0) {
				main_text_low = (uintptr_t)segment->vmaddr;
				main_text_high = main_text_low + segment->vmsize;
				return;
			}
		}
		at += one->cmdsize;
	}
}

/* ---- vayu_fairplay_env=1: the platform properties this image can answer ------------------------- */

/*
 * What a FairPlay daemon is built around, and where this image can answer it from when MobileGestalt cannot:
 * the system's own version file for the three version keys, the kernel's host name for the device's. The
 * identifiers (serial number, unique device id, the provisioning values) are NOT in this table on purpose --
 * an identifier invented here is worse than a missing one, and it would put a secret in a log.
 */
static const struct {
	const char *key;
	const char *source;
} platform_keys[] = {
	{ "ProductVersion", "/System/Library/CoreServices/SystemVersion.plist" },
	{ "BuildVersion", "/System/Library/CoreServices/SystemVersion.plist" },
	{ "ProductName", "/System/Library/CoreServices/SystemVersion.plist" },
	{ "DeviceName", "gethostname()" },
};

#define PLATFORM_KEYS (sizeof(platform_keys) / sizeof(platform_keys[0]))

/* One value of the system's SystemVersion.plist; the caller owns the string returned. */
static CFStringRef
system_version_value(const char *key)
{
	CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL,
	    (const UInt8 *)"/System/Library/CoreServices/SystemVersion.plist",
	    (CFIndex)strlen("/System/Library/CoreServices/SystemVersion.plist"), false);
	CFReadStreamRef stream;
	CFPropertyListRef plist = NULL;
	CFStringRef wanted, answer = NULL;

	if (url == NULL) {
		return NULL;
	}
	stream = CFReadStreamCreateWithFile(NULL, url);
	CFRelease(url);
	if (stream == NULL) {
		return NULL;
	}
	if (CFReadStreamOpen(stream)) {
		plist = CFPropertyListCreateWithStream(NULL, stream, 0, kCFPropertyListImmutable, NULL, NULL);
		CFReadStreamClose(stream);
	}
	CFRelease(stream);
	if (plist == NULL) {
		return NULL;
	}
	if (CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
		wanted = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
		if (wanted != NULL) {
			CFTypeRef value = CFDictionaryGetValue((CFDictionaryRef)plist, wanted);

			if (value != NULL && CFGetTypeID(value) == CFStringGetTypeID()) {
				answer = CFStringCreateCopy(NULL, (CFStringRef)value);
			}
			CFRelease(wanted);
		}
	}
	CFRelease(plist);
	return answer;
}

/* The answer this image can give for `key', or NULL when it has none (and never one it would invent). */
static CFTypeRef
platform_answer(CFStringRef key)
{
	char name[64];

	if (!platform || key == NULL || !CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8)) {
		return NULL;
	}
	for (unsigned i = 0; i < PLATFORM_KEYS; i++) {
		if (strcmp(name, platform_keys[i].key) != 0) {
			continue;
		}
		if (strcmp(platform_keys[i].source, "gethostname()") == 0) {
			char host[128] = "";

			if (gethostname(host, sizeof(host)) != 0 || host[0] == 0) {
				return NULL;
			}
			return CFStringCreateWithCString(NULL, host, kCFStringEncodingUTF8);
		}
		return (CFTypeRef)system_version_value(name);
	}
	return NULL;
}

/* At load, with vayu_fairplay_env=1: which of the table this image answers already, and which it can fill. */
static void
platform_census(void)
{
	unsigned missing = 0;

	if (!ours || !platform) {
		return;
	}
	say("hakios: %s: vayu_fairplay_env=1: the platform properties, asked of MobileGestalt now\n", proc_tag);
	in_ours = true;
	for (unsigned i = 0; i < PLATFORM_KEYS; i++) {
		CFStringRef key = CFStringCreateWithCString(NULL, platform_keys[i].key, kCFStringEncodingUTF8);
		CFTypeRef held = key != NULL ? MGCopyAnswer(key) : NULL;
		CFTypeRef ours_answer = held == NULL ? platform_answer(key) : NULL;
		char text[96] = "";

		if (held != NULL && CFGetTypeID(held) == CFStringGetTypeID()) {
			CFStringGetCString((CFStringRef)held, text, sizeof(text), kCFStringEncodingUTF8);
		} else if (held != NULL) {
			strlcpy(text, "(not a string)", sizeof(text));
		}
		say("hakios: %s:   %s: %s%s%s\n", proc_tag, platform_keys[i].key,
		    held != NULL ? "answered by MobileGestalt: " : "NOT answered; this library would answer ",
		    held != NULL ? text : platform_keys[i].source,
		    held == NULL && ours_answer == NULL ? " -- and cannot" : "");
		if (held == NULL) {
			missing++;
		}
		if (ours_answer != NULL) {
			CFRelease(ours_answer);
		}
		if (held != NULL) {
			CFRelease(held);
		}
		if (key != NULL) {
			CFRelease(key);
		}
	}
	in_ours = false;
	say("hakios: %s: vayu_fairplay_env=1: %u of %u missing from MobileGestalt%s\n", proc_tag, missing,
	    (unsigned)PLATFORM_KEYS,
	    missing == 0 ? " -- nothing to fill, so a daemon that leaves is not leaving for a version or a name" : "");
}

/* up the frame pointers, unslid (own image marked), for "ipsw dyld a2s" */
static void
frames_from(uintptr_t fp, char *text, size_t size)
{
	size_t used = 0;

	text[0] = 0;
	for (unsigned i = 0; i < 10 && fp != 0 && (fp & 7) == 0 && used + 28 < size; i++) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		if (main_text_low != 0 && ret >= main_text_low + main_slide && ret < main_text_high + main_slide) {
			used += (size_t)snprintf(text + used, size - used, " own:%#lx", ret - own_slide);
		} else {
			used += (size_t)snprintf(text + used, size - used, " %#lx", ret - slide);
		}
		fp = (next > fp && (next - fp) < (1u << 20)) ? next : 0;
	}
}

static void
say_the_fault(int signal_number, siginfo_t *info, void *context_in)
{
	ucontext_t *context = context_in;
	uintptr_t pc = 0, lr = 0, fp = 0;
	char frames[10 * 28 + 1] = "";

	if (context != NULL && context->uc_mcontext != NULL) {
		pc = (uintptr_t)context->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)context->uc_mcontext->__ss.__lr;
		fp = (uintptr_t)context->uc_mcontext->__ss.__fp;
	}
	frames_from(fp, frames, sizeof(frames));
	say("hakios: %s: SIGNAL %d (code %d) at %p, pc %#lx (cache %#lx, own %#lx), lr %#lx (cache %#lx, own %#lx), "
	    "called from%s (unslid)\n", proc_tag, signal_number, info != NULL ? info->si_code : 0,
	    info != NULL ? info->si_addr : NULL, pc, pc - slide, pc - own_slide, lr, lr - slide, lr - own_slide,
	    frames);
	dump_events("SIGNAL");
	signal(signal_number, SIG_DFL);
	raise(signal_number);
}

/* ---- the four questions, and the leaving ------------------------------------------------------- */

static CFMutableDictionaryRef
watched_IOServiceMatching(const char *name)
{
	CFMutableDictionaryRef matching;

	note("IOServiceMatching", name);
	matching = IOServiceMatching(name);

	if (ours && !in_ours) {
		say("hakios: %s: IOServiceMatching(\"%s\") -> %s\n", proc_tag, name != NULL ? name : "(null)",
		    matching != NULL ? "a dictionary" : "nothing");
	}
	return matching;
}

static kern_return_t
watched_IOServiceGetMatchingServices(mach_port_t port, CFDictionaryRef matching, io_iterator_t *existing)
{
	kern_return_t result;

	note("IOServiceGetMatchingServices", NULL);
	result = IOServiceGetMatchingServices(port, matching, existing);

	if (ours && !in_ours) {
		io_object_t one = existing != NULL ? IOIteratorNext(*existing) : 0;

		say("hakios: %s: IOServiceGetMatchingServices -> %#x, %s\n", proc_tag, result,
		    one != 0 ? "something matched" : "NOTHING MATCHED");
		if (one != 0) {
			IOObjectRelease(one);
			IOIteratorReset(*existing);
		}
	}
	return result;
}

static io_service_t
watched_IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching)
{
	io_service_t service;

	note("IOServiceGetMatchingService", NULL);
	service = IOServiceGetMatchingService(port, matching);

	if (ours && !in_ours) {
		say("hakios: %s: IOServiceGetMatchingService -> %s\n", proc_tag,
		    service != 0 ? "a service" : "NOTHING");
	}
	return service;
}

static kern_return_t
watched_IOServiceOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *connect)
{
	kern_return_t result;

	if (ours && tracing && !in_ours) {
		char detail[32];

		snprintf(detail, sizeof(detail), "type %u", type);
		note("IOServiceOpen", detail);
	}
	result = IOServiceOpen(service, task, type, connect);

	if (ours && !in_ours) {
		say("hakios: %s: IOServiceOpen(type %u) -> %#x\n", proc_tag, type, result);
	}
	return result;
}

static kern_return_t
watched_IOConnectCallMethod(mach_port_t connection, uint32_t selector, const uint64_t *input, uint32_t input_count,
    const void *input_struct, size_t input_struct_count, uint64_t *output, uint32_t *output_count,
    void *output_struct, size_t *output_struct_count)
{
	kern_return_t result;

	if (ours && tracing && !in_ours) {
		char detail[32];

		snprintf(detail, sizeof(detail), "sel %u", selector);
		note("IOConnectCallMethod", detail);
	}
	result = IOConnectCallMethod(connection, selector, input, input_count, input_struct,
	    input_struct_count, output, output_count, output_struct, output_struct_count);

	if (ours && !in_ours) {
		say("hakios: %s: IOConnectCallMethod selector %u -> %#x\n", proc_tag, selector, result);
	}
	return result;
}

/*
 * It leaves without ever asking IOKit for anything -- the first run of this library caught not one
 * IOServiceMatching -- so the net is wider: the files it opens, the sysctls and the libraries it
 * asks for, and every way out of a process. Whatever it looked at last is where it made up its mind.
 */
static int
watched_open(const char *path, int flags, ...)
{
	mode_t mode = 0;

	if ((flags & O_CREAT) != 0) {
		va_list ap;

		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	int fd;

	note("open", path);
	fd = open(path, flags, mode);

	/*
	 * The RESULT, not only the call: "it read the feature flags" and "it tried to and got ENOENT"
	 * are the same line without it, and completely different findings. Every watcher here says what
	 * came back.
	 */
	if (ours && !in_ours) {
		say("hakios: %s: open(\"%s\") -> %d%s\n", proc_tag, path != NULL ? path : "(null)", fd,
		    fd < 0 ? (errno == ENOENT ? " (no such file)" : " (refused)") : "");
	}
	return fd;
}

/*
 * The numeric form, which is the one it actually uses: a trace of its system calls
 * (systrace=2 systrace_name=fairplayd.H2) counts 33 sysctl and not one sysctlbyname, so the hook on
 * the name took nothing all along -- the wrong name, again. The MIB is printed as numbers: the
 * first two say which subsystem, and that is enough to name what it asked about.
 */
static int
watched_sysctl(int *mib, unsigned count, void *out, size_t *out_size, void *in, size_t in_size)
{
	int result;

	if (ours && tracing && !in_ours && mib != NULL && count >= 1) {
		char detail[48];

		snprintf(detail, sizeof(detail), "[%d %d %d %d]", mib[0], count > 1 ? mib[1] : -1,
		    count > 2 ? mib[2] : -1, count > 3 ? mib[3] : -1);
		note("sysctl", detail);
	} else {
		note("sysctl", NULL);
	}
	result = sysctl(mib, count, out, out_size, in, in_size);

	if (ours && !in_ours && mib != NULL && count >= 1) {
		say("hakios: %s: sysctl [%d %d %d %d] (%u deep) -> %d\n", proc_tag, mib[0],
		    count > 1 ? mib[1] : -1, count > 2 ? mib[2] : -1, count > 3 ? mib[3] : -1, count, result);
	}
	return result;
}

/*
 * ... and the private name underneath it. The hook on sysctl() did not fire once while the trace
 * counted thirty-three of them, because inside libsystem the call is __sysctl: a stub is interposed
 * only where another image calls through it. That is the wrong-name shape for the fourth time on
 * this branch, and the answer each time is the same -- hook every name the thing is known by, and
 * let the one that never fires say so.
 */
extern int __sysctl(int *mib, unsigned count, void *out, size_t *out_size, void *in, size_t in_size);

static int
watched___sysctl(int *mib, unsigned count, void *out, size_t *out_size, void *in, size_t in_size)
{
	int result;

	if (ours && tracing && !in_ours && mib != NULL && count >= 1) {
		char detail[48];

		snprintf(detail, sizeof(detail), "[%d %d %d %d]", mib[0], count > 1 ? mib[1] : -1,
		    count > 2 ? mib[2] : -1, count > 3 ? mib[3] : -1);
		note("__sysctl", detail);
	} else {
		note("__sysctl", NULL);
	}
	result = __sysctl(mib, count, out, out_size, in, in_size);

	if (ours && !in_ours && mib != NULL && count >= 1) {
		say("hakios: %s: sysctl [%d %d %d %d] (%u deep) -> %d\n", proc_tag, mib[0],
		    count > 1 ? mib[1] : -1, count > 2 ? mib[2] : -1, count > 3 ? mib[3] : -1, count, result);
	}
	return result;
}

/* the channel to AMFI and the sandbox: twelve calls a life, and one of the few things left */
extern int __mac_syscall(const char *policy, int call, void *arg);

static int
watched___mac_syscall(const char *policy, int call, void *arg)
{
	int result;

	note("__mac_syscall", policy);
	result = __mac_syscall(policy, call, arg);

	if (ours && !in_ours) {
		say("hakios: %s: __mac_syscall(\"%s\", %d) -> %d\n", proc_tag, policy != NULL ? policy : "(null)",
		    call, result);
	}
	return result;
}

static int
watched_sysctlbyname(const char *name, void *out, size_t *out_size, void *in, size_t in_size)
{
	int result;

	note("sysctlbyname", name);
	result = sysctlbyname(name, out, out_size, in, in_size);
	if (ours && !in_ours) {
		say("hakios: %s: sysctlbyname(\"%s\") -> %d\n", proc_tag, name != NULL ? name : "(null)", result);
	}
	return result;
}

static void *
watched_dlopen(const char *path, int mode)
{
	void *library;

	note("dlopen", path);
	library = dlopen(path, mode);

	if (ours && !in_ours) {
		say("hakios: %s: dlopen(\"%s\") -> %s\n", proc_tag, path != NULL ? path : "(null)",
		    library != NULL ? "loaded" : dlerror());
	}
	return library;
}

/*
 * It reads the feature flags of containermanagerd and its own Info.plist and then leaves, so the
 * next question is who it asks over XPC and what it looks for on disk: its container, most likely
 * (its entitlements name com.apple.security.system-container and
 * com.apple.private.security.storage.fpsd), and a lookup that fails there would explain a daemon
 * that declines to work without complaining.
 */
static xpc_connection_t
watched_xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags)
{
	xpc_connection_t connection;

	note("xpc_connection_create_mach_service", name);
	connection = xpc_connection_create_mach_service(name, queue, flags);

	if (ours && !in_ours) {
		say("hakios: %s: xpc_connection_create_mach_service(\"%s\") -> %s\n", proc_tag,
		    name != NULL ? name : "(null)", connection != NULL ? "a connection" : "nothing");
	}
	return connection;
}

static int
watched_stat(const char *path, struct stat *out)
{
	int result;

	note("stat", path);
	result = stat(path, out);

	if (ours && !in_ours) {
		say("hakios: %s: stat(\"%s\") -> %d\n", proc_tag, path != NULL ? path : "(null)", result);
	}
	return result;
}

static int
watched_access(const char *path, int mode)
{
	int result;

	note("access", path);
	result = access(path, mode);

	if (ours && !in_ours) {
		say("hakios: %s: access(\"%s\") -> %d\n", proc_tag, path != NULL ? path : "(null)", result);
	}
	return result;
}

static int
watched_mkdir(const char *path, mode_t mode)
{
	int result;

	note("mkdir", path);
	result = mkdir(path, mode);

	if (ours && !in_ours) {
		say("hakios: %s: mkdir(\"%s\") -> %d\n", proc_tag, path != NULL ? path : "(null)", result);
	}
	return result;
}

/* ---- the calls a process makes before its main has done anything --------------------------------- */

/*
 * getenv: what a job's environment gave it. The name, and whether anything came back -- never the value,
 * which on this image can be a path or a token; the two switches this library itself reads are printed by the
 * switch reader instead (and are the only getenv calls skipped here).
 */
static char *
watched_getenv(const char *name)
{
	char *value;

	note("getenv", name);
	value = getenv(name);
	if (ours && !in_ours) {
		say("hakios: %s: getenv(\"%s\") -> %s\n", proc_tag, name != NULL ? name : "(null)",
		    value != NULL ? "set" : "not set");
	}
	return value;
}

/*
 * dlsym: every name it resolves by hand instead of binding at load. It is watched because it is how a call
 * into the container manager would appear without a prototype to interpose (the header says why the family
 * itself is not in the table).
 */
static void *
watched_dlsym(void *handle, const char *name)
{
	void *symbol;

	note("dlsym", name);
	symbol = dlsym(handle, name);
	if (ours && !in_ours) {
		say("hakios: %s: dlsym(%s\"%s\") -> %s\n", proc_tag,
		    handle == RTLD_DEFAULT ? "RTLD_DEFAULT, " : handle == RTLD_NEXT ? "RTLD_NEXT, " : "",
		    name != NULL ? name : "(null)", symbol != NULL ? "found" : dlerror());
	}
	return symbol;
}

/* The path it believes it is: where a daemon looks for its own bundle and its resources. */
static int
watched__NSGetExecutablePath(char *buffer, uint32_t *size)
{
	int result;

	note("_NSGetExecutablePath", NULL);
	result = _NSGetExecutablePath(buffer, size);
	if (ours && !in_ours) {
		say("hakios: %s: _NSGetExecutablePath -> %d%s%s\n", proc_tag, result,
		    result == 0 && buffer != NULL ? ": " : "", result == 0 && buffer != NULL ? buffer : "");
	}
	return result;
}

/*
 * The Mach side, which the kernel's system-call trace cannot see at all: bootstrap_look_up is how a process
 * asks launchd for a service by name, and a lookup that answers nothing here is a daemon that cannot reach
 * the one it wanted. All three forms are watched because the caller picks one: CoreFoundation and libxpc bind
 * _up2, and XPC's per-instance lookups bind _up3 (the same three userland/src/metal_layer_lookup.c spans).
 */
extern kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char *name, mach_port_t *service);
extern kern_return_t bootstrap_look_up2(mach_port_t bootstrap, const char *name, mach_port_t *service, pid_t target,
    uint64_t flags);
extern kern_return_t bootstrap_look_up3(mach_port_t bootstrap, const char *name, mach_port_t *service, pid_t target,
    const unsigned char *instance, uint64_t flags);

static kern_return_t
watched_bootstrap_look_up(mach_port_t bootstrap, const char *name, mach_port_t *service)
{
	kern_return_t result;

	note("bootstrap_look_up", name);
	result = bootstrap_look_up(bootstrap, name, service);
	if (ours && !in_ours) {
		say("hakios: %s: bootstrap_look_up(\"%s\") -> %#x%s\n", proc_tag, name != NULL ? name : "(null)",
		    result, result == 0 ? " (a port)" : " (no such service)");
	}
	return result;
}

static kern_return_t
watched_bootstrap_look_up2(mach_port_t bootstrap, const char *name, mach_port_t *service, pid_t target,
    uint64_t flags)
{
	kern_return_t result;

	note("bootstrap_look_up2", name);
	result = bootstrap_look_up2(bootstrap, name, service, target, flags);
	if (ours && !in_ours) {
		say("hakios: %s: bootstrap_look_up2(\"%s\", pid %d, flags %#llx) -> %#x%s\n", proc_tag,
		    name != NULL ? name : "(null)", (int)target, (unsigned long long)flags, result,
		    result == 0 ? " (a port)" : " (no such service)");
	}
	return result;
}

static kern_return_t
watched_bootstrap_look_up3(mach_port_t bootstrap, const char *name, mach_port_t *service, pid_t target,
    const unsigned char *instance, uint64_t flags)
{
	kern_return_t result;

	note("bootstrap_look_up3", name);
	result = bootstrap_look_up3(bootstrap, name, service, target, instance, flags);
	if (ours && !in_ours) {
		say("hakios: %s: bootstrap_look_up3(\"%s\", pid %d, flags %#llx) -> %#x%s\n", proc_tag,
		    name != NULL ? name : "(null)", (int)target, (unsigned long long)flags, result,
		    result == 0 ? " (a port)" : " (no such service)");
	}
	return result;
}

/*
 * The names a daemon can only ask for if it carries them, read out of its own binary: the container
 * manager's family has no prototype to interpose (see the header), so what is asked instead is whether the
 * names are in the file at all. A streaming scan, and a bounded one -- 4 MB of an image whose interesting
 * half is 7.9 MB (0xd9a40 to 0x8565ac) is enough to say Yes, and a scan that ran long would be a difference
 * this library made to what it is watching.
 */
#define SCAN_BUDGET (4u << 20)

static const char *
find_bytes(const char *hay, size_t hay_len, const char *needle, size_t needle_len)
{
	const char *p = hay;
	const char *end;

	if (needle_len == 0 || hay_len < needle_len) {
		return NULL;
	}
	end = hay + (hay_len - needle_len + 1);
	while (p < end) {
		p = memchr(p, (unsigned char)needle[0], (size_t)(end - p));
		if (p == NULL) {
			return NULL;
		}
		if (memcmp(p, needle, needle_len) == 0) {
			return p;
		}
		p++;
	}
	return NULL;
}

static void
scan_own_names(void)
{
	static const char *const names[] = {
		"container_create", "libsystem_containermanager", "MGCopyAnswer", "bootstrap_look_up",
	};
	unsigned counts[sizeof(names) / sizeof(names[0])] = { 0 };
	char path[1024];
	uint32_t path_size = sizeof(path);
	char *chunk;
	unsigned scanned = 0;
	const size_t overlap = 32;
	size_t carry = 0;
	int fd;

	if (!ours || !tracing) {
		return;
	}
	in_ours = true;
	if (_NSGetExecutablePath(path, &path_size) != 0) {
		in_ours = false;
		say("hakios: %s: the binary cannot be named: the name scan is not done\n", proc_tag);
		return;
	}
	fd = open(path, O_RDONLY);
	in_ours = false;
	if (fd < 0) {
		say("hakios: %s: %s cannot be read: the name scan is not done\n", proc_tag, path);
		return;
	}
	chunk = malloc(64 * 1024 + overlap);
	if (chunk == NULL) {
		close(fd);
		return;
	}
	memset(chunk, 0, overlap);
	for (;;) {
		ssize_t got = read(fd, chunk + carry, 64 * 1024);

		if (got <= 0) {
			break;
		}
		size_t total = carry + (size_t)got;

		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			size_t nlen = strlen(names[i]);
			size_t start = (carry > 0 && carry >= nlen - 1) ? carry - (nlen - 1) : 0;
			const char *at = chunk + start;
			const char *limit = chunk + total;

			while (at < limit && (at = find_bytes(at, (size_t)(limit - at), names[i], nlen)) != NULL) {
				counts[i]++;
				at++;
			}
		}
		scanned += (unsigned)got;
		carry = total < overlap ? total : overlap;
		memmove(chunk, chunk + total - carry, carry);
		if (scanned >= SCAN_BUDGET) {
			break;
		}
	}
	free(chunk);
	close(fd);
	say("hakios: %s: %s, the first %u KB read for the names it can only ask for if it carries "
	    "them: container_create %u, libsystem_containermanager %u, MGCopyAnswer %u, bootstrap_look_up %u\n",
	    proc_tag, path, scanned / 1024, counts[0], counts[1], counts[2], counts[3]);
	if (counts[0] == 0 && counts[1] == 0) {
		say("hakios: %s: not one container name in that much of the binary: a container is not what "
		    "it is asking for on the way out\n", proc_tag);
	}
}

/*
 * WHAT IT ASKS ABOUT THE DEVICE, which is the question left after AMFI was cleared twice over --
 * by a static read of the binary (it imports neither __mac_syscall nor sysctl, and has no svc
 * instruction at all, so the twelve and the thirty-three in the kernel's trace are dyld's and
 * libSystem's, not its) and by the trace itself (policy "AMFI" request 90 = 0, policy "Sandbox"
 * requests 2 and 4 = 0, and no ENOPOLICY anywhere).
 * MGCopyAnswer and SecTaskCopyValueForEntitlement are called ACROSS AN IMAGE BOUNDARY, which is
 * exactly what dyld interposing can stand between -- unlike the libsystem-internal calls this
 * library could not see. The key is built at run time by the obfuscator, but at the call it is a
 * finished string.
 * ONLY THE KEY IS PRINTED, never the answer: MobileGestalt answers with serial numbers, the unique
 * device identifier and the like, and this log goes into a repository.
 *
 * AND THE ANSWER IS THAT IT ASKS NOTHING. Not one MGCopyAnswer and not one entitlement read in a
 * session, while the same library's open() and access() hooks print 1675 lines from the same
 * processes -- so the interposing works and the calls do not happen. It is not for want of the
 * machinery: its import table carries _MGCopyAnswer, _SecTaskCopyValueForEntitlement,
 * _IOServiceMatching, _IOServiceGetMatchingServices, _IOServiceOpen, _bootstrap_check_in,
 * _bootstrap_look_up, _notify_register_check and the rest. It imports all of it and calls none of
 * it.
 * So the decision is made BEFORE it asks the device anything at all, which rules out the reading
 * that was most tempting -- that it looked for H2 hardware, did not find it, and left. It never
 * looks. What it does do first, from the kernel's trace, is what CoreFoundation does for every
 * process: the feature flags, and its own bundle, where /usr/sbin/Info.plist does not exist.
 */
static CFTypeRef
watched_MGCopyAnswer(CFStringRef key)
{
	CFTypeRef answer;
	char text[96] = "";

	if (ours && !in_ours) {
		if (key == NULL || !CFStringGetCString(key, text, sizeof(text), kCFStringEncodingUTF8)) {
			strlcpy(text, "(unreadable)", sizeof(text));
		}
		note("MGCopyAnswer", text);
	}
	answer = MGCopyAnswer(key);
	if (ours && !in_ours) {
		say("hakios: %s: MGCopyAnswer(\"%s\") -> %s\n", proc_tag, text, answer != NULL ? "an answer" : "NOTHING");
		/*
		 * vayu_fairplay_env=1 answers only what this image's own files answer, and only when
		 * MobileGestalt had nothing: ProductVersion, BuildVersion, ProductName and DeviceName (see
		 * platform_answer()). An identifier is never made up here.
		 */
		if (answer == NULL && platform) {
			CFTypeRef filled;

			in_ours = true;
			filled = platform_answer(key);
			in_ours = false;
			if (filled != NULL) {
				say("hakios: %s:   %s: MobileGestalt had nothing; this library answers it from the "
				    "system's own files (vayu_fairplay_env=1)\n", proc_tag, text);
				return filled;
			}
		}
	}
	return answer;
}

static CFTypeRef
watched_SecTaskCopyValueForEntitlement(void *task, CFStringRef entitlement, CFErrorRef *error)
{
	CFTypeRef value;
	char text[96] = "";

	if (ours && !in_ours) {
		if (entitlement == NULL || !CFStringGetCString(entitlement, text, sizeof(text), kCFStringEncodingUTF8)) {
			strlcpy(text, "(unreadable)", sizeof(text));
		}
		note("SecTaskCopyValueForEntitlement", text);
	}
	value = SecTaskCopyValueForEntitlement(task, entitlement, error);

	if (ours && !in_ours) {
		say("hakios: %s: entitlement \"%s\" -> %s\n", proc_tag, text, value != NULL ? "held" : "NOT HELD");
	}
	return value;
}

static void
watched__exit(int status)
{
	char frames[10 * 28 + 1] = "";

	dump_events("LEAVING (_exit)");
	if (ours) {
		frames_from((uintptr_t)__builtin_frame_address(0), frames, sizeof(frames));
		say("hakios: %s: LEAVING, _exit(%d), called from%s (unslid)\n", proc_tag, status, frames);
	}
	_exit(status);
}

static void
watched_abort(void)
{
	char frames[10 * 28 + 1] = "";

	dump_events("LEAVING (abort)");
	if (ours) {
		frames_from((uintptr_t)__builtin_frame_address(0), frames, sizeof(frames));
		say("hakios: %s: LEAVING, abort(), called from%s (unslid)\n", proc_tag, frames);
	}
	abort();
}

/*
 * A sampler, because it does not call anything we can watch. It reads the feature flags, opens its
 * own bundle and leaves, without IOKit, without XPC, without a sysctl or a dlopen -- so whatever it
 * decides on, it decides with code we cannot interpose. The main thread's program counter, read a
 * few hundred times a second from a thread of ours (the same thread_get_state the store library uses
 * for its thread dump), says where it was instead. The daemon lives about a fifth of a second, so a
 * sample every half a millisecond covers the whole of it.
 * Addresses are printed three ways -- as they are, less the shared cache's slide (for
 * "ipsw dyld a2s"), and less this program's own slide (for its own 19 MB of obfuscated code).
 */
#define SAMPLES 2048
static uintptr_t samples[SAMPLES];
static volatile unsigned sample_count;
static mach_port_t main_thread;

static void *
sampler(__unused void *ignored)
{
	while (sample_count < SAMPLES) {
		arm_thread_state64_t state;
		mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;

		if (thread_get_state(main_thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count) != KERN_SUCCESS) {
			break;
		}
		samples[sample_count++] = (uintptr_t)arm_thread_state64_get_pc(state);
		usleep(500);
	}
	return NULL;
}

static void
at_the_end(void)
{
	unsigned count = sample_count;
	unsigned shown = 0;
	uint64_t now, lived;

	if (!ours) {
		return;
	}
	now = now_us();
	lived = now >= loaded_us ? now - loaded_us : 0;
	say("hakios: %s: at the end (an exit handler ran: it left of its own accord), %u samples, %llu.%03llu "
	    "ms of life\n", proc_tag, count, (unsigned long long)(lived / 1000), (unsigned long long)(lived % 1000));
	dump_events("at the end");
	/* every distinct pc, newest first: a fifth of a second of a daemon is a short story */
	for (unsigned i = count; i > 0 && shown < 40; i--) {
		uintptr_t pc = samples[i - 1];
		bool seen = false;

		for (unsigned j = i; j < count; j++) {
			seen |= samples[j] == pc;
		}
		if (seen) {
			continue;
		}
		shown++;
		say("hakios: %s: was at %#lx (cache %#lx, own %#lx)\n", proc_tag, pc, pc - slide, pc - own_slide);
	}
}

static void
watched_exit(int status)
{
	char frames[10 * 28 + 1] = "";

	dump_events("LEAVING (exit)");
	if (ours) {
		frames_from((uintptr_t)__builtin_frame_address(0), frames, sizeof(frames));
		say("hakios: %s: LEAVING, exit(%d), called from%s (unslid)\n", proc_tag, status, frames);
	}
	exit(status);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} interposed[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)watched_IOServiceMatching, (const void *)IOServiceMatching },
	{ (const void *)watched_IOServiceGetMatchingServices, (const void *)IOServiceGetMatchingServices },
	{ (const void *)watched_IOServiceGetMatchingService, (const void *)IOServiceGetMatchingService },
	{ (const void *)watched_IOServiceOpen, (const void *)IOServiceOpen },
	{ (const void *)watched_IOConnectCallMethod, (const void *)IOConnectCallMethod },
	{ (const void *)watched_exit, (const void *)exit },
	{ (const void *)watched__exit, (const void *)_exit },
	{ (const void *)watched_abort, (const void *)abort },
	{ (const void *)watched_open, (const void *)open },
	{ (const void *)watched_sysctlbyname, (const void *)sysctlbyname },
	{ (const void *)watched_sysctl, (const void *)sysctl },
	{ (const void *)watched___sysctl, (const void *)__sysctl },
	{ (const void *)watched___mac_syscall, (const void *)__mac_syscall },
	{ (const void *)watched_MGCopyAnswer, (const void *)MGCopyAnswer },
	{ (const void *)watched_SecTaskCopyValueForEntitlement, (const void *)SecTaskCopyValueForEntitlement },
	{ (const void *)watched_dlopen, (const void *)dlopen },
	{ (const void *)watched_xpc_connection_create_mach_service, (const void *)xpc_connection_create_mach_service },
	{ (const void *)watched_stat, (const void *)stat },
	{ (const void *)watched_access, (const void *)access },
	{ (const void *)watched_mkdir, (const void *)mkdir },
	{ (const void *)watched_getenv, (const void *)getenv },
	{ (const void *)watched_dlsym, (const void *)dlsym },
	{ (const void *)watched__NSGetExecutablePath, (const void *)_NSGetExecutablePath },
	{ (const void *)watched_bootstrap_look_up, (const void *)bootstrap_look_up },
	{ (const void *)watched_bootstrap_look_up2, (const void *)bootstrap_look_up2 },
	{ (const void *)watched_bootstrap_look_up3, (const void *)bootstrap_look_up3 },
};

/* n03_f38_fp_serve */
extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_check_in(mach_port_t bp, const char *service_name, mach_port_t *server_port);

typedef struct {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	kern_return_t RetCode;
} f38_fp_mig_reply_t;

typedef struct {
	const char *name;
	mach_port_t port;
} f38_fp_port_ctx_t;

static bool f38_fp_kernel_has_bridge(void)
{
	static const char *const drivers[] = { "com_apple_driver_FairPlayIOKit", "AvpFairPlayDriver" };
	for (unsigned i = 0; i < sizeof(drivers) / sizeof(drivers[0]); i++) {
		CFMutableDictionaryRef m = IOServiceMatching(drivers[i]);
		if (m != NULL) {
			io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, m);
			if (MACH_PORT_VALID(svc)) {
				IOObjectRelease(svc);
				return true;
			}
		}
	}
	return false;
}

static void *
f38_fp_serve_port(void *arg)
{
	f38_fp_port_ctx_t ctx = *(const f38_fp_port_ctx_t *)arg;
	unsigned long handled = 0;

	say("hakios: fairplayd: f38 direct per-port fast-fail on %s (port %#x)\n",
	    ctx.name, (unsigned)ctx.port);
	for (;;) {
		union {
			mach_msg_header_t Head;
			unsigned char space[8192];
		} req;
		kern_return_t kr = mach_msg(&req.Head, MACH_RCV_MSG, 0, sizeof(req), ctx.port,
		    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		if (kr != KERN_SUCCESS) {
			if (kr == MACH_RCV_INVALID_NAME || kr == MACH_RCV_PORT_DIED || kr == MACH_RCV_PORT_CHANGED) {
				break;
			}
			continue;
		}
		int id = req.Head.msgh_id;
		int complex = vayu_fairplay_mig_has_ool((uint32_t)req.Head.msgh_bits);
		mach_port_t reply = req.Head.msgh_remote_port;
		handled++;
		if (MACH_PORT_VALID(reply)) {
			f38_fp_mig_reply_t rep;
			memset(&rep, 0, sizeof(rep));
			rep.Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
			rep.Head.msgh_size = sizeof(rep);
			rep.Head.msgh_remote_port = reply;
			rep.Head.msgh_id = vayu_fairplay_mig_reply_id(id);
			rep.NDR = NDR_record;
			rep.RetCode = KERN_FAILURE;
			kr = mach_msg(&rep.Head, MACH_SEND_MSG, sizeof(rep), 0, MACH_PORT_NULL,
			    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
			if (handled <= 32 || (handled % 100) == 0) {
				say("hakios: fairplayd: f38 %s MIG %d (%s%s) -> KERN_FAILURE (send %#x, n=%lu)\n",
				    ctx.name, id, vayu_fairplay_mig_describe(id),
				    complex ? ", ool-freed" : "", kr, handled);
			}
		}
		/* Release OOL VM descriptors/vouchers on MIG 1200/1202 without touching receive/reply ports */
		req.Head.msgh_local_port = MACH_PORT_NULL;
		req.Head.msgh_remote_port = MACH_PORT_NULL;
		req.Head.msgh_bits &= ~(mach_msg_bits_t)(MACH_MSGH_BITS_LOCAL_MASK | MACH_MSGH_BITS_REMOTE_MASK);
		mach_msg_destroy(&req.Head);
	}
	return NULL;
}

static void
f38_fp_start_xpc_fast_fail(void)
{
	typedef void *(*create_fn_t)(const char *, dispatch_queue_t, uint64_t);
	typedef void (*set_handler_fn_t)(void *, void (^)(void *));
	typedef void (*conn_op_fn_t)(void *);
	typedef void *(*get_type_fn_t)(void *);
	create_fn_t fn_create = (create_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
	set_handler_fn_t fn_set = (set_handler_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_event_handler");
	conn_op_fn_t fn_resume = (conn_op_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_resume");
	conn_op_fn_t fn_cancel = (conn_op_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_cancel");
	get_type_fn_t fn_type = (get_type_fn_t)dlsym(RTLD_DEFAULT, "xpc_get_type");
	void *type_conn = dlsym(RTLD_DEFAULT, "_xpc_type_connection");
	if (!fn_create || !fn_set || !fn_resume || !fn_cancel || !fn_type || !type_conn) {
		return;
	}
	static void *listener;
	dispatch_queue_t q = dispatch_queue_create("com.hakios.f38.fairplay.xpc", DISPATCH_QUEUE_SERIAL);
	listener = fn_create("com.apple.fairplayd.xpc", q, 1ULL);
	if (listener == NULL) {
		return;
	}
	fn_set(listener, ^(void *event) {
		if (event != NULL && fn_type(event) == type_conn) {
			fn_set(event, ^(__unused void *msg) {});
			fn_resume(event);
			fn_cancel(event);
		}
	});
	fn_resume(listener);
	say("hakios: fairplayd: f38 fast-failing peers on com.apple.fairplayd.xpc\n");
}

static void
f38_fp_serve_now(void)
{
	static const char *const services[] = { "com.apple.fairplayd", "com.apple.fairplayd.versioned" };
	static f38_fp_port_ctx_t active[2];
	size_t checked = 0;
	for (size_t i = 0; i < 2; i++) {
		mach_port_t sp = MACH_PORT_NULL;
		if (bootstrap_check_in(bootstrap_port, services[i], &sp) == KERN_SUCCESS && MACH_PORT_VALID(sp)) {
			active[checked].name = services[i];
			active[checked].port = sp;
			checked++;
		}
	}
	if (checked == 0) {
		return;
	}
	f38_fp_start_xpc_fast_fail();
	for (size_t i = 0; i + 1 < checked; i++) {
		pthread_t tid;
		if (pthread_create(&tid, NULL, f38_fp_serve_port, &active[i]) == 0) {
			pthread_detach(tid);
		}
	}
	f38_fp_serve_port(&active[checked - 1]);
}

__attribute__((constructor))
static void
hakios_fairplay_init(void)
{
	char arguments[8192] = "";
	size_t arguments_size = sizeof(arguments) - 1;
	const char *name = getprogname();
	size_t length = 0;
	struct sigaction action;
	bool match;

	match = name != NULL && (strncmp(name, "fairplayd", 9) == 0 || strcmp(name, "mobileactivationd") == 0);
	if (!match) {
		return;
	}
	proc_tag = name;
	/*
	 * The two switches, read BEFORE enabling any hook, thread or signal handler: default=0 must be a true
	 * no-op. Check environment first (a job plist's EnvironmentVariables reaches a daemon of mobile's where
	 * kern.bootargs may not), then kern.bootargs (8 KB buffer: iOS 16 command lines exceed 3 KB).
	 */
	in_ours = true;
	if (sysctlbyname("kern.bootargs", arguments, &arguments_size, NULL, 0) != 0) {
		arguments[0] = 0;
	} else {
		arguments[arguments_size < sizeof(arguments) ? arguments_size : sizeof(arguments) - 1] = 0;
	}
	in_ours = false;
	/* n03_f38_fp_gate */
	tracing = switch_is_on("vayu_fairplay_trace", arguments);
	platform = switch_is_on("vayu_fairplay_env", arguments);
	{
		vayu_f38_store_policy_t f38 = vayu_f38_store_policy(arguments);
		int watch_only = (getenv("ONEIOS_FP_WATCH_ONLY") != NULL) ? 1 : 0;
		int force_stub = (getenv("ONEIOS_FP_FORCE_STUB") != NULL) ? 1 : 0;
		vayu_fp_mode_t mode = vayu_fairplay_decide_mode(name, f38.fairplay_serve,
		    f38.fairplay_serve ? (f38_fp_kernel_has_bridge() ? 1 : 0) : 0, force_stub, watch_only);
		if (mode == VAYU_FP_MODE_SERVE_NOW && !tracing && !platform) {
			f38_fp_serve_now();
			return;
		}
	}
	if (!tracing && !platform) {
		return;
	}
	loaded_us = now_us();
	find_main_text();
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	own_slide = (uintptr_t)_dyld_get_image_vmaddr_slide(0);
	ours = true;
	say("hakios: %s: vayu_fairplay_trace=%d vayu_fairplay_env=%d%s\n", proc_tag, tracing ? 1 : 0,
	    platform ? 1 : 0, arguments[0] != 0 ? "" : " (the boot-args cannot be read: the environment said)");
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = say_the_fault;
	action.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	sigaction(SIGABRT, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGTRAP, &action, NULL);
	main_thread = mach_thread_self();
	atexit(at_the_end);
	{
		pthread_t thread;

		if (pthread_create(&thread, NULL, sampler, NULL) == 0) {
			pthread_detach(thread);
		}
	}
	{
		char ***argv = _NSGetArgv();
		int *argc = _NSGetArgc();

		say("hakios: %s: ours is in, %d argument(s)\n", proc_tag, argc != NULL ? *argc : -1);
		for (int i = 0; argv != NULL && argc != NULL && i < *argc && i < 6; i++) {
			say("hakios: %s: argv[%d] = %s\n", proc_tag, i, (*argv)[i] != NULL ? (*argv)[i] : "(null)");
		}
	}
	platform_census();
	scan_own_names();
}
