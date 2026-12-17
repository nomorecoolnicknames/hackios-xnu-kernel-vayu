/*
 * The bounds checks of loader 2.9 (boot_check=1): what a payload, a Mach-O kernel, a slot header and the device
 * tree's writer are allowed to be, before anything of them is jumped into or written past.
 *
 * The model is OpenDuet's (xnu-opencore's two commits, 4798ac9 and 81c8939): "the device tree read within its
 * totalsize; a tree cut short stops it with the reason, never a read past it" and "a damaged loader.efi stops it with
 * the reason; its section table, relocations and entry held inside the file and the image". Every function here
 * answers the same way: NULL when the thing is right, a phrase the loader's log and the phone's screen can show when
 * it is not -- and never a read or a write past the buffer the caller gave, whose length is checked here.
 *
 * Self-contained as hkboot.h is (uint8_t/uint32_t/uint64_t and nothing else: no UEFI, no libc, no loader helper), so
 * that the loader and a host test hold the same code. None of it decides anything on its own: loader.c calls these
 * only with boot_check=1, and with the argument off not one line below runs.
 */
#ifndef XNULOADER_HKCHECK_H
#define XNULOADER_HKCHECK_H

#include <stdint.h>

#if defined(__GNUC__)
#define HK_UNUSED __attribute__((unused))
#else
#define HK_UNUSED
#endif

/* ---- the payload: "XNUP", its header and its entries (the packer's layout, loader.c's struct payload_header) ---- */

#define HK_PAYLOAD_MAGIC 0x50554E58u    /* "XNUP", little-endian at offset 0 */
#define HK_ENTRY_NAME    16u            /* a name of 16 bytes, NUL-padded */
#define HK_ENTRY_ALIGN   16u            /* an entry's bytes are followed by padding to 16 */

struct hk_payload_header {
	uint32_t magic;                 /* 0: HK_PAYLOAD_MAGIC */
	uint32_t size;                  /* 4: the whole payload, this header included */
};

struct hk_payload_entry {
	char name[16];                  /* 0:  "kernel" / "cmdline" / "ramdisk" / ... , NUL-padded */
	uint32_t size;                  /* 16: the bytes behind the entry */
	uint32_t reserved;              /* 20 */
};

_Static_assert(sizeof(struct hk_payload_header) == 8, "the payload's header is 8 bytes");
_Static_assert(sizeof(struct hk_payload_entry) == 24, "a payload entry is 24 bytes");

/* What a payload that is right holds, as offsets from its first byte (0: not there) */
struct hk_payload_span {
	uint32_t size;                  /* the header's size, the walk's own end */
	uint32_t entries;               /* how many were walked */
	uint32_t kernel_off, kernel_len;
	uint32_t cmdline_off, cmdline_len;
	int have_kernel, have_cmdline;
};

/* 1: a payload entry's 16-byte name is `name` (NUL-padded as the packer writes it) */
static HK_UNUSED int
hk_payload_name_is(const char *entry_name, const char *name)
{
	unsigned i = 0;

	while (name[i] != 0) {
		if (i >= HK_ENTRY_NAME || entry_name[i] != name[i]) {
			return 0;
		}
		i++;
	}
	return i < HK_ENTRY_NAME && entry_name[i] == 0;
}

/*
 * Is `base` (with `cap` bytes behind it, its RAM) an XNUP payload whose entries are all inside it? NULL when it is,
 * with *out filled; otherwise the reason. Every entry's bytes and its 16-byte padding are counted against the
 * payload's own size, an entry's name must be ended in its 16 bytes, and a command line must be ended in its entry
 * (parse_payload() reads it as a string).
 */
static HK_UNUSED const char *
hk_payload_check(const uint8_t *base, uint64_t cap, struct hk_payload_span *out)
{
	const struct hk_payload_header *ph = (const struct hk_payload_header *)base;
	uint64_t size, off;

	if (base == NULL) {
		return "there is no payload at all";
	}
	if (cap < sizeof(*ph)) {
		return "less than a payload header of RAM";
	}
	if (ph->magic != HK_PAYLOAD_MAGIC) {
		return "no XNUP payload there (its magic)";
	}
	size = ph->size;
	if (size < sizeof(*ph)) {
		return "its size is less than its own header";
	}
	if (size > cap) {
		return "its size is more than the RAM it was given";
	}
	out->size = (uint32_t)size;
	for (off = sizeof(*ph); off + sizeof(struct hk_payload_entry) <= size;) {
		const struct hk_payload_entry *e = (const struct hk_payload_entry *)(base + off);
		uint64_t data = off + sizeof(*e), dlen = e->size, end;
		int name_ended = 0;

		if (e->name[0] == 0) {
			break;                  /* (the packer's end of the entries, as parse_payload() has it) */
		}
		for (unsigned i = 0; i < HK_ENTRY_NAME; i++) {
			if (e->name[i] == 0) {
				name_ended = 1;
				break;
			}
		}
		if (!name_ended) {
			return "an entry's name is not ended in its 16 bytes";
		}
		if (data > size || dlen > size - data) {
			return "an entry runs past the end of the payload";
		}
		if (hk_payload_name_is(e->name, "kernel")) {
			out->kernel_off = (uint32_t)data;
			out->kernel_len = (uint32_t)dlen;
			out->have_kernel = 1;
		} else if (hk_payload_name_is(e->name, "cmdline")) {
			int ended = 0;

			for (uint64_t i = 0; i < dlen; i++) {
				if (base[data + i] == 0) {
					ended = 1;
					break;
				}
			}
			if (!ended) {
				return "its command line is not ended inside its entry";
			}
			out->cmdline_off = (uint32_t)data;
			out->cmdline_len = (uint32_t)dlen;
			out->have_cmdline = 1;
		}
		out->entries++;
		end = data + ((dlen + HK_ENTRY_ALIGN - 1) & ~(uint64_t)(HK_ENTRY_ALIGN - 1));
		if (end <= off) {
			return "an entry's length does not move the walk on";
		}
		off = end;
	}
	return NULL;
}

/* ---- the kernel: a 64-bit Mach-O inside the payload (mach-o/loader.h as loader.c uses it) ---- */

#define HK_MH_MAGIC_64     0xFEEDFACFu
#define HK_LC_SEGMENT_64   0x19u
#define HK_LC_UNIXTHREAD   0x05u
#define HK_MH_SIZE         32u          /* the header */
#define HK_LC_SIZE         8u           /* cmd, cmdsize */
#define HK_SEGMENT64_SIZE  72u          /* cmd .. flags of segment_command_64 */
/* where LC_UNIXTHREAD's pc sits: cmd, cmdsize, flavor, count, x0..x28, fp, lr, sp, pc (34 words behind the 16) */
#define HK_UNIXTHREAD_PC   (16u + 32u * 8u)

struct hk_mach_header64 {
	uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};

struct hk_load_command {
	uint32_t cmd, cmdsize;
};

struct hk_segment64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};

_Static_assert(sizeof(struct hk_mach_header64) == HK_MH_SIZE, "a 64-bit Mach-O header is 32 bytes");
_Static_assert(sizeof(struct hk_load_command) == HK_LC_SIZE, "a load command is 8 bytes at least");
_Static_assert(sizeof(struct hk_segment64) == HK_SEGMENT64_SIZE, "segment_command_64 is 72 bytes");

struct hk_macho_span {
	uint64_t vm_lo, vm_hi;          /* the segments' virtual reach (0, 0: none) */
	uint64_t entry_va;              /* LC_UNIXTHREAD's pc (0: none) */
	uint32_t ncmds;
	uint64_t file_bytes;            /* the file bytes the segments take (the largest fileoff + filesize) */
	int have_entry, have_text;
};

/*
 * Is `kernel` (a payload entry's bytes, `cap` of them) a 64-bit Mach-O whose load commands, segments, file ranges and
 * entry are all inside those bytes? NULL when it is, with *out filled; otherwise the reason. loader.c copies each
 * segment from `kernel + fileoff` for `filesize` bytes and jumps to `entry_va + slide`, and both of those are here
 * held inside what the payload actually has.
 */
static HK_UNUSED const char *
hk_macho_check(const uint8_t *kernel, uint64_t cap, struct hk_macho_span *out)
{
	const struct hk_mach_header64 *mh = (const struct hk_mach_header64 *)kernel;
	uint64_t end_cmds;

	if (kernel == NULL) {
		return "there is no kernel at all";
	}
	if (cap < HK_MH_SIZE) {
		return "less than a Mach-O header";
	}
	if (mh->magic != HK_MH_MAGIC_64) {
		return "not a 64-bit Mach-O";
	}
	if (mh->ncmds == 0) {
		return "a Mach-O with no load command";
	}
	if (mh->sizeofcmds > cap - HK_MH_SIZE) {
		return "its load commands run past the payload's bytes";
	}
	out->ncmds = mh->ncmds;
	out->vm_lo = ~(uint64_t)0;      /* (no segment yet: the first one sets it) */
	end_cmds = (uint64_t)HK_MH_SIZE + mh->sizeofcmds;
	for (uint32_t i = 0, off32 = HK_MH_SIZE; i < mh->ncmds; i++) {
		const struct hk_load_command *lc = (const struct hk_load_command *)(kernel + off32);
		uint64_t room = end_cmds - off32;

		if (room < HK_LC_SIZE) {
			return "a load command is not inside its own sizeofcmds";
		}
		if (lc->cmdsize < HK_LC_SIZE) {
			return "a load command's size is less than a load command";
		}
		if (lc->cmdsize > room) {
			return "a load command runs past its own sizeofcmds";
		}
		if ((lc->cmdsize & 7u) != 0) {
			return "a load command's size is not a multiple of 8 (its neighbours would be read awry)";
		}
		if (lc->cmd == HK_LC_SEGMENT_64) {
			const struct hk_segment64 *sg = (const struct hk_segment64 *)lc;

			if (lc->cmdsize < HK_SEGMENT64_SIZE) {
				return "a segment command is smaller than a segment command";
			}
			if (sg->filesize > cap || sg->fileoff > cap - sg->filesize) {
				return "a segment's bytes run past the payload's";
			}
			if (sg->vmaddr + sg->vmsize < sg->vmaddr) {
				return "a segment's address wraps around";
			}
			if (sg->vmsize != 0) {
				if (sg->vmaddr < out->vm_lo) {
					out->vm_lo = sg->vmaddr;
				}
				if (sg->vmaddr + sg->vmsize > out->vm_hi) {
					out->vm_hi = sg->vmaddr + sg->vmsize;
				}
			}
			if (sg->fileoff + sg->filesize > out->file_bytes) {
				out->file_bytes = sg->fileoff + sg->filesize;
			}
			if (sg->segname[0] == '_' && sg->segname[1] == '_' && sg->segname[2] == 'T' &&
			    sg->segname[3] == 'E' && sg->segname[4] == 'X' && sg->segname[5] == 'T' && sg->segname[6] == 0) {
				out->have_text = 1;
			}
		} else if (lc->cmd == HK_LC_UNIXTHREAD) {
			if (lc->cmdsize < HK_UNIXTHREAD_PC + 8) {
				return "a thread command is too small for its entry";
			}
			out->entry_va = *(const uint64_t *)(kernel + off32 + HK_UNIXTHREAD_PC);
			out->have_entry = 1;
		}
		off32 += lc->cmdsize;
		if (off32 > end_cmds) {
			return "the load commands do not walk to their end";
		}
	}
	if (out->vm_hi <= out->vm_lo) {
		return "no segment of it has an address";
	}
	if (!out->have_entry) {
		return "it has no entry (no thread command)";
	}
	if (out->entry_va < out->vm_lo || out->entry_va >= out->vm_hi) {
		return "its entry is outside its own segments";
	}
	return NULL;
}

/* ---- a slot: its header and payload, held inside the partition they are in ---- */

/*
 * Is a slot of `blocks` blocks at `header_lba` inside a partition of `part_blocks`? NULL when it is, otherwise the
 * reason: the header's block there, the payload behind it, and one block of slack (a read of the last block of the
 * payload must not reach the partition's end and beyond).
 */
static HK_UNUSED const char *
hk_slot_bounds(uint64_t header_lba, uint32_t blocks, uint64_t part_blocks)
{
	if (part_blocks == 0) {
		return "its partition has no block at all";
	}
	if (header_lba >= part_blocks) {
		return "its header's block is not inside its partition";
	}
	if (blocks == 0) {
		return "its payload would be no block at all";
	}
	if ((uint64_t)blocks > part_blocks - header_lba - 1) {
		return "its payload runs past the end of its partition";
	}
	return NULL;
}

/* ---- the device tree's writer: a fence it may not pass (dt_prop() has none of its own) ---- */

/*
 * 1: `need` bytes are left between `cur` and `end` (or there is no fence, `end` NULL as it is with boot_check off);
 * 0: they are not, and the caller writes nothing.
 */
static HK_UNUSED int
hk_fence_room(const void *cur, const void *end, uint64_t need)
{
	if (end == NULL) {
		return 1;
	}
	if ((const uint8_t *)cur > (const uint8_t *)end) {
		return 0;
	}
	return (uint64_t)((const uint8_t *)end - (const uint8_t *)cur) >= need;
}

/* ---- the words of a command line, as the loader's aud_word() has them ---- */

/* 1: `word` is one of `cmdline`'s words, whole (starts after a space or at the beginning, ends at a space or at the end) */
static HK_UNUSED int
hk_cmdline_word(const char *cmdline, const char *word)
{
	for (const char *p = cmdline; p != NULL && *p; p++) {
		const char *q = p, *w = word;

		if (p != cmdline && p[-1] != ' ') {
			continue;
		}
		while (*w != 0 && *q == *w) {
			q++, w++;
		}
		if (*w == 0 && (*q == 0 || *q == ' ')) {
			return 1;
		}
	}
	return 0;
}

#endif /* XNULOADER_HKCHECK_H */
