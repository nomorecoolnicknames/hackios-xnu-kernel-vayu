/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * VAYU diagnostics, vayu27=1 vayu_exitlog=1 (default 0; 2: clean exits too): who kills whom, and how each process
 * ended -- for A-U3G1's backboardd, which dies 6 to 10 s in under QEMU with nothing said.
 *
 *   VAYU SIG: sender[pid] -> target[pid] SIGKILL (9) by psignal, reason RUNNINGBOARD (15) code 0x...
 *             every SIGKILL, SIGTERM, SIGABRT, SIGQUIT, SIGHUP, SIGINT, SIGSTOP, SIGSEGV, SIGBUS a process is sent
 *             (kern_sig.c psignal_internal: every path -- kill(2), terminate_with_reason(2), proc_terminate, the
 *             kernel's own -- comes through it, the sender being the process whose thread sends it)
 *   VAYU SIG: name[pid] sends it to itself: user 0: frame ...   (where, in its own code: the user backtrace,
 *             with the main image's header and the shared cache's slide to symbolicate it)
 *   VAYU EXIT: name[pid] signal 9 (SIGKILL), exit status 0; reason SIGNAL (2) code 0x9 flags 0x...: "desc";
 *             sent by name[pid]   (os_reason's namespace, code and description; for a signal, the sender the
 *             reason recorded)
 * At most 400 lines of each kind. Nothing is changed, only said.
 */
#include <kern/backtrace.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <sys/errno.h>
#include <kern/kcdata.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/event_private.h>
#include <sys/reason.h>
#include <sys/signal.h>
#include <sys/systm.h>
#include <sys/wait.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_i27_perf_sleep_logic.h>  /* F41_06_PROCLOG_INC */
#include <sys/vayu_i27_fluency_f45_logic.h>  /* F45_05_PROCLOG_INC */

#pragma clang diagnostic error "-Wuninitialized"
#pragma clang diagnostic error "-Wsometimes-uninitialized"

extern int get_preemption_level(void);
extern void IOSleep(unsigned int milliseconds);           /* osfmk/arm/cpu_data.h */
extern uint64_t sweet_sample_slide(task_t task, uint64_t *mh);  /* osfmk/kern/exception.c: shared cache slide, header */

void vayu_sig_note(proc_t from, proc_t to, int sig, const char *how, uint64_t ns, uint64_t code);
void vayu_exit_note(proc_t p, int rv);
void vayu_memstat_note(proc_t p, const char *why, uint32_t pcontrol, uint32_t old_dirty);
int  vayu_calm27_check_spawn(proc_t parent, user_addr_t user_path);

extern uint32_t memorystatus_get_available_page_count(void);
extern uint32_t memorystatus_get_critical_page_shortage_threshold(void);
extern uint32_t memorystatus_get_idle_exit_page_shortage_threshold(void);
extern unsigned int memorystatus_level;
extern vm_pressure_level_t memorystatus_vm_pressure_level;  /* kern_memorystatus_notify.c */

static uint32_t vayu_seen_memstat, vayu_seen_jetsam, vayu_seen_signal, vayu_seen_other;

static int
vayu_exitlog(void)
{
	static int on = -1;

	if (on < 0) {
		uint32_t v = 0;

		(void)PE_parse_boot_argn("vayu_exitlog", &v, sizeof(v));
		on = vayu27_enabled() ? (int)(v > 2 ? 2 : v) : 0;
	}
	return on;
}

int vayu_exitlog_level(void);
int
vayu_exitlog_level(void)
{
	return vayu_exitlog();
}

static const char *
vayu_reason_name(uint32_t ns)
{
	static const char *const names[] = {
		"INVALID", "JETSAM", "SIGNAL", "CODESIGNING", "HANGTRACER", "TEST", "DYLD", "LIBXPC", "OBJC", "EXEC",
		"SPRINGBOARD", "TCC", "REPORTCRASH", "COREANIMATION", "AGGREGATED", "RUNNINGBOARD", "SKYWALK", "SETTINGS",
		"LIBSYSTEM", "FOUNDATION", "WATCHDOG", "METAL", "WATCHKIT", "GUARD", "ANALYTICS", "SANDBOX", "SECURITY",
		"ENDPOINTSECURITY", "PAC_EXCEPTION", "BLUETOOTH_CHIP", "PORT_SPACE", "WEBKIT", "BACKLIGHTSERVICES", "MEDIA",
		"ROSETTA", "LIBIGNITION", "BOOTMOUNT", "MTE_FAIL", "REALITYKIT", "AUDIO", "WAKEBOARD", "CORERC",
		"SELF_RESTRICT", "ARKIT", "CAMERA", "BACKBOARD", "POWEREXCEPTIONS", "SECINIT", "SECURITY_SOFT_TRAPS",
		"RESOURCES",
	};

	return ns < sizeof(names) / sizeof(names[0]) ? names[ns] : "?";
}

static const char *
vayu_sig_name(int sig)
{
	switch (sig) {
	case SIGHUP: return "SIGHUP";
	case SIGINT: return "SIGINT";
	case SIGQUIT: return "SIGQUIT";
	case SIGILL: return "SIGILL";
	case SIGTRAP: return "SIGTRAP";
	case SIGABRT: return "SIGABRT";
	case SIGBUS: return "SIGBUS";
	case SIGSEGV: return "SIGSEGV";
	case SIGKILL: return "SIGKILL";
	case SIGTERM: return "SIGTERM";
	case SIGSTOP: return "SIGSTOP";
	case SIGSYS: return "SIGSYS";
	case SIGPIPE: return "SIGPIPE";
	case SIGUSR1: return "SIGUSR1";
	case SIGUSR2: return "SIGUSR2";
	default: return "signal";
	}
}

/* a process's dirty-tracking bits, by name (sys/proc.h P_DIRTY_*) */
static void
vayu_dirty_names(char *out, size_t size, uint32_t d)
{
	static const char *const names[] = {
		"track", "allow-idle-exit", "defer", "dirty", "shutdown-hold", "terminated", "busy", "marked", "aging",
		"launching", "defer-always", "shutdown-on-clean", "new-here",
	};
	size_t at = 0;

	out[0] = '\0';
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if ((d & (1u << i)) && at + strlen(names[i]) + 2 < size) {
			at += (size_t)snprintf(out + at, size - at, "%s%s", at ? "," : "", names[i]);
		}
	}
	if (at == 0) {
		strlcpy(out, "-", size);
	}
}

/* kern_memorystatus.c, where it decides to kill or terminate (the proc list lock held: printing only) */
void
vayu_memstat_note(proc_t p, const char *why, uint32_t pcontrol, uint32_t old_dirty)
{
	static int left = 400;
	char was[160], now[160];
	proc_t by = current_proc();

	if (vayu_exitlog() == 0 || left <= 0) {
		return;
	}
	left--;
	vayu_seen_memstat++;
	vayu_dirty_names(was, sizeof(was), old_dirty);
	vayu_dirty_names(now, sizeof(now), p->p_memstat_dirty);
	printf("VAYU MEMSTAT: %s[%d] (called by %s[%d]): %s; pcontrol %#x, dirty %#x (%s) -> %#x (%s), priority %d "
	    "(requested %d), state %#x\n", p->p_comm, proc_getpid(p), by ? by->p_comm : "?", by ? proc_getpid(by) : -1, why,
	    pcontrol, old_dirty, was, p->p_memstat_dirty, now, p->p_memstat_effectivepriority,
	    p->p_memstat_requestedpriority, p->p_memstat_state);
}

void
vayu_sig_note(proc_t from, proc_t to, int sig, const char *how, uint64_t ns, uint64_t code)
{
	static int left = 400;
	char fname[MAXCOMLEN + 1] = "kernel", tname[MAXCOMLEN + 1] = "?";

	if (vayu_exitlog() == 0 || left <= 0 || strcmp(how, "kill") == 0) {
		return;                 /* (kill(2) is said again by psignal) */
	}
	if (sig != SIGKILL && sig != SIGTERM && sig != SIGABRT && sig != SIGQUIT && sig != SIGHUP && sig != SIGINT &&
	    sig != SIGSTOP && sig != SIGSEGV && sig != SIGBUS) {
		return;
	}
	left--;
	if (from != PROC_NULL) {
		strlcpy(fname, from->p_comm, sizeof(fname));
	}
	if (to != PROC_NULL) {
		strlcpy(tname, to->p_comm, sizeof(tname));
	}
	if (ns != 0 || code != 0) {
		printf("VAYU SIG: %s[%d] -> %s[%d] %s (%d) by %s, reason %s (%llu) code %#llx\n", fname,
		    from ? proc_getpid(from) : -1, tname, to ? proc_getpid(to) : -1, vayu_sig_name(sig), sig, how,
		    vayu_reason_name((uint32_t)ns), ns, code);
	} else {
		printf("VAYU SIG: %s[%d] -> %s[%d] %s (%d) by %s\n", fname, from ? proc_getpid(from) : -1, tname,
		    to ? proc_getpid(to) : -1, vayu_sig_name(sig), sig, how);
	}
	/* who in the kernel sent it: the return addresses, unslid (symbolicate against the kernel file: nm -n) */
	{
		uintptr_t kf[14];
		unsigned int kn = backtrace(kf, 14, NULL, NULL);
		char line[7 * 19 + 1], dirty[160];

		for (unsigned int first = 0; first < kn; first += 7) {
			size_t at = 0;

			line[0] = '\0';
			for (unsigned int i = first; i < first + 7 && i < kn; i++) {
				at += (size_t)snprintf(line + at, sizeof(line) - at, " %lx",
				    (unsigned long)VM_KERNEL_UNSLIDE(kf[i]));
			}
			printf("VAYU SIG: %s[%d] kernel %u (unslid):%s\n", tname, to ? proc_getpid(to) : -1, first, line);
		}
		if (to != PROC_NULL) {
			vayu_dirty_names(dirty, sizeof(dirty), to->p_memstat_dirty);
			printf("VAYU SIG: %s[%d] dirty %#x (%s), priority %d (requested %d), memorystatus state %#x\n", tname,
			    proc_getpid(to), to->p_memstat_dirty, dirty, to->p_memstat_effectivepriority,
			    to->p_memstat_requestedpriority, to->p_memstat_state);
		}
	}
	/* sent to itself, from its own thread: where in its code */
	if (from != PROC_NULL && from == to && from != kernproc && current_proc() == from && ml_get_interrupts_enabled() &&
	    !ml_at_interrupt_context() && get_preemption_level() == 0) {
		uintptr_t frames[24];
		struct backtrace_user_info info = BTUINFO_INIT;
		unsigned int n = backtrace_user(frames, 24, NULL, &info);
		uint64_t mh = 0, slide = sweet_sample_slide(proc_task(from), &mh);

		printf("VAYU SIG: %s[%d] sends it to itself (main image header %#llx, shared cache slide %#llx), %u user frames%s\n",
		    fname, proc_getpid(from), mh, slide, n, info.btui_error != 0 ? " (the walk stopped on an error)" : "");
		for (unsigned int first = 0; first < n; first += 8) {
			char line[8 * 19 + 1];
			size_t at = 0;

			line[0] = '\0';
			for (unsigned int i = first; i < first + 8 && i < n; i++) {
				at += (size_t)snprintf(line + at, sizeof(line) - at, " %lx", (unsigned long)frames[i]);
			}
			printf("VAYU SIG: %s[%d] user %u:%s\n", fname, proc_getpid(from), first, line);
		}
	}
}

/* the sender a signal's reason recorded (kern_sig.c build_signal_reason: KCDATA_TYPE_PID, KCDATA_TYPE_PROCNAME) */
static bool
vayu_reason_sender(os_reason_t r, int *pid, char *name, size_t size)
{
	bool found = false;

	if (r == OS_REASON_NULL || r->osr_kcd_buf == NULL || r->osr_bufsize == 0) {
		return false;
	}
	kcdata_iter_t it = kcdata_iter(r->osr_kcd_buf, r->osr_bufsize);
	if (!kcdata_iter_valid(it) || it.item->type != KCDATA_BUFFER_BEGIN_OS_REASON) {
		return false;
	}
	it = kcdata_iter_next(it);
	KCDATA_ITER_FOREACH(it) {
		uint32_t type = kcdata_iter_type(it), n = kcdata_iter_size(it);

		if (type == KCDATA_TYPE_PID && n >= sizeof(int32_t)) {
			*pid = *(int32_t *)kcdata_iter_payload(it);
			found = true;
		} else if (type == KCDATA_TYPE_PROCNAME && n != 0) {
			strlcpy(name, kcdata_iter_payload(it), MIN(size, (size_t)n + 1));
			found = true;
		}
	}
	return found;
}


/*
 * vayu_calm27=1 (default 0): crash-loop damper for non-critical iOS 27 background daemons
 * (e.g. linkd, fileindexerd, icloudmailagent, PodcastsWidget, BooksWidgetExten) that otherwise
 * respawn hundreds of times per minute and heat the SoC to 73-74 C.
 * Critical interactive/system daemons are strictly whitelisted and NEVER throttled.
 */
#define VAYU_CALM_SLOTS         32
#define VAYU_CALM_WINDOW_NS     (30ULL * NSEC_PER_SEC)
#define VAYU_CALM_THRESHOLD     4u

static LCK_GRP_DECLARE(vayu_calm_grp, "vayu-calm27");
static LCK_MTX_DECLARE(vayu_calm_mtx, &vayu_calm_grp);
static uint32_t vayu_calm_active_slots;

static struct {
	char     name[MAXCOMLEN + 1];
	uint64_t window_start_ns;
	uint64_t cooldown_until_ns;
	uint32_t crashes;
	uint32_t bursts;
	uint32_t throttled;
} vayu_calm_tbl[VAYU_CALM_SLOTS];

/* F43_04_DEDUP_PROTECTED: unified protection list lives in vayu_calm27_is_protected() (vayu_i27_perf_sleep_logic.h) */

static struct vayu_calm27_tracker vayu_calm_f41_tr;  /* F41_06_CALM27_MODE */
static uint32_t vayu_calm_f41_sleepers;

static enum vayu_calm27_mode
vayu_calm27_mode_get(void)
{
	static int mode = -1;
	if (mode < 0) {
		uint32_t v = 0, f41 = 0;
		(void)PE_parse_boot_argn("vayu_calm27", &v, sizeof(v));
		(void)PE_parse_boot_argn("vayu_calm27_f41", &f41, sizeof(f41));
		mode = (int)vayu_calm27_resolve_mode(vayu27_enabled(), v, f41);
	}
	return (enum vayu_calm27_mode)mode;
}

static int
vayu_calm27_on(void)
{
	return vayu_calm27_mode_get() != VAYU_CALM27_OFF ? 1 : 0;
}

static void
vayu_calm27_on_exit(proc_t p, int rv)
{
	uint64_t now_ns = 0;
	int sig, idx = -1, oldest = 0;
	uint64_t oldest_ts = ~0ULL;

	enum vayu_calm27_mode cmode = vayu_calm27_mode_get();  /* F43_04_CALM27_EXIT_PACE */
	if (cmode == VAYU_CALM27_OFF || p == NULL) {
		return;
	}
	if (cmode == VAYU_CALM27_EXIT_PACE) {
		uint32_t hold_ms = 0, bursts = 0;
		enum vayu_calm27_exit_kind ekind = VAYU_CALM27_EXIT_IGNORE;
		int ecode = 0;
		os_reason_t er = p->p_exit_reason;
		bool is_jetsam = (er != OS_REASON_NULL && er->osr_namespace == OS_REASON_JETSAM);
		bool can_sleep = (get_preemption_level() == 0 && !ml_at_interrupt_context());
		bool emit_summary = false;
		struct vayu_calm27_top_slot top6[VAYU_CALM27_TOP_N];
		uint32_t top_cnt = 0, sum_sleepers = 0, sum_capped = 0;

		bzero(top6, sizeof(top6));
		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		lck_mtx_lock(&vayu_calm_mtx);
		vayu_calm_f41_tr.active_sleepers = os_atomic_load(&vayu_calm_f41_sleepers, relaxed);
		vayu_calm27_summary_record(&vayu_calm_f41_tr, p->p_comm, rv, is_jetsam, now_ns);
		emit_summary = vayu_calm27_summary_maybe_collect(&vayu_calm_f41_tr, now_ns,
		    top6, &top_cnt, &sum_sleepers, &sum_capped);
		if (!vayu_calm27_is_protected(p->p_comm)) {
			static int xpc_cap = -1;  /* F45_05_CALM27_XPCPROXY_CAP */
			if (xpc_cap < 0) {
				struct vayu_i27_fluency_cfg f45;
				vayu_f45_fluency_resolve(PE_boot_args(), &f45);
				xpc_cap = (int)f45.xpcproxy_cap_ms;
			}
			hold_ms = vayu_calm27_record_exit_status(&vayu_calm_f41_tr, cmode, p->p_comm, rv,
			    is_jetsam, now_ns, can_sleep, &bursts, &ekind, &ecode);
			hold_ms = vayu_f45_calm27_adjust_hold_ms(p->p_comm, hold_ms, (uint32_t)xpc_cap);
			if (hold_ms > 0) {
				os_atomic_inc(&vayu_calm_f41_sleepers, relaxed);
			}
		}
		lck_mtx_unlock(&vayu_calm_mtx);

		if (emit_summary && top_cnt > 0) {
			char sbuf[320];
			size_t spos = 0;
			int sn = snprintf(sbuf, sizeof(sbuf), "vayu-calm27: top exits");
			if (sn > 0 && (size_t)sn < sizeof(sbuf)) {
				spos = (size_t)sn;
			}
			for (uint32_t ti = 0; ti < top_cnt && spos + 1 < sizeof(sbuf); ti++) {
				sn = snprintf(sbuf + spos, sizeof(sbuf) - spos, " %s=%u(%u/%u/%u)",
				    top6[ti].name, top6[ti].total, top6[ti].sig, top6[ti].st, top6[ti].js);
				if (sn > 0 && spos + (size_t)sn < sizeof(sbuf)) {
					spos += (size_t)sn;
				} else {
					break;
				}
			}
			printf("%s sleepers=%u/%u capped=%u\n", sbuf, sum_sleepers,
			    VAYU_CALM27_MAX_SLEEPERS, sum_capped);
		}
		if (hold_ms > 0) {
			const char *verb = "crashed";
			const char *tag = "sig";
			uint32_t thr = VAYU_CALM27_THRESHOLD;
			uint32_t win_s = 30u;
			if (ekind == VAYU_CALM27_EXIT_NONZERO_CODE) {
				verb = "exited nonzero";
				tag = "status";
			} else if (ekind == VAYU_CALM27_EXIT_JETSAM) {
				verb = "jetsam-killed";
				tag = "sig";
			} else if (ekind == VAYU_CALM27_EXIT_RAPID_ZERO) {
				verb = "rapid exit(0)";
				tag = "status";
				thr = VAYU_CALM27_ZERO_THRESHOLD;
				win_s = 5u;
			}
			printf("vayu-calm27: %s %s %u times in %us (%s=%d) -> exit-pace %u ms in child (burst %u, sleepers=%u/%u, ZERO ENOEXEC)\n",
			    p->p_comm, verb, thr, win_s, tag, ecode, hold_ms, bursts,
			    os_atomic_load(&vayu_calm_f41_sleepers, relaxed),
			    VAYU_CALM27_MAX_SLEEPERS);
			IOSleep(hold_ms);
			os_atomic_dec(&vayu_calm_f41_sleepers, relaxed);
		}
		return;
	}
	if (vayu_calm27_is_protected(p->p_comm)) {
		return;
	}
	if (!WIFSIGNALED(rv)) {
		return;
	}
	sig = WTERMSIG(rv);
	if (!vayu_calm27_is_crash_signal(sig)) {
		return;
	}

	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	lck_mtx_lock(&vayu_calm_mtx);
	for (int i = 0; i < VAYU_CALM_SLOTS; i++) {
		if (vayu_calm_tbl[i].name[0] != '\0' &&
		    strncmp(vayu_calm_tbl[i].name, p->p_comm, MAXCOMLEN) == 0) {
			idx = i;
			break;
		}
		if (vayu_calm_tbl[i].name[0] == '\0' && idx < 0) {
			idx = i;
		}
		if (vayu_calm_tbl[i].window_start_ns < oldest_ts) {
			oldest_ts = vayu_calm_tbl[i].window_start_ns;
			oldest = i;
		}
	}
	if (idx < 0) {
		idx = oldest;
		if (vayu_calm_tbl[idx].cooldown_until_ns != 0) {
			os_atomic_dec(&vayu_calm_active_slots, relaxed);
		}
		bzero(&vayu_calm_tbl[idx], sizeof(vayu_calm_tbl[idx]));
	}
	if (vayu_calm_tbl[idx].name[0] == '\0') {
		strlcpy(vayu_calm_tbl[idx].name, p->p_comm, sizeof(vayu_calm_tbl[idx].name));
		vayu_calm_tbl[idx].window_start_ns = now_ns;
	} else if (now_ns > vayu_calm_tbl[idx].window_start_ns + VAYU_CALM_WINDOW_NS) {
		vayu_calm_tbl[idx].window_start_ns = now_ns;
		vayu_calm_tbl[idx].crashes = 0;
	}
	vayu_calm_tbl[idx].crashes++;
	if (vayu_calm_tbl[idx].crashes >= VAYU_CALM_THRESHOLD) {
		uint32_t cool_s;
		vayu_calm_tbl[idx].bursts++;
		cool_s = (vayu_calm_tbl[idx].bursts == 1) ? 45u :
		         (vayu_calm_tbl[idx].bursts == 2) ? 90u : 120u;
		if (vayu_calm_tbl[idx].cooldown_until_ns == 0) {
			os_atomic_inc(&vayu_calm_active_slots, relaxed);
		}
		vayu_calm_tbl[idx].cooldown_until_ns = now_ns + (uint64_t)cool_s * NSEC_PER_SEC;
		vayu_calm_tbl[idx].crashes = 0;
		printf("vayu-calm27: %s crashed %u times in 30s (sig=%d) -> throttling respawn for %us (burst %u)\n",
		    vayu_calm_tbl[idx].name, VAYU_CALM_THRESHOLD, sig, cool_s, vayu_calm_tbl[idx].bursts);
	}
	lck_mtx_unlock(&vayu_calm_mtx);
}

int
vayu_calm27_check_spawn(proc_t parent, user_addr_t user_path)
{
	char path[256];
	char comm[MAXCOMLEN + 1];
	size_t copied = 0;
	const char *base, *slash;
	uint64_t now_ns = 0;
	int ret = 0;

	(void)parent;
	/* F41_06_CALM27_NO_ENOEXEC: vayu_calm27=2 / vayu_calm27_f41=1 NEVER returns ENOEXEC to launchd! */
	if (vayu_calm27_spawn_errno(vayu_calm27_mode_get(), true) == 0 ||
	    os_atomic_load(&vayu_calm_active_slots, relaxed) == 0 ||
	    user_path == USER_ADDR_NULL) {
		return 0;
	}
	if (copyinstr(user_path, path, sizeof(path), &copied) != 0 || path[0] == '\0') {
		return 0;
	}
	path[sizeof(path) - 1] = '\0';
	base = path;
	for (slash = path; *slash != '\0'; slash++) {
		if (*slash == '/' && slash[1] != '\0') {
			base = slash + 1;
		}
	}
	strlcpy(comm, base, sizeof(comm));
	if (vayu_calm27_is_protected(comm)) {  /* F43_04_SPAWN_UNIFIED_PROTECTED */
		return 0;
	}

	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	lck_mtx_lock(&vayu_calm_mtx);
	for (int i = 0; i < VAYU_CALM_SLOTS; i++) {
		if (vayu_calm_tbl[i].cooldown_until_ns == 0 || vayu_calm_tbl[i].name[0] == '\0') {
			continue;
		}
		if (strncmp(vayu_calm_tbl[i].name, comm, MAXCOMLEN) == 0) {
			if (now_ns < vayu_calm_tbl[i].cooldown_until_ns) {
				vayu_calm_tbl[i].throttled++;
				if (vayu_calm_tbl[i].throttled == 1 || (vayu_calm_tbl[i].throttled % 50u) == 0) {
					uint64_t rem = (vayu_calm_tbl[i].cooldown_until_ns - now_ns) / NSEC_PER_SEC;
					printf("vayu-calm27: suppressed respawn #%u of %s (%llu s left)\n",
					    vayu_calm_tbl[i].throttled, comm, (unsigned long long)rem);
				}
				ret = ENOEXEC;
			} else {
				vayu_calm_tbl[i].cooldown_until_ns = 0;
				vayu_calm_tbl[i].crashes = 0;
				os_atomic_dec(&vayu_calm_active_slots, relaxed);
			}
			break;
		}
	}
	lck_mtx_unlock(&vayu_calm_mtx);
	return ret;
}

void
vayu_exit_note(proc_t p, int rv)
{
	static int left = 400;
	os_reason_t r = p->p_exit_reason;
	char *desc;
	char sender[MAXCOMLEN + 1] = "?";
	int spid = -1;
	int on = vayu_exitlog();

	vayu_calm27_on_exit(p, rv);

	if (on == 0 || left <= 0) {
		return;
	}
	if (on < 2 && r == OS_REASON_NULL && !WIFSIGNALED(rv) && WEXITSTATUS(rv) == 0) {
		return;                 /* (a clean exit: vayu_exitlog=2 says those too) */
	}
	left--;
	if (r != OS_REASON_NULL && r->osr_namespace == OS_REASON_JETSAM) {
		vayu_seen_jetsam++;
	} else if (r != OS_REASON_NULL && r->osr_namespace == OS_REASON_SIGNAL) {
		vayu_seen_signal++;
	} else {
		vayu_seen_other++;
	}
	desc = exit_reason_get_string_desc(r);
	if (r == OS_REASON_NULL) {
		printf("VAYU EXIT: %s[%d] %s %d (%s), exit status %d; no reason\n", p->p_comm, proc_getpid(p),
		    WIFSIGNALED(rv) ? "signal" : "no signal", WIFSIGNALED(rv) ? WTERMSIG(rv) : 0,
		    WIFSIGNALED(rv) ? vayu_sig_name(WTERMSIG(rv)) : "-", WEXITSTATUS(rv));
		return;
	}
	char by[MAXCOMLEN + 32] = "";
	if (r->osr_namespace == OS_REASON_SIGNAL && vayu_reason_sender(r, &spid, sender, sizeof(sender))) {
		snprintf(by, sizeof(by), "; sent by %s[%d]", sender, spid);
	}
	printf("VAYU EXIT: %s[%d] %s %d (%s), exit status %d; reason %s (%u) code %#llx flags %#llx: \"%s\"%s\n",
	    p->p_comm, proc_getpid(p), WIFSIGNALED(rv) ? "signal" : "no signal", WIFSIGNALED(rv) ? WTERMSIG(rv) : 0,
	    WIFSIGNALED(rv) ? vayu_sig_name(WTERMSIG(rv)) : "-", WEXITSTATUS(rv), vayu_reason_name(r->osr_namespace),
	    r->osr_namespace, r->osr_code, r->osr_flags, desc != NULL ? desc : "", by);
}

/* vayu_exitlog=1: memorystatus as it is, every 30 s -- is the memory thought short? */
static void
vayu_memstat_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		uint32_t avail = memorystatus_get_available_page_count();

		printf("VAYU MEMSTAT: available %u pages (%u MB), critical below %u, idle-exit below %u, level %u%%, pressure %d; "
		    "seen: %u memorystatus kill/terminate decisions, %u jetsam exits, %u signal exits, %u other\n", avail,
		    (uint32_t)(((uint64_t)avail * PAGE_SIZE) >> 20), memorystatus_get_critical_page_shortage_threshold(),
		    memorystatus_get_idle_exit_page_shortage_threshold(), memorystatus_level, (int)memorystatus_vm_pressure_level,
		    vayu_seen_memstat, vayu_seen_jetsam, vayu_seen_signal, vayu_seen_other);
		IOSleep(30000);
	}
}

static void
vayu_proclog_start(void)
{
	thread_t thread;

	if (vayu_exitlog() != 0 && kernel_thread_start(vayu_memstat_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, proclog, vayu_proclog_start);
