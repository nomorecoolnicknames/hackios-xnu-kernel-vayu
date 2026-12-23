/*
 * libnfcrestore.dylib: stop nfcd's NFCC firmware-restore retry loop on vayu (NXP PN553).
 *
 * WHAT HAPPENS
 * ------------
 * nfcd opens the PN553 through the AppleStockholm bridge (vayu_nfc_ios=2).  The stock NXP
 * stack then sends the proprietary PROP_SET_CONFIG for the HSU baud rate,
 *
 *     2F 03 08 10 00 00 5A 05 DC 02 04
 *
 * and the bridge rejects every 2Fxx except 2F02, so LibNfc prints "Configure HSU baud rate
 * failed!", the stack does not start (NFDriverLoadStack status 0x10) and nfcd treats the
 * NFCC as one that needs a firmware restore.  There is no restore path on this phone:
 *
 *   - com.apple.nfrestore is not one of the jobs in /redwood/LaunchDaemons, so the lookup
 *     fails with error 3 (No such process) before any helper runs;
 *   - even with the job, nfrestore_service would read
 *     /usr/standalone/firmware/nfrestore/firmware (a string in its binary), and
 *     sysimage/select-system.py deliberately leaves usr/standalone/ out of the system image;
 *   - the bridge refuses SetDownloadRequest(1), so the PN553 is never put in download mode.
 *
 * The restore therefore always fails, and -[NFDriverWrapper scheduleNFCCRecoveryOnQueue:
 * onSuccess:] asks -[NFDriverWrapper nextRetryTime] how long to wait.  That method indexes a
 * table with the wrapper's retry index; entry 0 is 0 seconds, so the retry is a busy loop
 * (669 524 "Restoring NFCC" lines and 334 848 "Retrying recovery in 0.000000 seconds" lines
 * in the TEST5Q log; the first iterations are 1.7-2.0 ms apart).
 *
 * WHAT THIS DOES
 * --------------
 * Two exits that do not need firmware, both private methods of nfcd 20F66:
 *
 *   -[NFDriverWrapper nextRetryTime] returns 86400 seconds.  This is the value the
 *   scheduler prints as "Retrying recovery in %lf seconds"; after the first failure the
 *   next attempt is a day away instead of at once, whatever entry point the timer uses.
 *
 *   -[NFDriverWrapper _attemptNFCCRecovery] returns nil, the same value its own
 *   "Skipping NFCC recovery" branch returns.  If the timer does enter recovery through this
 *   method, it no longer calls +[NFRestoreService restoreNFCC:] and no longer produces a
 *   failure that schedules another attempt.  If the entry point is different, the first
 *   hook still stops the busy loop.  Its log is limited to the first eight calls, so a tight
 *   caller cannot replace one flood with another.
 *
 * Both are process-local replacements: class_copyMethodList returns only the class's own
 * methods, so an inherited method is never replaced; nothing on disk is modified.  Removing
 * the INJECT line from userland/build.sh reverts it on the next boot.
 *
 * The dylib is loaded by the kernel's kern.exec_inject path (etc/inject.conf), the same way
 * libhakios/libbt reach SpringBoard and bluetoothd.
 */
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <pthread.h>
#include "vayu_i16_f46_15_logic.h" /* F46_15_I16_FIXES */
#include "vayu_i16_f47_05_logic.h" /* F47_05_I16_NFCD_CAM */

#define NF_RETRY_SECONDS        86400.0
#define NF_SKIP_LOGS            8

static unsigned int nf_skipped;

static id
nf_skip_attempt(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (nf_skipped++ < NF_SKIP_LOGS) {
		fprintf(stderr, "libnfcrestore: -[NFDriverWrapper _attemptNFCCRecovery] skipped "
		    "(PN553: no nfrestore service/firmware; the bridge refuses download mode)\n");
	}
	return nil;
}

static double
nf_slow_retry(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NF_RETRY_SECONDS;
}

/*
 * Replace a method only when it is implemented by this class itself.  class_copyMethodList
 * returns the class's own methods and not the ones it inherits; replacing an inherited method
 * would change every subclass, which is not what this shim is for.
 */
static Method
nf_own_method(Class cls, SEL selector)
{
	unsigned int count = 0;
	Method *list = class_copyMethodList(cls, &count);
	Method found = NULL;

	for (unsigned int i = 0; i < count; i++) {
		if (method_getName(list[i]) == selector) {
			found = list[i];
			break;
		}
	}
	free(list);
	return found;
}

static void
nf_replace(const char *class_name, const char *selector_name, IMP replacement, const char *what)
{
	Class cls = objc_getClass(class_name);
	Method method;

	if (cls == Nil) {
		fprintf(stderr, "libnfcrestore: class %s not found; %s NOT installed\n", class_name, what);
		return;
	}
	method = nf_own_method(cls, sel_registerName(selector_name));
	if (method == NULL) {
		fprintf(stderr, "libnfcrestore: -[%s %s] is not implemented by the class itself; "
		    "%s NOT installed\n", class_name, selector_name, what);
		return;
	}
	method_setImplementation(method, replacement);
	fprintf(stderr, "libnfcrestore: -[%s %s] replaced: %s\n", class_name, selector_name, what);
}

static id
nf_skip_restore_service(id self, SEL _cmd, id argument)
{
	static unsigned int said;
	(void)self; (void)_cmd; (void)argument;
	if (said++ < 8) {
		fprintf(stderr, "libnfcrestore: +[NFRestoreService restoreNFCC:] skipped (PN553 guard)\n");
	}
	return nil;
}

/* F47_05_I16_NFCD_CAM: zero-respawn park across dyld-shared-cache direct exit(1) */
static struct vayu_f47_05_nfcd_state nf_f47_state;
static pthread_mutex_t nf_f47_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t nf_nodl_loop;
static volatile sig_atomic_t nf_sigterm_seen;
static volatile int nf_park_logged;

typedef unsigned long long (*nf_open_session_imp_t)(id, SEL, id, id *);
static nf_open_session_imp_t nf_orig_open_session;

static uint64_t
nf_now_us(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) {
		(void)mach_timebase_info(&tb);
	}
	uint64_t t = mach_absolute_time();
	if (tb.denom == 0) {
		return t / 1000ULL;
	}
	return (t * (uint64_t)tb.numer) / ((uint64_t)tb.denom * 1000ULL);
}

static uint32_t
nf_bootarg_u32(const char *key)
{
	char buf[4096];
	size_t len = sizeof(buf) - 1;
	if (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0) {
		return 0u;
	}
	buf[len] = '\0';
	return vayu_f47_05_parse_bootarg_u32(buf, key, 0u);
}

static void
nf_on_sigterm(int sig)
{
	(void)sig;
	nf_sigterm_seen = 1;
}

static void
nf_park_forever(const char *via, int status, enum vayu_f47_05_nfcd_park_reason reason,
    uint32_t open_depth, uint32_t open_failures, uint32_t dl_refusals)
{
	if (__sync_bool_compare_and_swap(&nf_park_logged, 0, 1)) {
		fprintf(stderr, "libnfcrestore: f47-05: vayu_nfc_nodl_loop=%u: parking nfcd via %s "
		    "(status=%d, reason=%s, open_depth=%u, open_fail=%u, dl_ref=%u; "
		    "0 respawns, PN553 DL blocked, SIGTERM exits 0)\n",
		    nf_nodl_loop, via, status, vayu_f47_05_nfcd_park_reason_str(reason),
		    open_depth, open_failures, dl_refusals);
		fflush(stderr);
	}
	/* nfcd's main() sets SIG_IGN for SIGTERM/SIGINT; re-arm so launchd shutdown exits 0. */
	signal(SIGTERM, nf_on_sigterm);
	signal(SIGINT, nf_on_sigterm);
	while (!nf_sigterm_seen) {
		sleep(3600);
	}
	_exit(0);
}

static unsigned long long
nf_wrap_open_session(id self, SEL _cmd, id session, id *error_out)
{
	uint64_t t_enter = nf_now_us();
	pthread_mutex_lock(&nf_f47_lock);
	vayu_f47_05_nfcd_on_open_enter(&nf_f47_state, t_enter);
	pthread_mutex_unlock(&nf_f47_lock);

	unsigned long long rc = nf_orig_open_session != NULL
	    ? nf_orig_open_session(self, _cmd, session, error_out) : 2ULL;

	uint64_t t_exit = nf_now_us();
	pthread_mutex_lock(&nf_f47_lock);
	vayu_f47_05_nfcd_on_open_exit(&nf_f47_state, (uint64_t)rc, t_exit);
	pthread_mutex_unlock(&nf_f47_lock);
	return rc;
}

static kern_return_t
nf_interpose_ioconnect_scalar(mach_port_t connection, uint32_t selector,
    const uint64_t *input, uint32_t inputCnt, uint64_t *output, uint32_t *outputCnt)
{
	kern_return_t kr = IOConnectCallScalarMethod(connection, selector, input, inputCnt, output, outputCnt);
	if (nf_nodl_loop != 0u && vayu_f47_05_nfcd_is_dl_refusal(selector, input, inputCnt, (int32_t)kr)) {
		uint64_t now = nf_now_us();
		pthread_mutex_lock(&nf_f47_lock);
		vayu_f47_05_nfcd_note_dl_refusal(&nf_f47_state, now);
		pthread_mutex_unlock(&nf_f47_lock);
	}
	return kr;
}

static kern_return_t
nf_interpose_ioconnect_method(mach_port_t connection, uint32_t selector,
    const uint64_t *input, uint32_t inputCnt, const void *inputStruct, size_t inputStructCnt,
    uint64_t *output, uint32_t *outputCnt, void *outputStruct, size_t *outputStructCnt)
{
	kern_return_t kr = IOConnectCallMethod(connection, selector, input, inputCnt,
	    inputStruct, inputStructCnt, output, outputCnt, outputStruct, outputStructCnt);
	if (nf_nodl_loop != 0u && vayu_f47_05_nfcd_is_dl_refusal(selector, input, inputCnt, (int32_t)kr)) {
		uint64_t now = nf_now_us();
		pthread_mutex_lock(&nf_f47_lock);
		vayu_f47_05_nfcd_note_dl_refusal(&nf_f47_state, now);
		pthread_mutex_unlock(&nf_f47_lock);
	}
	return kr;
}

static void
nf_interpose_exit(int status)
{
	if (status == 0) {
		pthread_mutex_lock(&nf_f47_lock);
		vayu_f47_05_nfcd_note_clean_exit(&nf_f47_state);
		pthread_mutex_unlock(&nf_f47_lock);
		exit(0);
	}
	uint64_t now = nf_now_us();
	pthread_mutex_lock(&nf_f47_lock);
	enum vayu_f47_05_nfcd_park_reason reason = vayu_f47_05_nfcd_eval_park_exit(
	    &nf_f47_state, status, now, nf_nodl_loop, nf_sigterm_seen != 0);
	uint32_t od = nf_f47_state.open_depth;
	uint32_t of = nf_f47_state.open_failures;
	uint32_t dr = nf_f47_state.dl_refusals;
	pthread_mutex_unlock(&nf_f47_lock);
	if (reason != VAYU_F47_05_NFCD_PARK_NONE) {
		nf_park_forever("exit", status, reason, od, of, dr);
	}
	exit(status);
}

static void
nf_interpose__exit(int status)
{
	if (status == 0) {
		pthread_mutex_lock(&nf_f47_lock);
		vayu_f47_05_nfcd_note_clean_exit(&nf_f47_state);
		pthread_mutex_unlock(&nf_f47_lock);
		_exit(0);
	}
	uint64_t now = nf_now_us();
	pthread_mutex_lock(&nf_f47_lock);
	enum vayu_f47_05_nfcd_park_reason reason = vayu_f47_05_nfcd_eval_park_exit(
	    &nf_f47_state, status, now, nf_nodl_loop, nf_sigterm_seen != 0);
	uint32_t od = nf_f47_state.open_depth;
	uint32_t of = nf_f47_state.open_failures;
	uint32_t dr = nf_f47_state.dl_refusals;
	pthread_mutex_unlock(&nf_f47_lock);
	if (reason != VAYU_F47_05_NFCD_PARK_NONE) {
		nf_park_forever("_exit", status, reason, od, of, dr);
	}
	_exit(status);
}

/*
 * Catch-all for intra-dyld-shared-cache direct calls to libsystem_c!_exit(1)
 * (libNFC_HAL!_phOsalNfc_RaiseExceptionWithDescription @ 0x1f51faa70 and
 * libPN548_API @ 0x1f13f1bf0), which bypass __DATA,__interpose via direct
 * __TEXT branch islands but always run atexit() handlers via __cxa_finalize.
 */
static void
nf_on_atexit_park(void)
{
	uint64_t now = nf_now_us();
	pthread_mutex_lock(&nf_f47_lock);
	enum vayu_f47_05_nfcd_park_reason reason = vayu_f47_05_nfcd_eval_park_atexit(
	    &nf_f47_state, now, nf_nodl_loop, nf_sigterm_seen != 0);
	uint32_t od = nf_f47_state.open_depth;
	uint32_t of = nf_f47_state.open_failures;
	uint32_t dr = nf_f47_state.dl_refusals;
	pthread_mutex_unlock(&nf_f47_lock);
	if (reason != VAYU_F47_05_NFCD_PARK_NONE) {
		nf_park_forever("atexit", 1, reason, od, of, dr);
	}
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	const void *replacement;
	const void *replacee;
} nf_f47_05_interpose[] = {
	{ (const void *)nf_interpose_ioconnect_scalar, (const void *)IOConnectCallScalarMethod },
	{ (const void *)nf_interpose_ioconnect_method, (const void *)IOConnectCallMethod },
	{ (const void *)nf_interpose_exit, (const void *)exit },
	{ (const void *)nf_interpose__exit, (const void *)_exit },
};

__attribute__((constructor))
static void
nf_restore_shim_init(void)
{
	vayu_f47_05_nfcd_state_init(&nf_f47_state);
	nf_nodl_loop = nf_bootarg_u32("vayu_nfc_nodl_loop");
	if (nf_nodl_loop != 0u) {
		(void)atexit(nf_on_atexit_park);
		Class dcls = objc_getClass("NFDriverWrapper");
		Method om = dcls != Nil ? nf_own_method(dcls, sel_registerName("openSession:error:")) : NULL;
		if (om != NULL && method_getTypeEncoding(om) != NULL &&
		    (method_getTypeEncoding(om)[0] == 'Q' || method_getTypeEncoding(om)[0] == 'I')) {
			nf_orig_open_session = (nf_open_session_imp_t)method_setImplementation(om, (IMP)nf_wrap_open_session);
			fprintf(stderr, "libnfcrestore: f47-05: -[NFDriverWrapper openSession:error:] wrapped\n");
		}
		fprintf(stderr, "libnfcrestore: f47-05: vayu_nfc_nodl_loop=%u active "
		    "(atexit + openSession + IOConnect/exit/_exit park; PN553 DL blocked=%d)\n",
		    nf_nodl_loop, vayu_f47_05_nfcd_pn553_dl_allowed() ? 0 : 1);
	}
	nf_replace("NFDriverWrapper", "_attemptNFCCRecovery", (IMP)nf_skip_attempt,
	    "no restore attempt");
	nf_replace("NFDriverWrapper", "nextRetryTime", (IMP)nf_slow_retry,
	    "retry delay 86400 s");
	{
		Class cls = objc_getClass("NFRestoreService");
		Method m = cls != Nil ? class_getClassMethod(cls, sel_registerName("restoreNFCC:")) : NULL;
		if (m != NULL && method_getTypeEncoding(m)[0] == '@') {
			method_setImplementation(m, (IMP)nf_skip_restore_service);
			fprintf(stderr, "libnfcrestore: +[NFRestoreService restoreNFCC:] replaced: no firmware restore\n");
		}
	}
}
