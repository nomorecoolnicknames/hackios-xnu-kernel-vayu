/*
 * The data volume's own header and journal, read and checked, in user space: one reading of the format for init's
 * mount of /private/var on the flash (src/var_hfs.h) and for the console checker of the same volume or of an image
 * in QEMU (src/hfsx_check.c). Dry run by construction: this file opens nothing and writes nothing -- it is given a
 * file descriptor that is already open, and every read is a pread() of it.
 *
 * The format (bsd/hfs/hfs_format.h, bsd/hfs/hfs_journal.h; the kernel reads the same bytes in its own way,
 * bsd/dev/hakios.ufs.c, ufs_var_integrity_read):
 *
 *   HFSPlusVolumeHeader  at byte 1024 of the volume, 512 bytes, big-endian: signature +0 (0x482b HFS Plus,
 *                        0x4858 HFSX), version +2, attributes +4 (bit 8: unmounted, bit 13: journaled,
 *                        bit 14: inconsistent), lastMountedVersion +8, journalInfoBlock +12, fileCount +32,
 *                        folderCount +36, blockSize +40, totalBlocks +44, freeBlocks +48, five forks of 80 bytes
 *                        each from +112 (allocation, extents, catalog, attributes, startup)
 *   its alternate copy    1024 bytes before the end of the volume, and it has to say the same of the volume
 *   JournalInfoBlock     at journalInfoBlock * blockSize: flags +0 (bit 0: the journal is in this volume),
 *                        offset +36, size +44
 *   journal_header       at the journal's own offset: magic +0 (0x4a4e4c78 'JNLx'), start +8, end +16, size +24,
 *                        in the byte order of whoever last wrote it -- this port's HFS writes it native (little
 *                        on arm64), a volume made by a computer's mkfs may have it big-endian
 *
 * What a crash leaves behind, and what each verdict means:
 *
 *   HFSX_CLEAN         the header holds together and the journal is empty: the mount replays nothing.
 *   HFSX_REPLAY        the header holds together and the journal has transactions between start and end: HFS Plus
 *                      replays them at the mount, and what a hard reset cut in two is either all there or not.
 *   HFSX_INCONSISTENT  the header holds together, and the bit the kernel sets on runtime damage is set: only
 *                      fsck_hfs clears it (bsd/hfs/hfs_vfsops.c refuses a read-write mount of it until then).
 *   HFSX_DAMAGED       a check failed (the finding bits name which): the header or the journal does not hold
 *                      together, and mounting it read-write is how a volume's metadata is lost for good.
 *   HFSX_NO_VOLUME     no HFS Plus or HFSX there, or its first bytes do not read at all.
 *
 * Needs from its includer: libmini's printf, pread, memcpy and memset.
 */
#ifndef HFSX_VOLUME_H
#define HFSX_VOLUME_H

#define HFSX_HEADER_AT          1024u
#define HFSX_HEADER_BYTES       512u
#define HFSX_FORKS_AT           112u
#define HFSX_FORK_BYTES         80
#define HFSX_JOURNAL_MAGIC      0x4a4e4c78      /* 'JNLx' */

#define HFSX_ATTR_UNMOUNTED     (1u << 8)       /* kHFSVolumeUnmountedBit */
#define HFSX_ATTR_JOURNALED     (1u << 13)      /* kHFSVolumeJournaledBit */
#define HFSX_ATTR_INCONSISTENT  (1u << 14)      /* kHFSVolumeInconsistentBit */

/* which of the checks failed: one bit each, said in words by hfsx_findings_say() */
#define HFSX_F_BLOCK_SIZE       (1u << 0)
#define HFSX_F_TOTAL_BLOCKS     (1u << 1)
#define HFSX_F_VOLUME_SIZE      (1u << 2)
#define HFSX_F_FREE_BLOCKS      (1u << 3)
#define HFSX_F_FORK_EXTENT      (1u << 4)
#define HFSX_F_ALTERNATE        (1u << 5)
#define HFSX_F_JOURNAL_INFO     (1u << 6)
#define HFSX_F_JOURNAL_HEADER   (1u << 7)
#define HFSX_F_JOURNAL_BOUNDS   (1u << 8)

enum { HFSX_CLEAN, HFSX_REPLAY, HFSX_INCONSISTENT, HFSX_DAMAGED, HFSX_NO_VOLUME };

struct hfsx_volume {
	int      read_error;            /* the first read's errno, when the header did not read */
	int      hfsx;                  /* signature == 0x4858 */
	uint16_t signature;
	uint16_t version;
	uint32_t attributes;
	uint32_t last_mounted;
	uint32_t journal_block;
	uint32_t block_size;
	uint32_t total_blocks;
	uint32_t free_blocks;
	uint32_t file_count;
	uint32_t folder_count;
	uint64_t device_bytes;          /* the device's own size when the caller knew it, else 0 */
	uint64_t volume_bytes;          /* totalBlocks * blockSize, as the header counts it */
	/* the journal: the info block, and then the journal's own header */
	int      journal_checked;       /* both were read */
	uint32_t journal_flags;
	uint64_t journal_offset;
	uint64_t journal_size;
	int      journal_big_endian;
	uint32_t journal_magic;         /* as little-endian, which is what this port's HFS writes */
	uint64_t journal_start, journal_end, journal_size_inside;
	/* the alternate volume header, and what the checks found */
	int      alternate_seen, alternate_agrees;
	uint64_t volume_mb, free_mb;
	uint32_t findings;              /* HFSX_F_* */
};

static uint16_t
hfsx_be16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t
hfsx_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t
hfsx_be64(const uint8_t *p)
{
	return (uint64_t)hfsx_be32(p) << 32 | hfsx_be32(p + 4);
}

static uint32_t
hfsx_le32(const uint8_t *p)
{
	return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static uint64_t
hfsx_le64(const uint8_t *p)
{
	return (uint64_t)hfsx_le32(p + 4) << 32 | hfsx_le32(p);
}

static const char *
hfsx_signature_name(uint16_t signature)
{
	return signature == 0x4858 ? "HFSX" : signature == 0x482b ? "HFS Plus" : NULL;
}

/* How much of the journal a mount would replay: none when start and end meet. */
static uint64_t
hfsx_pending(const struct hfsx_volume *v)
{
	if (!v->journal_checked || v->journal_start == v->journal_end) {
		return 0;
	}
	return v->journal_end > v->journal_start ? v->journal_end - v->journal_start :
	    v->journal_size_inside - v->journal_start + v->journal_end;
}

/*
 * The volume behind FD, read once and checked. bytes: the size of the device when the caller knows it (a regular
 * file's st_size, an image in QEMU), else 0. Returns one of the verdicts above; nothing is written anywhere.
 */
static int
hfsx_volume_read(int fd, uint64_t bytes, struct hfsx_volume *v)
{
	static uint8_t block[4096];
	const uint8_t *h;
	uint64_t volume_bytes, at;
	ssize_t n;

	memset(v, 0, sizeof(*v));
	v->device_bytes = bytes;
	n = pread(fd, block, sizeof(block), 0);
	if (n != (ssize_t)sizeof(block)) {
		v->read_error = errno;
		return HFSX_NO_VOLUME;
	}
	h = block + HFSX_HEADER_AT;
	v->signature = hfsx_be16(h);
	v->version = hfsx_be16(h + 2);
	if (hfsx_signature_name(v->signature) == NULL) {
		return HFSX_NO_VOLUME;
	}
	v->hfsx = v->signature == 0x4858;
	v->attributes = hfsx_be32(h + 4);
	v->last_mounted = hfsx_be32(h + 8);
	v->journal_block = hfsx_be32(h + 12);
	v->file_count = hfsx_be32(h + 32);
	v->folder_count = hfsx_be32(h + 36);
	v->block_size = hfsx_be32(h + 40);
	v->total_blocks = hfsx_be32(h + 44);
	v->free_blocks = hfsx_be32(h + 48);

	/* the allocation block every other bound is counted in */
	if (v->block_size < 512 || v->block_size > (1u << 20) || (v->block_size & (v->block_size - 1)) != 0) {
		v->findings |= HFSX_F_BLOCK_SIZE;
		return HFSX_DAMAGED;
	}
	if (v->total_blocks == 0) {
		v->findings |= HFSX_F_TOTAL_BLOCKS;
		return HFSX_DAMAGED;
	}
	volume_bytes = (uint64_t)v->total_blocks * v->block_size;
	if (volume_bytes < 2 * HFSX_HEADER_AT + HFSX_HEADER_BYTES) {
		v->findings |= HFSX_F_TOTAL_BLOCKS;     /* the volume cannot even hold its own two headers */
		return HFSX_DAMAGED;
	}
	v->volume_bytes = volume_bytes;
	v->volume_mb = volume_bytes >> 20;
	v->free_mb = (uint64_t)v->free_blocks * v->block_size >> 20;
	if (bytes != 0 && volume_bytes > bytes) {
		v->findings |= HFSX_F_VOLUME_SIZE;      /* the header counts more blocks than the device has */
	}
	if (v->free_blocks > v->total_blocks) {
		v->findings |= HFSX_F_FREE_BLOCKS;
	}

	/* the five forks, and whether their extents lie inside the volume */
	for (unsigned i = 0; i < 5; i++) {
		const uint8_t *f = h + HFSX_FORKS_AT + (size_t)i * HFSX_FORK_BYTES;
		uint64_t logical = hfsx_be64(f);
		uint32_t blocks = hfsx_be32(f + 12);

		if (blocks == 0 && logical == 0) {
			continue;
		}
		if (blocks > v->total_blocks || logical > volume_bytes) {
			v->findings |= HFSX_F_FORK_EXTENT;
		}
		for (unsigned e = 0; e < 8; e++) {
			uint32_t start = hfsx_be32(f + 16 + (size_t)e * 8);
			uint32_t count = hfsx_be32(f + 16 + (size_t)e * 8 + 4);

			if (count != 0 && (start >= v->total_blocks || count > v->total_blocks - start)) {
				v->findings |= HFSX_F_FORK_EXTENT;
			}
		}
	}

	/* the alternate header, 1024 bytes before the end of the volume: the two have to agree */
	at = volume_bytes - 1024;
	if (pread(fd, block, sizeof(block), (off_t)(at & ~(uint64_t)4095)) == (ssize_t)sizeof(block)) {
		const uint8_t *alt = block + (uint32_t)(at & 4095);

		v->alternate_seen = 1;
		v->alternate_agrees = hfsx_be16(alt) == v->signature && hfsx_be32(alt + 40) == v->block_size &&
		    hfsx_be32(alt + 44) == v->total_blocks;
		if (!v->alternate_agrees) {
			v->findings |= HFSX_F_ALTERNATE;
		}
	} else {
		v->findings |= HFSX_F_ALTERNATE;
	}

	/* the journal: where its info block puts it, and what its own header says of it */
	if ((v->attributes & HFSX_ATTR_JOURNALED) == 0) {
		goto verdict;
	}
	if (v->journal_block == 0 || (uint64_t)v->journal_block * v->block_size + HFSX_HEADER_BYTES > volume_bytes) {
		v->findings |= HFSX_F_JOURNAL_INFO;
		goto verdict;
	}
	at = (uint64_t)v->journal_block * v->block_size;
	if (pread(fd, block, sizeof(block), (off_t)at) != (ssize_t)sizeof(block)) {
		v->findings |= HFSX_F_JOURNAL_INFO;
		goto verdict;
	}
	v->journal_flags = hfsx_be32(block);
	v->journal_offset = hfsx_be64(block + 36);
	v->journal_size = hfsx_be64(block + 44);
	if ((v->journal_flags & 1) == 0) {
		goto verdict;                           /* the journal is not in this volume: nothing to read here */
	}
	if (v->journal_size == 0 || v->journal_offset > volume_bytes ||
	    v->journal_size > volume_bytes - v->journal_offset) {
		v->findings |= HFSX_F_JOURNAL_BOUNDS;
		goto verdict;
	}
	if (pread(fd, block, sizeof(block), (off_t)v->journal_offset) != (ssize_t)sizeof(block)) {
		v->findings |= HFSX_F_JOURNAL_HEADER;
		goto verdict;
	}
	v->journal_checked = 1;
	v->journal_magic = hfsx_le32(block);
	if (v->journal_magic != HFSX_JOURNAL_MAGIC) {
		if (hfsx_be32(block) == HFSX_JOURNAL_MAGIC) {
			v->journal_big_endian = 1;      /* made on a computer: the header and its numbers big-endian */
		} else {
			v->findings |= HFSX_F_JOURNAL_HEADER;
			goto verdict;
		}
	}
	v->journal_start = v->journal_big_endian ? hfsx_be64(block + 8) : hfsx_le64(block + 8);
	v->journal_end = v->journal_big_endian ? hfsx_be64(block + 16) : hfsx_le64(block + 16);
	v->journal_size_inside = v->journal_big_endian ? hfsx_be64(block + 24) : hfsx_le64(block + 24);
	if (v->journal_size_inside != v->journal_size || v->journal_start > v->journal_size_inside ||
	    v->journal_end > v->journal_size_inside) {
		v->findings |= HFSX_F_JOURNAL_BOUNDS;
	}

verdict:
	if (v->findings != 0) {
		return HFSX_DAMAGED;
	}
	if ((v->attributes & HFSX_ATTR_INCONSISTENT) != 0) {
		return HFSX_INCONSISTENT;
	}
	return hfsx_pending(v) != 0 ? HFSX_REPLAY : HFSX_CLEAN;
}

/* A finding in words, one line each: the same vocabulary for init's log and for the console checker. */
static void
hfsx_findings_say(const struct hfsx_volume *v, const char *dev)
{
	if ((v->findings & HFSX_F_BLOCK_SIZE) != 0) {
		printf("  the volume's allocation block is %u bytes, not a power of two from 512 to 1048576\n",
		    v->block_size);
	}
	if ((v->findings & HFSX_F_TOTAL_BLOCKS) != 0) {
		printf("  the volume's header says it has no blocks\n");
	}
	if ((v->findings & HFSX_F_VOLUME_SIZE) != 0) {
		printf("  the volume's header counts %llu blocks of %u bytes, more than the %llu bytes of %s\n",
		    (unsigned long long)v->total_blocks, v->block_size, (unsigned long long)v->device_bytes, dev);
	}
	if ((v->findings & HFSX_F_FREE_BLOCKS) != 0) {
		printf("  the volume's header says %u free blocks of %u\n", v->free_blocks, v->total_blocks);
	}
	if ((v->findings & HFSX_F_FORK_EXTENT) != 0) {
		printf("  a fork of the volume (allocation, extents, catalog, attributes or startup) does not lie "
		    "inside its %u blocks\n", v->total_blocks);
	}
	if ((v->findings & HFSX_F_ALTERNATE) != 0) {
		printf("  the alternate header 1024 bytes before the volume's end %s\n",
		    v->alternate_seen ? "does not agree with the primary one" : "does not read");
	}
	if ((v->findings & HFSX_F_JOURNAL_INFO) != 0) {
		printf("  the journal's info block (block %u) is outside the volume\n", v->journal_block);
	}
	if ((v->findings & HFSX_F_JOURNAL_HEADER) != 0) {
		printf("  the journal's own header (%08x) is not one (0x4a4e4c78 'JNLx')\n", v->journal_magic);
	}
	if ((v->findings & HFSX_F_JOURNAL_BOUNDS) != 0) {
		printf("  the journal (%llu bytes at %llu) is outside the volume's %llu, or its start %llu / end %llu "
		    "is past its size\n", (unsigned long long)v->journal_size,
		    (unsigned long long)v->journal_offset, (unsigned long long)v->volume_bytes,
		    (unsigned long long)v->journal_start, (unsigned long long)v->journal_end);
	}
}

#endif /* HFSX_VOLUME_H */
