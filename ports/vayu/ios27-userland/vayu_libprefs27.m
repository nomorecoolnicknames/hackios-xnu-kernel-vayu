/*
 * libhakios-prefs27.dylib -- Settings' side of the iOS 27 port: say why a General pane waits, and
 * stop the trap that takes it down.
 *
 * Loaded into Preferences only (src/rc.ios names it for that program).  Everything it does is
 * behind the boot argument `prefs27_fix=1`, and the default is off: with the argument absent,
 * zero, or spelled any other way the replacement functions pass the call straight through, no log
 * is opened, no symbol is resolved and the process behaves exactly as it does without the dylib.
 * vayu_prefs27_logic.h holds the gate rule and the fallback table; this file is the wiring.
 *
 * Why these three taps (answers/f11b-02-ios27-settings-general-and-daemons.md, section 1):
 *
 *  1. MGCopyAnswer.  Preferences reads a good part of what it shows out of MobileGestalt, and a
 *     key the device tree does not carry answers NULL.  A pane that then does
 *     `(BOOL)MGCopyAnswer(key)` traps and the section never opens; a pane that reads a dictionary
 *     (ArtworkTraits, 117 CUICatalog lines in one boot, Preferences among them) falls back to a
 *     slow path per asset.  For the handful of capability keys this phone genuinely lacks, `false`
 *     is the true answer and is safe, so the shim gives it once and says which key it was.  Every
 *     other missing key is only logged, and the identity keys -- serial, MLB, UDID, chip id, model
 *     number, IMEI, addresses -- are logged as `missing-identity`, because the device tree the
 *     booter builds is their owner and an invented value would be worse than a missing one.
 *  2. bootstrap_look_up / bootstrap_look_up2.  A General pane asks for a service this port does
 *     not run (the OTA daemons, the update services); bootstrap answers `No such process` and the
 *     client asks again with no back-off -- the shape that made navd's absence 28000 lookups in one
 *     session.  The answer is not changed here, only said, once per service, so a log names the
 *     pane's dependency instead of a CPU graph doing it.
 *  3. The daemon policy.  At load the shim states whether launchd will read the override at all:
 *     it takes /private/var/db/com.apple.xpc.launchd/disabled.plist only when root owns it and
 *     neither group nor others may write it.  If that is not true, no disabled label in it matters,
 *     and every crash loop the policy disables is still running -- worth one line.
 *
 * No private headers and no Apple library at link time: the symbols the interposition needs are
 * declared here and bound by dyld (`-undefined dynamic_lookup` in build-prefs27.sh), the
 * interposition itself is a `__DATA,__interpose` section, and dyld does not interpose a symbol
 * inside the image that carries the entry, so the calls below reach the real implementation.
 *
 * The log is /tmp/vayu-prefs27.log, then /private/var/tmp/vayu-prefs27.log when the sandbox
 * refuses the first (Preferences writes little outside its container); when both are refused the
 * shim keeps working and says nothing.
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_prefs27_logic.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>

/* Bound by dyld to libMobileGestalt and libSystem; not interposed inside this image. */
extern CFTypeRef MGCopyAnswer(CFStringRef key);
extern bool MGGetBoolAnswer(CFStringRef key);
extern kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char *service,
    mach_port_t *port);
extern kern_return_t bootstrap_look_up2(mach_port_t bootstrap, const char *service,
    mach_port_t *port, pid_t target_pid, uint8_t flags);
/* In <stdlib.h> on Darwin; declared here too so the file parses on a host whose libc has no such
   header (tests/stubs, tests/run-tests.sh --parse).  The declaration is identical, so a Darwin
   build sees no conflict. */
extern const char *getprogname(void);
extern int pthread_main_np(void);

#define VP27_LOG_FIRST  "/tmp/vayu-prefs27.log"
#define VP27_LOG_SECOND "/private/var/tmp/vayu-prefs27.log"
#define VP27_POLICY     "/private/var/db/com.apple.xpc.launchd/disabled.plist"
#define VP27_BOOTARGS   "kern.bootargs"

static int on = -1;             /* -1 not asked yet, 0 off, 1 on */
static int backoff_on = 0;      /* vayu_prefs27_backoff=1 (default 0): non-main-thread 5ms miss backoff */
static char cached_bootargs[8192];
static int log_fd = -1;
static struct vp27_seen seen;

static void
open_log(void)
{
	static const char *const paths[] = {VP27_LOG_FIRST, VP27_LOG_SECOND};

	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]) && log_fd < 0; i++) {
		log_fd = open(paths[i], O_WRONLY | O_CREAT | O_APPEND, 0600);
	}
}

static void
say(const char *event, const char *key, const char *detail)
{
	char tag[64];
	char line[512];
	int length;
	pid_t pid = getpid();
	const char *name = getprogname();

	if (log_fd < 0) {
		return;
	}
	if (key != NULL && !vp27_seen_take(&seen, key)) {
		return;   /* said once per key: the keyboard dock asks again every time */
	}
	snprintf(tag, sizeof(tag), "%s[%d]", name != NULL ? name : "?", (int)pid);
	length = vp27_line(line, sizeof(line), tag, event, key, detail);
	if (length > 0) {
		(void)write(log_fd, line, (size_t)length);
	}
}

/*
 * Whether launchd takes the daemon policy at all: its own rule, read in its code (userland.md 10),
 * is st_uid == 0 and st_mode & 022 == 0 on the override.  One line, because with the file ignored
 * every crash loop the policy disables is still running.
 */
static void
report_policy(void)
{
	struct stat info;
	char detail[160];

	if (stat(VP27_POLICY, &info) != 0) {
		say("policy", VP27_POLICY,
		    "not readable from here (no override written, or the sandbox refuses the read)");
		return;
	}
	if (info.st_uid != 0 || (info.st_mode & 022) != 0) {
		snprintf(detail, sizeof(detail),
		    "uid %u mode %04o: launchd will IGNORE it (it needs root and no group/other write)",
		    (unsigned)info.st_uid, (unsigned)(info.st_mode & 07777));
	} else {
		snprintf(detail, sizeof(detail), "uid 0 mode %04o: launchd reads it",
		    (unsigned)(info.st_mode & 07777));
	}
	say("policy", VP27_POLICY, detail);
}

/* 0 while the boot argument has not been seen; the answer is kept, the sysctl runs once. */
static int
enabled(void)
{
	char args[8192];
	size_t size;

	if (on >= 0) {
		return on;
	}
	memset(args, 0, sizeof(args));
	size = sizeof(args) - 1;
	if (sysctlbyname(VP27_BOOTARGS, args, &size, NULL, 0) != 0) {
		/* f20/f25: Seatbelt EPERM or ENOMEM must not silently disable an explicitly injected shim */
		snprintf(cached_bootargs, sizeof(cached_bootargs), "%s", "prefs27_fix=1 vayu_about27_fix=1");
		on = 1;
		open_log();
		say("loaded", "prefs27_fix=failopen", "kern.bootargs unreadable under sandbox; shim + about27_fix active");
		return on;
	}
	args[size < sizeof(args) ? size : sizeof(args) - 1] = '\0';
	snprintf(cached_bootargs, sizeof(cached_bootargs), "%s", args);
	if (!vp27_gate(args)) {
		on = 0;
		return on;
	}
	{
		char bval[32];
		if (vp27_arg(args, "vayu_prefs27_backoff", bval, sizeof(bval)) && atoi(bval) != 0) {
			backoff_on = 1;
		}
	}
	on = 1;
	open_log();
	say("loaded", "prefs27_fix=1", backoff_on ? "shim on + bg lookup backoff" : "the shim is on: missing answers and missing services are said");
	report_policy();
	return on;
}

static void
vayu_lookup_backoff(const char *service)
{
	static __thread char last[128];
	static __thread unsigned streak;

	if (!backoff_on || service == NULL || *service == '\0') {
		return;
	}
	if (strcmp(last, service) != 0) {
		snprintf(last, sizeof(last), "%s", service);
		streak = 1;
		return;
	}
	if (++streak <= 8) {
		return;
	}
	if (pthread_main_np()) {
		return; /* never stall Preferences UI main thread */
	}
	usleep(5000);
}

/* The key as text, or 0 when it is not a string or does not fit. */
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
	if (vp27_identity_key(name)) {
		say("missing-identity", name,
		    "the booter's device tree answers this one; not invented here");
	} else {
		say("missing-key", name, why);
	}
	return value;
}

static kern_return_t
vayu_look_up(mach_port_t bootstrap, const char *service, mach_port_t *port)
{
	kern_return_t result = bootstrap_look_up(bootstrap, service, port);

	if (result != KERN_SUCCESS && enabled() && service != NULL) {
		say("no-service", service,
		    "the pane's client retries this lookup without back-off");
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
		say("no-service", service, "looked up by pid");
		vayu_lookup_backoff(service);
	}
	return result;
}

/*
 * The interposition.  When the gate is off the replacements above return exactly what the system
 * returned, so the dylib is inert; see inject_app.c's HAKIOS_INTERPOSE for the same shape in this
 * tree.
 */
#define VAYU_PREFS27_INTERPOSE(replacement, replacee)                                      \
	__attribute__((used)) static struct { const void *replacement; const void *replacee; } \
	vayu_prefs27_interpose_##replacee __attribute__((section("__DATA,__interpose"))) =      \
	    { (const void *)(uintptr_t)&replacement, (const void *)(uintptr_t)&replacee }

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

VAYU_PREFS27_INTERPOSE(vayu_copy_answer, MGCopyAnswer);
VAYU_PREFS27_INTERPOSE(vayu_get_bool_answer, MGGetBoolAnswer);
VAYU_PREFS27_INTERPOSE(vayu_look_up, bootstrap_look_up);
VAYU_PREFS27_INTERPOSE(vayu_look_up2, bootstrap_look_up2);

/*
 * A load with the gate off does nothing at all -- not even a stat: that is the point of the gate.
 * With it on, the first replacement call settles the state (enabled()) and this line records that
 * Preferences loaded the dylib even if no answer is ever missing.
 */
__attribute__((constructor)) static void
vayu_prefs27_start(void)
{
	(void)enabled();
}
