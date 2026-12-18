/*
 * The command line of loader 2.9: a buffer that is filled with what fits and says what it did not take (hk_cmdline,
 * boot_menu29=1's "> 1023 characters" fix), and the words a Safe Mode start leaves out (boot_menu_safe=1).
 *
 * The command line the kernel gets is longer than boot_args' own field: XNU's 608 bytes (xnu-8796) or 1024
 * (xnu-12377) take the first part of it, and the whole of it goes into the device tree as /chosen
 * "hakios-bootargs", which the kernel's PE_boot_args() prefers (pexpert/arm/pe_bootargs.c). So the buffer is
 * FULL_CMD_LEN (4096) bytes long, and what matters is that a line longer than that is *said* -- a command line cut
 * with no word is a run whose arguments are not the ones the image asked for, and the boot-args of a bring-up image
 * are 1200 to 1500 characters.
 *
 * Self-contained (uint8_t/uint32_t/uint64_t and nothing else), so the loader and a host test hold the same code.
 */
#ifndef XNULOADER_HKCMD_H
#define XNULOADER_HKCMD_H

#include <stdint.h>

#if defined(__GNUC__)
#define HK_CMD_UNUSED __attribute__((unused))
#else
#define HK_CMD_UNUSED
#endif

struct hk_cmdline {
	char *buf;
	uint32_t cap;                   /* the whole buffer, NUL included */
	uint32_t len;                   /* what is in it now */
	uint32_t dropped;               /* bytes that did not fit (0: everything is there) */
};

static HK_CMD_UNUSED void
hk_cl_init(struct hk_cmdline *c, char *buf, uint32_t cap)
{
	c->buf = buf;
	c->cap = cap;
	c->len = 0;
	c->dropped = 0;
	if (cap != 0) {
		buf[0] = 0;
	}
}

/* the bytes of `s`, as much as fits: the rest is counted in dropped */
static HK_CMD_UNUSED void
hk_cl_str(struct hk_cmdline *c, const char *s)
{
	if (s == NULL) {
		return;
	}
	for (const char *p = s; *p != 0; p++) {
		if (c->cap != 0 && c->len + 1 < c->cap) {
			c->buf[c->len++] = *p;
			c->buf[c->len] = 0;
		} else {
			c->dropped++;
		}
	}
}

/* one byte, if it fits */
static HK_CMD_UNUSED void
hk_cl_ch(struct hk_cmdline *c, char ch)
{
	if (c->cap != 0 && c->len + 1 < c->cap) {
		c->buf[c->len++] = ch;
		c->buf[c->len] = 0;
	} else {
		c->dropped++;
	}
}

/* `s` from the buffer's start (the line already composed), and dropped counted from there */
static HK_CMD_UNUSED void
hk_cl_set(struct hk_cmdline *c, const char *s)
{
	c->len = 0;
	c->dropped = 0;
	if (c->cap != 0) {
		c->buf[0] = 0;
	}
	hk_cl_str(c, s);
}

/*
 * A buffer the caller has already put `have` bytes into (the line the blocks above composed), to be gone on with:
 * nothing is touched but the byte at `have`, which ends it. `have` past the buffer's end is cut to what it holds.
 */
static HK_CMD_UNUSED void
hk_cl_prefix(struct hk_cmdline *c, char *buf, uint32_t cap, uint32_t have)
{
	c->buf = buf;
	c->cap = cap;
	c->len = have < cap ? have : (cap != 0 ? cap - 1 : 0);
	c->dropped = have < cap ? 0 : have - c->len;
	if (cap != 0) {
		buf[c->len] = 0;
	}
}

/* one word behind another: a space first when the line is not empty, and none when it already ends in one */
static HK_CMD_UNUSED void
hk_cl_word(struct hk_cmdline *c, const char *word)
{
	if (word == NULL || word[0] == 0) {
		return;
	}
	if (c->len != 0 && c->buf[c->len - 1] != ' ') {
		hk_cl_ch(c, ' ');
	}
	hk_cl_str(c, word);
}

/* ---- the words a Safe Mode start does not pass on ---- */

/*
 * What each of these makes the phone do, and why a start that means to be a quiet one leaves it out:
 *
 *   ufs_write= / flash_stage= / bcb_reboot= / macos_ufs=   a write into the flash, or a change to misc's command
 *   ufs_native=                                            this kernel's own UFS driver, the controller taken over
 *   usb_handover=                                          UEFI's USB stack handed to the kernel
 *   vayu_ir_pins= / vayu_ir_clk=                            TLMM / GCC exceptions written by the loader
 *   syssleep=                                               the system's sleep (osfmk/arm64/psci_smp.c)
 *
 * A prefix, not a whole word: `ufs_native=2` and `syssleep=0` are the same argument with another value.
 */
static const struct hk_risky {
	const char *prefix;
} hk_risky_words[] = {
	{ "ufs_write=" },
	{ "flash_stage=" },
	{ "bcb_reboot=" },
	{ "macos_ufs=" },
	{ "ufs_native=" },
	{ "usb_handover=" },
	{ "vayu_ir_pins=" },
	{ "vayu_ir_clk=" },
	{ "syssleep=" },
};

#define HK_RISKY_COUNT (sizeof(hk_risky_words) / sizeof(hk_risky_words[0]))

/* the bytes of `word` are one of the table's, with any value: the table's entry, or NULL */
static HK_CMD_UNUSED const char *
hk_risky_word(const char *word, uint32_t len)
{
	for (unsigned i = 0; i < HK_RISKY_COUNT; i++) {
		const char *p = hk_risky_words[i].prefix;
		uint32_t k = 0;

		while (p[k] != 0 && k < len && word[k] == p[k]) {
			k++;
		}
		if (p[k] == 0 && k <= len) {
			return hk_risky_words[i].prefix;
		}
	}
	return NULL;
}

/* 1: the word `word[0..len)` starts `prefix` */
static HK_CMD_UNUSED int
hk_cmd_prefix(const char *word, uint32_t len, const char *prefix)
{
	uint32_t k = 0;

	while (prefix[k] != 0) {
		if (k >= len || word[k] != prefix[k]) {
			return 0;
		}
		k++;
	}
	return 1;
}

/*
 * The words of `cmdline` that are in the table, in the order they come, as one line ("ufs_write=1 usb_handover=1"):
 * what the menu's own line shows of an image's arguments before it is started. *count is how many there were (0: the
 * line is empty).
 */
static HK_CMD_UNUSED void
hk_risky_list(const char *cmdline, char *out, uint32_t cap, uint32_t *count)
{
	struct hk_cmdline c;

	hk_cl_init(&c, out, cap);
	*count = 0;
	if (cmdline == NULL) {
		return;
	}
	for (const char *p = cmdline; *p != 0;) {
		const char *start = p;
		uint32_t len;

		while (*p != 0 && *p != ' ') {
			p++;
		}
		len = (uint32_t)(p - start);
		if (len != 0 && hk_risky_word(start, len) != NULL) {
			char word[40];
			uint32_t take = len < sizeof(word) - 1 ? len : (uint32_t)sizeof(word) - 1;

			for (uint32_t i = 0; i < take; i++) {
				word[i] = start[i];
			}
			word[take] = 0;
			hk_cl_word(&c, word);
			(*count)++;
		}
		while (*p == ' ') {
			p++;
		}
	}
}

/*
 * The command line of a Safe Mode start: every word of `in` that is not in the table, then "-x" (XNU's own safe boot:
 * bsd/kern/bsd_init.c sets RB_SAFEBOOT on it, and userland reads kern.safeboot) and "boot_safe=1" (the loader's own
 * marker, so that a log or a diagnostics page of such a run says which start it was). *dropped is how many words of
 * the line the table took out, *cut how many bytes did not fit `cap`. 0 when `in` is NULL.
 */
static HK_CMD_UNUSED uint32_t
hk_safe_cmdline(const char *in, char *out, uint32_t cap, uint32_t *dropped, uint32_t *cut)
{
	struct hk_cmdline c;
	int have_x = 0;

	hk_cl_init(&c, out, cap);
	*dropped = 0;
	*cut = 0;
	if (in == NULL) {
		return 0;
	}
	for (const char *p = in; *p != 0;) {
		const char *start = p;
		uint32_t len;

		while (*p != 0 && *p != ' ') {
			p++;
		}
		len = (uint32_t)(p - start);
		if (len != 0) {
			if (hk_risky_word(start, len) != NULL) {
				(*dropped)++;
			} else {
				if (hk_cmd_prefix(start, len, "-x") && len == 2) {
					have_x = 1;
				}
				if (c.len != 0 && c.buf[c.len - 1] != ' ') {
					hk_cl_ch(&c, ' ');
				}
				for (uint32_t i = 0; i < len; i++) {
					hk_cl_ch(&c, start[i]);
				}
			}
		}
		while (*p == ' ') {
			p++;
		}
	}
	if (!have_x) {
		hk_cl_word(&c, "-x");
	}
	hk_cl_word(&c, "boot_safe=1");
	*cut = c.dropped;
	return *dropped;
}

#endif /* XNULOADER_HKCMD_H */
