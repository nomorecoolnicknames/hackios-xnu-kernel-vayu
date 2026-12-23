/*
 * /private/var as HFS Plus on the phone's flash, for init (src/init.c) and for its test in QEMU (src/hfs_test.c),
 * which is why it is a file of its own: the test runs this code, not a copy of it.
 *
 *   var_hfs=1     /private/var is HFS Plus on /dev/ufs_var -- the slice of darwin that the kernel lets a filesystem
 *                 write (bsd/dev/hakios.ufs.c: ufs_write=1 and ufs_var_first= / ufs_var_blocks=, which the loader
 *                 puts on the command line from darwin's layout) -- instead of a memory filesystem: what iOS writes
 *                 stays, as on an iPhone. var_hfs=NAME: /dev/NAME instead (QEMU's disk, rvblk0). If it does not
 *                 mount, /private/var is a memory filesystem for this boot, as without var_hfs, and with
 *                 var_store=1 the store of the last Shut Down is put back into it as it always was.
 *   var_import=1  a new volume (made empty on the computer: devices/poco-x3-pro/tools/var-volume.sh) gets the newest
 *                 good save of var_store over its skeleton -- the way the data of the memory filesystem's days moves
 *                 onto the flash. Once: the mark says what was done, and a volume once filled is never filled again;
 *                 var_store's slots are left as they are (and with var_hfs asked, var_store never saves again).
 *   var_fsck=1    the volume mended before it is mounted, by iOS's own fsck_hfs on /dev/rufs_var (the kernel makes
 *                 that node with the same argument): when its header says the kernel found it inconsistent, and
 *                 when it does not mount -- then fsck_hfs -fy, and the mount once more.
 *   var_hfs_trace=1  the kernel says each step of the mount (bsd/hfs/hfs_builtin.c) and keeps the lines in
 *                 kern.hakios.hfs_trace; a mount that fails has them said here as well (diagnosis only).
 *   var_hfs_strict=1  a volume asked for that does not mount is the end of the boot: no iOS on a memory filesystem
 *                 that would look like a phone reset to nothing. The kernel's command port (usbnet_cmd=1) and the
 *                 buttons still reach the recovery.
 *   vayu_var_real=1   a dry run of the volume, and no mount at all: its header and its journal are read and checked
 *                 (src/hfsx_volume.h, the same checks the kernel makes at boot, kern.hakios.var_integrity), every
 *                 finding is said, and /private/var stays a memory filesystem for the boot. Nothing on the flash is
 *                 written -- the kernel refuses every write of the slice under this argument (bsd/dev/hakios.ufs.c).
 *   vayu_var_real=2   the mount itself, and only with var_store=1 on the command line (the platform's own switch for
 *                 the data volume); without it, 2 is a dry run as well and says so. And the mount goes ahead only on
 *                 a volume the checks call sound: HFSX_DAMAGED is mounted read-only for the reading, HFSX_INCONSISTENT
 *                 is fsck_hfs's first (var_fsck=1) and then read again. That order is the whole point: a header or a
 *                 journal that does not hold together is how a volume loses its metadata for good, and a mount that
 *                 repairs nothing but writes anyway is how the second boot inherits the first one's damage.
 *                 Without either argument every line below behaves exactly as it did before them.
 *
 * Before the mount the volume's header is read and said: whether the last boot unmounted it (a Shut Down or a
 * restart from iOS: reboot(2) unmounts every filesystem, bsd/kern/kern_shutdown.c) or left it mounted (a hard
 * reset, a hang, the end of a run through the loader), and how much of the journal is still to be replayed. HFS
 * Plus replays it itself at the mount: what a hard reset cut in two is either all there or not at all.
 *
 * A fill is made whole or made again: VAR_FILLING is written before the import and goes when the mark is written,
 * so a volume found with it and without the mark is one whose fill was cut short (a reset in the middle) or failed;
 * it is emptied and filled again from the store, which is still there -- what the boot that failed wrote after it
 * goes with it, so that two generations are never mixed. VAR_FILL_TRIES fills at most; after that the volume is
 * marked as it is and kept.
 *
 * The mark (VAR_MARK) is written when a new volume has been filled, and its being there is what makes every later
 * boot keep the volume as it is: only what one boot can mean (VAR_PER_BOOT, as var_store leaves it out) is emptied,
 * and of the skeleton only what is missing is made. Every boot of the volume counts itself in VAR_BOOTS, written
 * without fsync: that the next boot sees it one higher proves that a write made after the start reached the flash
 * without an unmount. And a process of init's calls sync() every VAR_SYNC_SECONDS for the whole run: this kernel has
 * no periodic sync of its own, and a hard reset (the buttons, a hang, a panic) unmounts nothing. HFS's journal keeps
 * what is on the flash consistent at every moment; this syncer and HFS's own (bsd/hfs/hfs_builtin.c,
 * hfs_is_ejectable) bound how many seconds of writes a hard reset can lose.
 *
 * Needs from its includer: boot_arg(), check(), in_image(), and libmini.
 *
 * From another HakiOS port (MIT, as this file): telegdyd/ios-vayu, branch vayu-dev, commits 274f9827f52f (/private/var on
 * HFS Plus, var_hfs=1) and ec38881a572c (the volume written out within seconds).
 */
#ifndef VAR_HFS_H
#define VAR_HFS_H

#ifndef EEXIST
#define EEXIST 17
#endif
#ifndef EINVAL
#define EINVAL 22
#endif

#define VAR_MARK                "/private/var/.hakios-var-volume"
#define VAR_FILLING             "/private/var/.hakios-var-filling"
#define VAR_BOOTS               "/private/var/.hakios-var-boots"
#define VAR_SYNC_SECONDS        3
#define VAR_FILL_TRIES          3
#define VAR_FSCK                "/System/Library/Filesystems/hfs.fs/fsck_hfs"

#include "hfsx_volume.h"
/* F46_17_UFS_VAR_HARDENING */
#include "vayu_ufs_var_f46_logic.h"
#define VAR_RAMFS_MARKER        "/private/var/.hakios-var-ramfs-fallback"
enum { VAR_IN_MEMORY, VAR_ON_FLASH, VAR_ON_FLASH_NEW };
static int var_volume = VAR_IN_MEMORY;
static int var_hfs_failed;      /* asked for, and it did not mount: /private/var is a memory filesystem this boot */
static long var_boots;
static long var_fill_tries;     /* fills of this volume begun before this boot's (VAR_FILLING) */

/* struct hfs_mount_args as user space passes it (bsd/hfs/hfs_mount.h) */
struct var_hfs_args {
	const char *fspec;
	uint32_t uid, gid;
	uint16_t mask, pad;
	uint32_t encoding;
	int tz[2];
	int flags, journal_tbuffer_size, journal_flags, journal_disable;
};

/* what only the boot that made it can mean: emptied at every boot of the volume (var_store.c leaves it out) */
static const char *const VAR_PER_BOOT[] = { "/private/var/tmp", "/private/var/run", "/private/var/vm" };

/*
 * What is in a directory, gone; the directory stays. Links are removed, not followed. A directory is read from its
 * start again after every bufferful removed (a removal moves what follows it), until a reading removes nothing.
 */
static int
var_empty_tree(const char *path, int depth)
{
	char buf[2048], child[512];
	struct stat st;
	int ok = 1;

	if (depth > 32) {
		return 0;
	}
	for (;;) {
		off_t position = 0;
		ssize_t n;
		int removed = 0, fd = open(path, O_RDONLY | O_DIRECTORY, 0);

		if (fd < 0) {
			return ok;
		}
		n = getdirentries(fd, buf, sizeof(buf), &position);
		close(fd);
		for (ssize_t at = 0; at < n;) {
			struct dirent *de = (struct dirent *)(void *)(buf + at);
			const char *name = de->d_name;

			if (de->d_reclen == 0) {
				break;
			}
			at += de->d_reclen;
			if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strlen(path) + strlen(name) + 2 > sizeof(child)) {
				continue;
			}
			strcpy(child, path);
			strcpy(child + strlen(child), "/");
			strcpy(child + strlen(child), name);
			if (lstat(child, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR ?
			    var_empty_tree(child, depth + 1) && rmdir(child) == 0 : unlink(child) == 0) {
				removed++;
			} else {
				ok = 0;
			}
		}
		if (removed == 0) {
			return ok;
		}
	}
}

/* One byte of lastMountedVersion as a character, or '?' where a volume carries something that is not one. */
static char
var_hfs_char(uint32_t version, int shift)
{
	uint8_t c = (uint8_t)(version >> shift);

	return c >= 32 && c < 127 ? (char)c : '?';
}

static long
var_read_number(const char *path)
{
	char text[32];
	long value = 0;
	ssize_t n;
	int fd = open(path, O_RDONLY, 0);

	if (fd < 0) {
		return -1;
	}
	n = read(fd, text, sizeof(text) - 1);
	close(fd);
	text[n > 0 ? n : 0] = 0;
	for (char *p = text; *p >= '0' && *p <= '9'; p++) {
		value = value * 10 + (*p - '0');
	}
	return value;
}

/* PATH: "WHAT" and a number, or "filled with WHAT" (the mark), fsynced */
static void
var_write_line(const char *path, const char *what, long number)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd >= 0) {
		if (number >= 0) {
			dprintf(fd, "%ld\n", number);
		} else {
			dprintf(fd, "filled with %s\n", what);
		}
		fsync(fd);
		close(fd);
	}
}

/*
 * The volume's header and its journal, read before the mount and said (src/hfsx_volume.h is the reading, and the
 * console checker of the same volume and of an image in QEMU, bin/hfsx_check). 1: it is HFS Plus and the kernel did
 * not mark it inconsistent; 2: inconsistent; 0: no HFS Plus there (or unreadable).
 */
static int
var_hfs_header(const char *dev)
{
	struct hfsx_volume v;
	int fd = open(dev, O_RDONLY, 0), verdict, result = 1;

	if (fd < 0) {
		printf("  %s: its header does not read: %s\n", dev, strerror(errno));
		return 0;
	}
	verdict = hfsx_volume_read(fd, 0, &v);
	close(fd);
	if (verdict == HFSX_NO_VOLUME) {
		if (v.read_error != 0) {
			printf("  %s: its header does not read: %s\n", dev, strerror(v.read_error));
			return 0;
		}
		printf("  %s: no HFS Plus volume there (signature %04x): not written yet? (var-volume.sh, darwin-install.sh var)\n",
		    dev, v.signature);
		return 0;
	}
	result = verdict == HFSX_INCONSISTENT ? 2 : 1;
	printf("  the volume's header: %s, %u MB of %u MB free, last mounted by \"%c%c%c%c\"; %s%s\n",
	    hfsx_signature_name(v.signature), (unsigned)v.free_mb, (unsigned)v.volume_mb,
	    var_hfs_char(v.last_mounted, 24), var_hfs_char(v.last_mounted, 16),
	    var_hfs_char(v.last_mounted, 8), var_hfs_char(v.last_mounted, 0),
	    (v.attributes & HFSX_ATTR_UNMOUNTED) != 0 ? "the last boot unmounted it (clean)" :
	    "the last boot left it mounted (a hard end: the journal makes it whole)",
	    result == 2 ? "; the kernel found it INCONSISTENT" : "");
	if (v.journal_checked) {
		if (v.journal_magic != HFSX_JOURNAL_MAGIC && !v.journal_big_endian) {
			printf("  the journal's header: not a journal (%08x)\n", v.journal_magic);
		} else if (v.journal_start == v.journal_end) {
			printf("  the journal: empty, nothing to replay (%llu KB)\n",
			    (unsigned long long)(v.journal_size_inside >> 10));
		} else {
			printf("  the journal: %llu KB of transactions to replay at the mount\n",
			    (unsigned long long)(hfsx_pending(&v) >> 10));
		}
	}
	if (v.findings != 0) {
		hfsx_findings_say(&v, dev);
	}
	return result;
}

/* The kernel's counters of the storage (bsd/dev/hakios.ufs.c), for what a mount that failed did to it */
static const char *const VAR_COUNTERS[] = { "ufs_requests", "ufs_errors", "ufs_writes", "ufs_write_errors",
	                                    "ufs_write_refused", "ufs_var_writes", "ufs_var_patched" };
static uint64_t var_counted[sizeof(VAR_COUNTERS) / sizeof(VAR_COUNTERS[0])];

static void
var_count(int say)
{
	for (unsigned i = 0; i < sizeof(VAR_COUNTERS) / sizeof(VAR_COUNTERS[0]); i++) {
		char name[48];
		uint64_t now = 0;
		size_t len = sizeof(now);

		strcpy(name, "kern.hakios.");
		strcpy(name + 12, VAR_COUNTERS[i]);
		if (sysctlbyname(name, &now, &len, NULL, 0) != 0) {
			now = 0;
		}
		if (say && now != var_counted[i]) {
			printf("  the storage during the mount: %s +%llu\n", VAR_COUNTERS[i],
			    (unsigned long long)(now - var_counted[i]));
		}
		var_counted[i] = now;
	}
}

/*
 * A mount that failed (diagnosis only, nothing written): with var_hfs_trace=1 the kernel's own steps of it; the kernel's counters of the storage across it -- an
 * error or a refusal of the loader's says the I/O failed, none says HFS itself refused -- and the same volume
 * mounted read-only and given back: if that mounts, what failed was a write.
 */
static void
var_hfs_why(struct var_hfs_args *args)
{
	static char trace[4100];
	size_t len = sizeof(trace) - 1;

	var_count(1);
	/* var_hfs_trace=1: the kernel's own account of the mount (bsd/hfs/hfs_builtin.c, kern.hakios.hfs_trace) */
	if (sysctlbyname("kern.hakios.hfs_trace", trace, &len, NULL, 0) == 0 && len > 0) {
		trace[len < sizeof(trace) ? len : sizeof(trace) - 1] = 0;
		for (char *line = trace; *line;) {
			char *end = strchr(line, '\n');

			if (end != NULL) {
				*end = 0;
			}
			printf("  kernel: %s\n", line);
			if (end == NULL) {
				break;
			}
			line = end + 1;
		}
	} else if (boot_arg("var_hfs_trace") != NULL) {
		printf("  kern.hakios.hfs_trace: %s (%lu)\n", strerror(errno), (unsigned long)len);
	}
	if (mount("hfs", "/private/var", MNT_RDONLY, args) == 0) {
		printf("  read-only it mounts (so a write failed): given back for now\n");
		unmount("/private/var", 0);
	} else {
		printf("  read-only it does not mount either: %s\n", strerror(errno));
	}
	var_count(1);
}

/* bsd/sys/mount.h: MNT_FORCE, which libmini does not carry (nothing it had needed it before this file) */
#ifndef MNT_FORCE
#define MNT_FORCE 0x00080000
#endif

/*
 * vayu_hfs_clean_unmount=1 (default 0: not one line below runs, and every path here behaves as it did): the volume
 * left clean at the end of the boot as well as at its start, which is what the port's own crash history asks for.
 * An archive is not a volume, and a volume the last boot left mounted (a hard reset, a panic, a loader that cut the
 * boot short) is one whose journal HFS replays from the middle of a transaction -- the state that lost /private/var
 * its metadata on 23.11 and sent mobileactivationd to an archived data ark. Three things, all of them this file's:
 *
 *   before the mount   a volume marked mounted (kHFSVolumeUnmountedMask clear) whose journal is empty is marked
 *                      clean in its volume header and in the header HFS keeps 1024 bytes before the end of the
 *                      volume, and read back. Nothing else of the volume is written. A journal with transactions in
 *                      it is left alone: HFS's replay at the mount is what makes that whole.
 *   the fsck           fsck_hfs -fy runs on a volume whose header carries kHFSVolumeInconsistentMask even when
 *                      var_fsck is not given: that bit is fsck's to clear, the kernel refuses a read-write mount of a
 *                      non-root volume that carries it (bsd/hfs/hfs_vfsops.c), and without a fsck to clear it
 *                      /private/var went to a memory filesystem (notes/PHONE-RUNS.md, 23.11).
 *   the end of the run the kernel asks for the unmount and waits (bsd/dev/hakios.ufs.c, kern.hakios.var_unmount), a
 *                      process of init's unmounts /private/var -- twice without force, then with MNT_FORCE -- and
 *                      the halt unmounts it before reboot(RB_HALT). An unmounted volume writes kHFSVolumeUnmountedMask
 *                      into its header and closes its journal, so the next boot has nothing to replay.
 *
 * A dry run (vayu_var_real=1) marks nothing: the read-only path returns before any of this.
 */
static int var_hfs_clean_asked(void);
static void var_hfs_clean_before_mount(const char *dev);
static void var_hfs_clean_keep(void);
static void var_hfs_clean_shutdown(void);

static int
var_hfs_clean_asked(void)
{
	static int asked = -1;

	if (asked < 0) {
		const char *value = boot_arg("vayu_hfs_clean_unmount");

		asked = value != NULL && strcmp(value, "1") == 0;
	}
	return asked;
}

/* var_fsck=1: iOS's own fsck_hfs, mending the volume through /dev/rufs_var. Its exit status, or -1. */
static int var_hfs_run(char *const argv[]);

static int
var_hfs_fsck(const char *name, const char *why)
{
	const char *fsck = boot_arg("var_fsck");
	int asked = fsck != NULL && strcmp(fsck, "1") == 0;
	char raw[64];
	struct stat st;
	int status;

	/* vayu_hfs_clean_unmount=1 asks for it as well: the bit it clears is the one a read-write mount is refused on */
	if (!asked && !var_hfs_clean_asked()) {
		return -1;
	}
	if (stat(VAR_FSCK, &st) != 0) {
		printf("  %s, and there is no %s to mend it with\n", why, VAR_FSCK);
		return -1;
	}
	strcpy(raw, "/dev/r");
	strcpy(raw + 6, name);         /* ufs_var: /dev/rufs_var */
	printf("  %s: fsck_hfs -fy %s (%s)\n", why, raw, asked ? "var_fsck=1" : "vayu_hfs_clean_unmount=1");
	{
		char *argv[] = { (char *)VAR_FSCK, (char *)"-fy", raw, NULL };

		status = var_hfs_run(argv);
	}
	printf("  fsck_hfs: %s (%d)\n", status == 0 ? "the volume is whole, or mended" : "it could not mend it", status);
	{
		/* F46_17_UFS_VAR_HARDENING: opt-in vayu_var_fsck_r=1 (default 0) bounded Catalog B-tree rebuild */
		static uint32_t f46_rebuilds_done = 0U;
		const char *fsck_r_arg = boot_arg("vayu_var_fsck_r");
		bool fsck_r_on = (fsck_r_arg != NULL && strcmp(fsck_r_arg, "1") == 0);
		vayu_f46_fsck_action_t act = vayu_f46_fsck_decide(fsck_r_on, VAYU_FSCK_STAGE_FY, status, f46_rebuilds_done);

		if (act == VAYU_FSCK_ACT_RUN_REBUILD) {
			char *r_argv[] = { (char *)VAR_FSCK, (char *)"-f", (char *)"-r", (char *)"-y", raw, NULL };
			int r_status;

			f46_rebuilds_done++;
			printf("  vayu_var_fsck_r=1: fsck_hfs -fy returned %d; attempting bounded Catalog B-tree rebuild (-f -r -y %s)\n",
			    status, raw);
			r_status = var_hfs_run(r_argv);
			printf("  vayu_var_fsck_r=1: rebuild exited %d\n", r_status);
			act = vayu_f46_fsck_decide(fsck_r_on, VAYU_FSCK_STAGE_REBUILD, r_status, f46_rebuilds_done);
			if (act == VAYU_FSCK_ACT_RUN_VERIFY_N) {
				char *v_argv[] = { (char *)VAR_FSCK, (char *)"-fn", raw, NULL };
				int v_status = var_hfs_run(v_argv);

				printf("  vayu_var_fsck_r=1: post-rebuild verify (-fn %s) exited %d\n", raw, v_status);
				act = vayu_f46_fsck_decide(fsck_r_on, VAYU_FSCK_STAGE_VERIFY_N, v_status, f46_rebuilds_done);
				status = (act == VAYU_FSCK_ACT_MOUNT_RW) ? 0 : (v_status != 0 ? v_status : 8);
			} else {
				status = r_status != 0 ? r_status : 8;
			}
		}
	}
	return status;
}

/* vayu_var_real=, 0 when it is not on the command line: what the file's header says of 1 and 2. */
static int
var_hfs_real(void)
{
	const char *asked = boot_arg("vayu_var_real");
	long value = asked == NULL ? 0 : var_read_number(asked);

	return value <= 0 ? 0 : value >= 2 ? 2 : 1;
}

/* var_store=1: the platform's own switch for the data volume, which vayu_var_real=2 needs as well. */
static int
var_hfs_store_asked(void)
{
	const char *store = boot_arg("var_store");

	return store != NULL && strcmp(store, "1") == 0;
}

/* The verdict the kernel reached on the volume at boot (bsd/dev/hakios.ufs.c), or 0 when it was not asked. */
static int
var_hfs_kernel_verdict(void)
{
	int verdict = 0;
	size_t len = sizeof(verdict);

	if (sysctlbyname("kern.hakios.var_integrity", &verdict, &len, NULL, 0) != 0 || len != sizeof(verdict)) {
		return 0;
	}
	return verdict;
}

/* What the kernel's verdict means, in the words of src/hfsx_volume.h (its numbers are the same ones). */
static const char *
var_hfs_verdict_say(int verdict)
{
	switch (verdict) {
	case 2:
		return "sound, nothing in the journal to replay";
	case 3:
		return "sound, and the journal has transactions the mount replays";
	case 4:
		return "sound, and the kernel marked it INCONSISTENT (fsck_hfs clears that)";
	case 5:
		return "DAMAGED: its header or its journal does not hold together";
	case 1:
		return "no HFS Plus volume there";
	default:
		return "not looked at";
	}
}

/*
 * vayu_var_real=: a dry run, or a mount the checks have allowed. 1: mount it. -1: read it and give it back, and
 * nothing of it is written. 0: do not touch it at all, and /private/var is a memory filesystem for this boot, as it
 * is after a mount that failed.
 */
static int
var_hfs_real_allows(const char *dev, const char *name)
{
	int real = var_hfs_real(), verdict;

	if (real == 0) {
		return 1;                       /* not asked: exactly as before this argument existed */
	}
	verdict = var_hfs_kernel_verdict();
	printf("  vayu_var_real=%d: the kernel's reading of %s at boot: %s (%d)\n", real, dev,
	    var_hfs_verdict_say(verdict), verdict);
	if (verdict == 5 || verdict == 1) {
		printf("  %s: %s: read only at the most, and never mounted read-write (vayu_var_real=%d)\n", dev,
		    verdict == 1 ? "there is no volume to mount" : "what is on the flash does not hold together", real);
		if (verdict == 1) {
			return 0;
		}
		return -1;                      /* 5: the caller mounts it read-only for the reading, and nothing else */
	}
	if (real == 1 || !var_hfs_store_asked()) {
		printf("  vayu_var_real=%d%s: a dry run: %s is read and checked, and /private/var stays a memory "
		    "filesystem for this boot; nothing on the flash is written\n", real,
		    real == 2 ? ", without var_store=1" : "", dev);
		return 0;
	}
	if (verdict == 4) {
		/* the one state where a mount would write onto damage only fsck_hfs can repair: it goes first */
		if (var_hfs_fsck(name, "the kernel marked the volume inconsistent") < 0 ||
		    var_hfs_header(dev) == 2) {
			printf("  %s: still inconsistent after fsck_hfs: mounted read-only for the reading, and nothing of it "
			    "is written (vayu_var_real=2)\n", dev);
			return -1;
		}
	}
	printf("  vayu_var_real=2 with var_store=1, and the checks hold: %s may be mounted read-write\n", dev);
	return 1;
}

/*
 * var_hfs=...: the volume on /private/var, and what it is (var_volume). Nothing asked, or no volume: VAR_IN_MEMORY,
 * and the caller mounts its memory filesystem as ever.
 */
static int
var_hfs_mount(void)
{
	const char *asked = boot_arg("var_hfs");
	char dev[64], type[20];
	struct var_hfs_args args;
	int allows;
	struct stat st;

	type[0] = 0;
	if (asked == NULL || strcmp(asked, "0") == 0 || strlen(asked) > 40 || strchr(asked, '/') != NULL) {
		return var_volume;
	}
	strcpy(dev, "/dev/");
	strcpy(dev + 5, strcmp(asked, "1") == 0 ? "ufs_var" : asked);
	memset(&args, 0, sizeof(args));
	args.fspec = dev;
	/*
	 * vayu_var_real=: a dry run (0 back), or a mount the checks refused (-1: read it and give it back) -- neither of
	 * the two is a mount that failed, so var_hfs_failed stays as it is and var_hfs_strict=1 does not hold the boot.
	 */
	allows = var_hfs_real_allows(dev, dev + 5);
	if (allows == 0) {
		return var_volume;
	}
	if (allows < 0) {
		if (mount("hfs", "/private/var", MNT_RDONLY, &args) == 0) {
			printf("  %s: mounted read-only for the reading, and given back: nothing of it is written\n", dev);
			unmount("/private/var", 0);
		}
		return var_volume;
	}
	if (var_hfs_clean_asked()) {
		var_hfs_clean_before_mount(dev);
	}
	var_hfs_failed = 1;
	if (var_hfs_header(dev) == 2) {
		var_hfs_fsck(dev + 5, "the kernel marked the volume inconsistent");
	}
	var_count(0);
	if (mount("hfs", "/private/var", 0, &args) != 0) {
		int error = errno;

		printf("  HFS Plus on %s: the mount failed: %s (%d)\n", dev, strerror(error), error);
		var_hfs_why(&args);

		if (var_hfs_fsck(dev + 5, "the volume does not mount") < 0 || mount("hfs", "/private/var", 0, &args) != 0) {
			const char *store = boot_arg("var_store");

			printf("  HFS Plus on %s: %s: a memory filesystem instead, for this boot only%s\n", dev, strerror(error),
			    store != NULL && strcmp(store, "1") == 0 ? " (var_store's newest save read into it, and never saved)" : "");
			printf("  [WARN][F46-17] /private/var FELL BACK TO EPHEMERAL RAMFS -- WRITES WILL NOT PERSIST ACROSS REBOOTS!\n");
			return var_volume;
		}
	}
	if (fs_type("/private/var", type, sizeof(type)) != 0 || strcmp(type, "hfs") != 0) {
		printf("  %s mounted, but /private/var is not HFS Plus after it (%s)\n", dev, type);
		return var_volume;
	}
	var_hfs_failed = 0;
	var_volume = stat(VAR_MARK, &st) == 0 ? VAR_ON_FLASH : VAR_ON_FLASH_NEW;
	var_fill_tries = var_volume == VAR_ON_FLASH_NEW ? var_read_number(VAR_FILLING) : -1;
	printf("  /private/var: HFS Plus on %s, %s\n", dev,
	    var_volume == VAR_ON_FLASH ? "as the last boot left it" :
	    var_fill_tries < 0 ? "new: it is filled now, once" :
	    "its fill was cut short or failed: it is emptied and filled again");
	if (var_fill_tries >= 0) {
		/* (the journal's own files and HFS's private directories stay: they are not to be removed) */
		var_empty_tree("/private/var", 0);
		printf("  the volume emptied after %ld fill%s that did not finish\n", var_fill_tries,
		    var_fill_tries == 1 ? "" : "s");
	}
	if (var_volume == VAR_ON_FLASH) {
		for (unsigned i = 0; i < sizeof(VAR_PER_BOOT) / sizeof(VAR_PER_BOOT[0]); i++) {
			if (!var_empty_tree(VAR_PER_BOOT[i], 0)) {
				printf("  %s: not all of it could be removed\n", VAR_PER_BOOT[i]);
			}
		}
		/* the package prefix is grafted anew only when the boot image carries /jb or /private/preboot/jb;
		 * otherwise keep the persistent rootless prefix installed on flash (/private/var/jb). */
		if (((stat("/jb", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR) ||
		     (stat("/private/preboot/jb", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR)) &&
		    lstat("/private/var/jb", &st) == 0) {
			if ((st.st_mode & S_IFMT) == S_IFDIR) {
				var_empty_tree("/private/var/jb", 0);
				rmdir("/private/var/jb");
			} else {
				unlink("/private/var/jb");
			}
		}
	}
	return var_volume;
}

/* A program of this image's, waited for: its exit status, or -1 if it did not run to an end. */
static int
var_hfs_run(char *const argv[])
{
	int status = 0;
	pid_t pid = fork();

	if (pid == 0) {
		execve(argv[0], argv, environ);
		printf("  %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	if (pid < 0 || wait4(pid, &status, 0, NULL) != pid || !WIFEXITED(status)) {
		return -1;
	}
	return WEXITSTATUS(status);
}

/*
 * A new volume, its skeleton made: with var_import=1 the last var_store save over it (var_store import), and then
 * the mark, which says what went in. The fill is begun by writing VAR_FILLING (the fills begun so far) and ended by
 * the mark and its removal; an import that failed leaves the volume unmarked, and the next boot empties it and fills
 * it again (var_hfs_mount), VAR_FILL_TRIES times at most. "No save" and "no save that checks out" are not failures:
 * there is nothing to bring, and the volume is marked with the skeleton alone.
 */
static void
var_hfs_fill(void)
{
	const char *import = boot_arg("var_import");
	const char *what = "the skeleton";
	long tries = var_fill_tries < 0 ? 1 : var_fill_tries + 1;
	struct stat st;
	int done = 1, failed = 0;

	if (var_volume != VAR_ON_FLASH_NEW) {
		return;
	}
	if (import != NULL && strcmp(import, "1") == 0) {
		char *argv[] = { (char *)in_image("/bin/var_store"), (char *)"import", NULL };
		int status;

		printf("\n-- the data volume of the memory filesystem's days, onto the flash (var_import=1, fill %ld of at most %d) --\n",
		    tries, VAR_FILL_TRIES);
		var_write_line(VAR_FILLING, NULL, tries);
		sync();
		status = var_hfs_run(argv);
		what = status == 0 ? "the skeleton and var_store's newest save" :
		    status == 3 ? "the skeleton; var_store had no save" :
		    status == 4 ? "the skeleton; NOTHING of var_store's saves checked out" :
		    "the skeleton; var_store import FAILED";
		failed = !(status == 0 || status == 3 || status == 4);
		done = !failed || tries >= VAR_FILL_TRIES;
		check(status == 0 || status == 3, "var_store's newest save onto the volume on the flash");
	}
	if (!done) {
		sync();
		printf("  the volume on the flash: NOT marked (%s): the next boot empties it and fills it again (fill %ld of %d)\n",
		    what, tries, VAR_FILL_TRIES);
		return;
	}
	var_write_line(VAR_MARK, what, -1);
	if (stat(VAR_MARK, &st) == 0) {
		unlink(VAR_FILLING);
	}
	printf("  the volume on the flash: filled with %s%s\n", what,
	    failed ? ", given up after the last fill: kept as it is" : "");
	check(stat(VAR_MARK, &st) == 0, "mark the data volume as filled");
	sync();
}

/* Every boot of the volume: its count, and the syncer. */
static void
var_hfs_keep(void)
{
	int fd;
	pid_t pid;

	if (var_volume == VAR_IN_MEMORY) {
		return;
	}
	var_boots = var_read_number(VAR_BOOTS);
	var_boots = var_boots < 0 ? 1 : var_boots + 1;
	fd = open(VAR_BOOTS, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		dprintf(fd, "%ld\n", var_boots);
		close(fd);
	}
	printf("  the data volume on the flash: boot %ld of it\n", var_boots);
	pid = fork();
	if (pid == 0) {
		for (;;) {
			usleep(VAR_SYNC_SECONDS * 1000000);
			sync();
		}
	}
	check(pid > 0, "the data volume's syncer (sync() every few seconds)");
}

/*
 * vayu_hfs_clean_unmount=1: the volume's own header, marked clean before the mount -- but only a volume whose last
 * boot left it mounted and whose journal has nothing left to replay. The primary header is at byte 1024 (512 bytes,
 * big-endian, attributes at +4: bsd/hfs/hfs_format.h), the copy HFS flushes last 1024 bytes before the end of the
 * volume (bsd/hfs/hfs_vfsops.c, hfs_flushvolumeheader); both say the same of the volume, so both are marked and the
 * primary one is read back. Nothing else is written: not a fork, not the journal, not a block.
 */
static int
var_hfs_mark_clean(const char *dev, const struct hfsx_volume *v)
{
	uint8_t header[512], alternate[512], again[512];
	uint32_t attributes;
	off_t alt;
	int fd, done = 1;

	if (v->block_size == 0 || v->total_blocks == 0) {
		return 0;
	}
	alt = (off_t)((uint64_t)v->block_size * v->total_blocks) - 1024;
	fd = open(dev, O_RDWR, 0);
	if (fd < 0) {
		printf("  %s: not opened for the clean mark: %s\n", dev, strerror(errno));
		return 0;
	}
	if (pread(fd, header, sizeof(header), 1024) != (ssize_t)sizeof(header)) {
		printf("  %s: the volume header does not read for the clean mark: %s\n", dev, strerror(errno));
		close(fd);
		return 0;
	}
	attributes = hfsx_be32(header + 4);
	if ((attributes & HFSX_ATTR_UNMOUNTED) != 0) {
		close(fd);
		return 1;                       /* clean already: what the last boot did, this file need not */
	}
	if ((attributes & HFSX_ATTR_INCONSISTENT) != 0) {
		close(fd);
		return 0;                       /* inconsistent: fsck_hfs's bit to clear, and it is not cleared here */
	}
	attributes |= HFSX_ATTR_UNMOUNTED;
	header[4] = (uint8_t)(attributes >> 24);
	header[5] = (uint8_t)(attributes >> 16);
	header[6] = (uint8_t)(attributes >> 8);
	header[7] = (uint8_t)attributes;
	if (alt > 2048 && alt % 512 == 0 && pread(fd, alternate, sizeof(alternate), alt) == (ssize_t)sizeof(alternate) &&
	    hfsx_be16(alternate) == v->signature) {
		uint32_t twin = hfsx_be32(alternate + 4) | HFSX_ATTR_UNMOUNTED;

		alternate[4] = (uint8_t)(twin >> 24);
		alternate[5] = (uint8_t)(twin >> 16);
		alternate[6] = (uint8_t)(twin >> 8);
		alternate[7] = (uint8_t)twin;
		if (pwrite(fd, alternate, sizeof(alternate), alt) != (ssize_t)sizeof(alternate)) {
			printf("  %s: the header before the end of the volume: %s\n", dev, strerror(errno));
			done = 0;
		}
	}
	if (pwrite(fd, header, sizeof(header), 1024) != (ssize_t)sizeof(header)) {
		printf("  %s: the clean mark: %s\n", dev, strerror(errno));
		close(fd);
		return 0;
	}
	if (pread(fd, again, sizeof(again), 1024) != (ssize_t)sizeof(again) || (hfsx_be32(again + 4) & HFSX_ATTR_UNMOUNTED) == 0) {
		printf("  %s: the clean mark did not read back as written\n", dev);
		done = 0;
	}
	close(fd);
	return done;
}

static void
var_hfs_clean_before_mount(const char *dev)
{
	struct hfsx_volume v;
	uint64_t pending;
	int fd, verdict;

	fd = open(dev, O_RDONLY, 0);
	if (fd < 0) {
		printf("  vayu_hfs_clean_unmount=1: %s: %s: nothing marked\n", dev, strerror(errno));
		return;
	}
	verdict = hfsx_volume_read(fd, 0, &v);
	close(fd);
	if (verdict == HFSX_NO_VOLUME || verdict == HFSX_DAMAGED) {
		printf("  vayu_hfs_clean_unmount=1: %s: %s: nothing marked (fsck_hfs is what may repair it)\n", dev,
		    verdict == HFSX_NO_VOLUME ? "no HFS Plus volume there" : "its header does not hold together");
		return;
	}
	if (verdict == HFSX_INCONSISTENT) {
		printf("  vayu_hfs_clean_unmount=1: %s: the kernel marked it inconsistent: not marked clean here, "
		    "fsck_hfs runs below\n", dev);
		return;
	}
	if ((v.attributes & HFSX_ATTR_UNMOUNTED) != 0) {
		printf("  vayu_hfs_clean_unmount=1: the last boot unmounted it: nothing to mark\n");
		return;
	}
	if (!v.journal_checked) {
		printf("  vayu_hfs_clean_unmount=1: %s: marked mounted, and its journal cannot be read: left as it is\n", dev);
		return;
	}
	pending = hfsx_pending(&v);
	if (pending != 0) {
		printf("  vayu_hfs_clean_unmount=1: %llu KB of transactions wait in the journal: HFS replays them at the "
		    "mount, and nothing of the volume is touched here\n", (unsigned long long)(pending >> 10));
		return;
	}
	if (var_hfs_mark_clean(dev, &v)) {
		printf("  vayu_hfs_clean_unmount=1: the last boot left the volume mounted and its journal empty: marked "
		    "clean, so the mount replays nothing\n");
	} else {
		printf("  vayu_hfs_clean_unmount=1: %s: not marked clean: the mount goes ahead as it always did\n", dev);
	}
}

/*
 * A sysctl of the kernel's read as the state of a handshake, or written as one: kern.hakios.var_unmount (the
 * question, and the answer) and kern.hakios.var_unmount_error (the errno a cleaner could not get past), both
 * bsd/dev/hakios.ufs.c. -1 where it does not read.
 */
static int
var_hfs_handshake(const char *name, int value, int write)
{
	if (write) {
		return sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0;
	}
	{
		int state = 0;
		size_t len = sizeof(state);

		if (sysctlbyname(name, &state, &len, NULL, 0) != 0) {
			return -1;
		}
		return state;
	}
}

/*
 * vayu_hfs_clean_unmount=1, the end of the run: the kernel asks for the unmount of /private/var and waits for the
 * answer (hakios.ufs.c: kern.hakios.var_unmount). A volume is unmounted by a process, and this one is alive at that
 * moment. Twice without force first, so a program still holding a file closes it and the unmount that follows is a
 * whole one: HFS flushes what it has in memory, closes its journal and writes kHFSVolumeUnmountedMask. Then
 * MNT_FORCE, because the end of a run is not the place for a volume to stay marked mounted over a daemon being torn
 * down. 3 is the answer the kernel takes as "unmounted"; 4 with the errno is "it could not".
 */
static void
var_hfs_clean_keep(void)
{
	pid_t pid;

	if (var_volume == VAR_IN_MEMORY || !var_hfs_clean_asked()) {
		return;
	}
	pid = fork();
	if (pid != 0) {
		check(pid > 0, "the data volume's cleaner (the volume unmounted before the run goes back)");
		return;
	}
	if (!var_hfs_handshake("kern.hakios.var_unmount", 1, 1)) {
		printf("  the data volume's cleaner: kern.hakios.var_unmount: %s (the kernel does not take one: the "
		    "volume is left as the run leaves it)\n", strerror(errno));
		_exit(1);
	}
	for (;;) {
		int error, pass;

		usleep(100000);
		if (var_hfs_handshake("kern.hakios.var_unmount", 0, 0) != 2) {
			continue;               /* not asked yet, or the answer has gone */
		}
		printf("  the data volume: the kernel asks for the unmount (the run is ending)\n");
		sync();
		error = 0;
		for (pass = 0; pass < 3; pass++) {
			if (pass == 2) {
				printf("  /private/var: a program still has it open; unmounting with MNT_FORCE\n");
			}
			if (unmount("/private/var", pass == 2 ? MNT_FORCE : 0) == 0) {
				error = 0;
				break;
			}
			error = errno;
			if (error == EINVAL) {
				printf("  /private/var: not a mount point any more: nothing to unmount\n");
				error = 0;
				break;
			}
			usleep(200000);
		}
		if (error == 0) {
			printf("  /private/var: unmounted; its header says so, and the next boot mounts it clean\n");
			var_hfs_handshake("kern.hakios.var_unmount", 3, 1);
		} else {
			printf("  /private/var: not unmounted: %s\n", strerror(error));
			var_hfs_handshake("kern.hakios.var_unmount_error", error, 1);
			var_hfs_handshake("kern.hakios.var_unmount", 4, 1);
		}
	}
}

/*
 * The halt (init.c, reboot(RB_HALT)): the kernel unmounts every filesystem on its way down, this volume among them;
 * with this argument it is unmounted here first, so that a halt whose own unmount is cut short still leaves a
 * volume whose header says it was unmounted cleanly.
 */
static void
var_hfs_clean_shutdown(void)
{
	int error;

	if (var_volume == VAR_IN_MEMORY || !var_hfs_clean_asked()) {
		return;
	}
	printf("\n-- the data volume: unmounted before the halt --\n");
	sync();
	error = unmount("/private/var", 0);
	if (error != 0) {
		printf("  /private/var: unmount: %s; with MNT_FORCE\n", strerror(errno));
		error = unmount("/private/var", MNT_FORCE);
	}
	printf("  /private/var: %s\n", error == 0 ?
	    "unmounted: the volume's header says so at the next boot" :
	    "not unmounted: the kernel's own unmount on the way down is what is left");
}

#endif /* VAR_HFS_H */
