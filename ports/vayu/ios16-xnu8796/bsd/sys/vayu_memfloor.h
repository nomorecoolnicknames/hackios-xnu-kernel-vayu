/*
 * vayu_memfloor.h -- boot-arg vayu_memfloor=N (MiB), a floor under the per-process jetsam
 * high-water marks of the daemons that install and register programs.
 *
 * launchd and runningboardd hand each daemon its per-process memory limits through posix_spawn
 * attributes taken from the daemon's launchd property list (ActiveSoftMemoryLimit /
 * InactiveSoftMemoryLimit), and a program can lower or raise its own afterwards
 * (MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES). The values in the property lists are tuned for
 * devices of this family; on this port a daemon that touches the whole installation database --
 * lsd (LaunchServices' registration), installd, pkd (PlugInKit), fileproviderd,
 * containermanagerd -- crosses a 16 MB mark while doing it and is killed with
 * JETSAM_REASON_MEMORY_PERPROCESSLIMIT (:5240 of kern_memorystatus.c), over and over. That is why
 * the icons go missing and the extensions are not registered, not why the image is big.
 *
 * So with vayu_memfloor=N set, a limit below N is raised to N for those five daemons and for
 * nothing else:
 *
 *   - raise only         a limit already at or above N is left alone, so nothing that was tuned
 *                        higher is pulled down;
 *   - <= 0 left alone    in this kernel a limit of -1 (or 0 where a zero-sized limit is allowed)
 *                        means "no per-process limit, the system-wide task limit applies", which is
 *                        larger than any floor: writing N over it would be a downgrade;
 *   - exact names        the daemon list is compared with the process's best name (p_name, else
 *                        p_comm), exactly as the vayu_calm27 list next door is, so a program that
 *                        merely starts the same letters is not caught;
 *   - default 0          with the boot-arg absent nothing here runs and every limit is what launchd
 *                        asked for.
 *
 * N is clamped to 32..512 MiB: below 32 the floor does nothing a 6 GB device needs, and above 512
 * five immortal daemons would hold more than the reaper is meant to leave free.
 *
 * The decisions are here, apart from kern_memorystatus.c, so that
 * t1/out/test_f31_blastdoor_memfloor.c runs them on the host: no device, no kernel headers.
 *
 * The file has no kernel dependencies. It needs int32_t/uint32_t and size_t, strcmp() from its
 * includer (kern_memorystatus.c: sys/systm.h and libkern.h; the host test: <stdint.h>, <stddef.h>,
 * <string.h>).
 */
#ifndef _VAYU_MEMFLOOR_H_
#define _VAYU_MEMFLOOR_H_

#define VAYU_MEMFLOOR_BOOTARG   "vayu_memfloor"
#define VAYU_MEMFLOOR_MIN_MB    32
#define VAYU_MEMFLOOR_MAX_MB    512

/* how many pids the one line each are remembered for; a ring, so the 33rd daemon logs again */
#define VAYU_MEMFLOOR_LOGGED    32

/*
 * The boot-arg's value: 0 stays 0 (off), anything else is pulled into 32..512 MiB. A negative value
 * (what PE_parse_boot_argn leaves in a variable it did not fill) is off, not a floor.
 */
static inline int32_t
vayu_memfloor_clamp(int32_t mb)
{
	if (mb <= 0) {
		return 0;
	}
	if (mb < VAYU_MEMFLOOR_MIN_MB) {
		return VAYU_MEMFLOOR_MIN_MB;
	}
	if (mb > VAYU_MEMFLOOR_MAX_MB) {
		return VAYU_MEMFLOOR_MAX_MB;
	}
	return mb;
}

/* 1 when NAME is one of the five daemons the floor is for */
static inline int
vayu_memfloor_named(const char *name)
{
	static const char *const daemons[] = {
		"lsd",                  /* LaunchServices: application and document registration */
		"installd",             /* application installation */
		"pkd",                  /* PlugInKit: extension points and their records */
		"fileproviderd",        /* FileProvider domains */
		"containermanagerd",    /* containers (16 characters: the whole of p_comm) */
	};

	if (name == NULL || name[0] == '\0') {
		return 0;
	}
	for (size_t i = 0; i < sizeof(daemons) / sizeof(daemons[0]); i++) {
		if (strcmp(name, daemons[i]) == 0) {
			return 1;
		}
	}
	return 0;
}

/*
 * Raise *ACTIVE_LIMIT and *INACTIVE_LIMIT to at least FLOOR_MB for the process named NAME, and
 * return 1 when either was raised; return 0 and change nothing otherwise. A limit of <= 0 means
 * "the system-wide task limit applies" and is never touched.
 */
static inline int
vayu_memfloor_apply(const char *name, int32_t floor_mb, int32_t *active_limit, int32_t *inactive_limit)
{
	int raised = 0;

	if (floor_mb <= 0 || active_limit == NULL || inactive_limit == NULL || !vayu_memfloor_named(name)) {
		return 0;
	}
	if (*active_limit > 0 && *active_limit < floor_mb) {
		*active_limit = floor_mb;
		raised = 1;
	}
	if (*inactive_limit > 0 && *inactive_limit < floor_mb) {
		*inactive_limit = floor_mb;
		raised = 1;
	}
	return raised;
}

/*
 * 1 the first time PID is asked about, 0 for every time after it: one line per process, and a
 * process that is respawned (new pid) is named again. Callers hold proc_list_mlock, which is what
 * makes the two statics above safe to touch without a lock of their own.
 */
static inline int
vayu_memfloor_first(int32_t pid)
{
	static int32_t seen[VAYU_MEMFLOOR_LOGGED];
	static unsigned int next;

	if (pid <= 0) {
		return 0;
	}
	for (unsigned int i = 0; i < VAYU_MEMFLOOR_LOGGED; i++) {
		if (seen[i] == pid) {
			return 0;
		}
	}
	seen[next] = pid;
	next = (next + 1) % VAYU_MEMFLOOR_LOGGED;
	return 1;
}

#endif /* _VAYU_MEMFLOOR_H_ */
