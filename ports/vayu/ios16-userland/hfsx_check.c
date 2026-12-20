/*
 * hfsx_check: the data volume's own header and journal, read and checked from the console, and nothing written.
 *
 *   hfsx_check [-q] DEVICE
 *
 * DEVICE is a block device -- the phone's /dev/ufs_var, the same slice of darwin the kernel hands a filesystem
 * (bsd/dev/hakios.ufs.c), or /dev/rvblk0 in QEMU -- or an image of one: a volume made by the port's own var-volume
 * tool, or the disk an hfs_test run leaves behind. It is opened read-only and read with pread(); this program has no
 * write, no ioctl that writes and no mount in it at all, so it can be pointed at a volume a phone is about to boot.
 *
 * The reading is src/hfsx_volume.h, which is also what init checks with before it mounts /private/var on the flash
 * (src/var_hfs.h): one file of code, so the console and the boot cannot disagree about what "sound" means. The
 * kernel makes the same checks of the same bytes once at boot and leaves the verdict in kern.hakios.var_integrity
 * (bsd/dev/hakios.ufs.c, ufs_var_integrity_read; its numbers are the ones below).
 *
 * Exit status, which is what a script tests:
 *   0  sound, and the journal is empty: a mount replays nothing
 *   1  sound, and the journal has transactions: HFS Plus replays them at the mount
 *   2  sound, and the volume is marked INCONSISTENT: only fsck_hfs clears that bit (var_fsck=1, /dev/rufs_var)
 *   3  damaged: a check failed, and each one is said in a line of its own
 *   4  not an HFS Plus or HFSX volume, or its first bytes do not read
 *
 * Needs from its includer: libmini (mini.h) and the -I of this directory.
 */
#include "mini.h"
#include "hfsx_volume.h"

static void
usage(void)
{
	printf("hfsx_check [-q] DEVICE\n"
	    "  DEVICE: a block device (the phone's /dev/ufs_var, QEMU's /dev/rvblk0) or an image of a volume\n"
	    "  -q: only the findings and the verdict\n"
	    "  read-only: this program writes nothing, mounts nothing, and has no option that would\n");
}

static const char *
verdict_name(int verdict)
{
	switch (verdict) {
	case HFSX_CLEAN:
		return "sound, and the journal is empty: a mount replays nothing";
	case HFSX_REPLAY:
		return "sound, and the journal has transactions: the mount replays them";
	case HFSX_INCONSISTENT:
		return "sound, and marked INCONSISTENT: only fsck_hfs clears that bit";
	case HFSX_DAMAGED:
		return "DAMAGED: the header or the journal does not hold together";
	default:
		return "no HFS Plus or HFSX volume there";
	}
}

int
main(int argc, char **argv, char **envp)
{
	const char *path = NULL;
	struct hfsx_volume v;
	struct stat st;
	uint64_t bytes = 0;
	int quiet = 0, fd, verdict;

	(void)envp;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-q") == 0) {
			quiet = 1;
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage();
			return 0;
		} else if (argv[i][0] == '-') {
			printf("hfsx_check: %s: not an option of this program\n", argv[i]);
			usage();
			return 4;
		} else if (path != NULL) {
			printf("hfsx_check: one device at a time, and %s is the second\n", argv[i]);
			return 4;
		} else {
			path = argv[i];
		}
	}
	if (path == NULL) {
		usage();
		return 4;
	}
	fd = open(path, O_RDONLY, 0);
	if (fd < 0) {
		printf("hfsx_check: %s: %s\n", path, strerror(errno));
		return 4;
	}
	/*
	 * A regular file says its own size, and that is what the volume's header is then held against; a block device
	 * does not, so the header's own totalBlocks is the volume there (which is all a mount needs).
	 */
	if (fstat(fd, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG) {
		bytes = (uint64_t)st.st_size;
	}
	verdict = hfsx_volume_read(fd, bytes, &v);
	close(fd);

	if (!quiet) {
		if (bytes != 0) {
			printf("hfsx_check: %s (%s), %llu bytes, opened read-only\n", path,
			    (st.st_mode & S_IFMT) == S_IFBLK ? "a block device" : "an image",
			    (unsigned long long)bytes);
		} else {
			printf("hfsx_check: %s (%s), opened read-only\n", path,
			    (st.st_mode & S_IFMT) == S_IFBLK ? "a block device" : "an image");
		}
	}
	if (verdict == HFSX_NO_VOLUME) {
		if (v.read_error != 0) {
			printf("hfsx_check: %s: its first 4096 bytes do not read: %s\n", path, strerror(v.read_error));
		} else {
			printf("hfsx_check: %s: no HFS Plus or HFSX volume there (signature %04x at byte %u)\n", path,
			    v.signature, HFSX_HEADER_AT);
		}
		printf("hfsx_check: %s\n", verdict_name(verdict));
		return 4;
	}
	if (!quiet) {
		printf("  the volume's header: %s, version %u, %u allocation blocks of %u bytes: %llu MB, %llu MB free, "
		    "%u files in %u folders\n", hfsx_signature_name(v.signature), v.version, v.total_blocks,
		    v.block_size, (unsigned long long)v.volume_mb, (unsigned long long)v.free_mb, v.file_count,
		    v.folder_count);
		printf("  last mounted by \"%c%c%c%c\"; %s%s\n", (v.last_mounted >> 24) & 0xff,
		    (v.last_mounted >> 16) & 0xff, (v.last_mounted >> 8) & 0xff, v.last_mounted & 0xff,
		    (v.attributes & HFSX_ATTR_UNMOUNTED) != 0 ? "the last mount unmounted it (clean)" :
		    "the last mount left it mounted (a hard end: the journal makes it whole)",
		    (v.attributes & HFSX_ATTR_INCONSISTENT) != 0 ? "; the kernel marked it INCONSISTENT" : "");
		printf("  the alternate header 1024 bytes before the volume's end: %s\n",
		    v.alternate_agrees ? "agrees with the primary one" : "does not agree, or does not read");
		if ((v.attributes & HFSX_ATTR_JOURNALED) == 0) {
			printf("  the volume is not journaled: nothing of a crash is replayed at the mount\n");
		} else if (!v.journal_checked) {
			printf("  the journal: its info block or its own header does not read (block %u)\n",
			    v.journal_block);
		} else if (v.journal_start == v.journal_end) {
			printf("  the journal: %llu bytes at byte %llu (flags %u, %s), start %llu = end %llu: empty, "
			    "nothing to replay\n", (unsigned long long)v.journal_size,
			    (unsigned long long)v.journal_offset, v.journal_flags,
			    v.journal_big_endian ? "written big-endian" : "written little-endian",
			    (unsigned long long)v.journal_start, (unsigned long long)v.journal_end);
		} else {
			printf("  the journal: %llu bytes at byte %llu (flags %u, %s), start %llu, end %llu of %llu: "
			    "%llu KB of transactions, which the mount replays\n",
			    (unsigned long long)v.journal_size, (unsigned long long)v.journal_offset, v.journal_flags,
			    v.journal_big_endian ? "written big-endian" : "written little-endian",
			    (unsigned long long)v.journal_start, (unsigned long long)v.journal_end,
			    (unsigned long long)v.journal_size_inside, (unsigned long long)(hfsx_pending(&v) >> 10));
		}
	}
	if (v.findings != 0) {
		printf("  %u of the checks failed:\n", __builtin_popcount(v.findings));
		hfsx_findings_say(&v, path);
	}
	printf("hfsx_check: %s: %s\n", verdict == HFSX_CLEAN || verdict == HFSX_REPLAY ? "PASS" :
	    verdict == HFSX_INCONSISTENT ? "PASS (fsck_hfs is next)" : "FAIL", verdict_name(verdict));
	switch (verdict) {
	case HFSX_CLEAN:
		return 0;
	case HFSX_REPLAY:
		return 1;
	case HFSX_INCONSISTENT:
		return 2;
	case HFSX_DAMAGED:
		return 3;
	default:
		return 4;
	}
}
