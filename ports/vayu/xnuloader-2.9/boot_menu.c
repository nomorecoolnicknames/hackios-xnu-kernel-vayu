/*
 * The boot menu of a standalone start (boot_menu=1): on the phone's screen, before anything of
 * the start is done, a choice of what to start -- HakiOS (iOS), Android, EFI applications, what the phone starts
 * at power-on, a page of diagnostics, power off. Compiled as part of loader.c (it includes this file after
 * everything used here); boot_menu.h says what the other entries' parts provide.
 *
 *   boot_menu=1                the menu at every standalone start (without it: none, the start goes on as before)
 *   boot_menu_timeout=N        seconds until the default entry starts by itself (default 8, at most 600). 0 is
 *                              not taken (standalone.sh build refuses it, this loader takes 8): a phone on the
 *                              bench would wait for a key for good
 *   boot_menu_default=ios|android   the entry the timer starts and the cursor starts on (default ios)
 *   boot_menu_idle=N           once a key has stopped the timer: seconds without a key until the default entry
 *                              starts after all (default 300), so that a phantom key does not hold the phone here
 *   boot_menu_efi=1            the EFI applications found (efi_chainload.h), one entry each
 *   boot_menu_bcb=1            "Default Boot": what misc's boot control block makes the phone start at power-on
 *   boot_menu_poweroff=1       "Power Off" (EfiResetShutdown), asked twice: without the cable a phone that is off
 *                              stays off, and with it on the bench it is in the charger's screen, out of reach
 *
 * Loader 2.8, the Tri-Boot -- all of it behind boot_menu_multi=1 (without it the menu is the one above, entry for
 * entry and pixel for pixel):
 *
 *   boot_menu_multi=1          the three systems on the one phone: "iOS 16.5 (HakiOS)" (the image's own payload),
 *                              "iOS 27 (HakiOS)" and "macOS 13.4 (HakiOS)" (the HKBOOT01 payload slots of sda34
 *                              ios27 and sda35 macos, hkboot.h), "Android", "Recovery (PBRP)", then the entries
 *                              above. A slot that is not there, or not right, is shown as "[no slot]" with the
 *                              reason in the diagnostics, and does nothing: the menu stays, and so does the running
 *                              payload. The rows shrink to fit when there are more than six entries.
 *   boot_menu_default=ios16|ios27|macos|android   with boot_menu_multi=1: the entry the timer starts ("ios" too,
 *                              as ios16; a slot it names that is not usable falls back to iOS 16.5, said in the log)
 *   "Recovery (PBRP)"         misc's command set to "boot-recovery" (bcb.h, with bcb_reboot=1) and a cold reset:
 *                              ABL then starts the recovery partition, where the PBRP image is
 *
 * Loader 2.9 -- the menu's own part of it, every piece behind its own argument, and with none of them given the menu
 * is 2.8's, entry for entry and pixel for pixel:
 *
 *   boot_menu_hint=1           the hints are drawn (which key does what, that the timer waits for a key), the words of
 *                              the image's own line that touch the phone's hardware are shown ("writes: ufs_write=1"),
 *                              and a slot that will not start says why on the screen, not only in the log
 *   boot_menu_pause_key=1      the first key stops the timer and does nothing else: the phone waits while its owner
 *                              thinks, and a thumb that brushed the button moves no cursor (hkmenu.h)
 *   boot_menu_safe=1           "iOS 16.5 (Safe Mode)" as its own entry, and Power held (twice inside 900 ms) on the
 *                              entry under the cursor: the start's line without the words that write the flash, take
 *                              the controller or set pins, and XNU's own -x (hkcmd.h: hk_safe_cmdline)
 *   boot_menu_sum=1            the Diagnostics page reads each slot's payload back and sums it (hksum.h)
 *   boot_menu29=1              all four, and boot_check=1 with them
 *
 * The keys come from UEFI's console input (ST->con_in). On vayu that is the firmware's ButtonsDxe (the stock
 * Qualcomm driver in the FD of the lab's boot-test4.img, which these images take); its translation, read off
 * its code: Vol+ scan 0x01 (up), Vol- scan 0x02 (down), Power the character 0x0d; Vol+ with Vol- scan 0x17,
 * Power with Vol+ scan 0x05, Power with Vol- scan 0x08 (those three only logged). Under QEMU: the serial
 * console's arrow keys and Enter. Every key is logged.
 *
 * Mu-Silicium's own "[Volume Up] Boot Manager": Vol+ pressed between Mu's logo and the end of its boot timeout
 * (PcdPlatformBootTimeOut, 3 s) makes its BDS start its Boot Manager Menu instead of this loader. So nothing
 * here wants a key held at power-on: with boot_menu=1 the menu comes at every start by itself, keys pressed
 * before it is up are thrown away (150 ms, then whatever is still queued), and the list wraps, so that Vol-
 * alone reaches every entry. Hold no key once the Mi logo is up; wait for the menu.
 *
 * No entry comes back to Mu: HakiOS goes on with the start, every other entry ends in a reset (Mu's BDS, if
 * this returned, would power the phone off 10 s later). Our own work, not taken from another port.
 */
#include "boot_menu_font.h"     /* Terminus Font Bold 16x32, ASCII (mkfont.py; SIL OFL 1.1, font-OFL.txt) */

/* (2.9: the key machine of hkmenu.h reads the two scan codes this file's header names: the table is one) */
_Static_assert(HK_SCAN_UP == MENU_SCAN_UP && HK_SCAN_DOWN == MENU_SCAN_DOWN, "one table of scan codes");

#define MENU_GLYPH_W         16
#define MENU_GLYPH_H         32
#define MENU_TIMEOUT_DEFAULT 8
#define MENU_TIMEOUT_MAX     600
#define MENU_IDLE_DEFAULT    300
#define MENU_DRAIN_MS        150
#define MENU_POLL_US         20000
#define MENU_CONFIRM_MS      5000
#define MENU_ALERT_MS        15000       /* 2.9: how long a slot's reason stays on the screen */
#define MENU_HOLD_MS         900         /* 2.9: boot_menu_safe=1: two of the same stroke inside this are a hold */
#define MENU_KEYS_KEPT       8

#define MENU_X          64
#define MENU_TITLE_Y    160
#define MENU_ITEMS_Y    440
#define MENU_ROW        150
#define MENU_FOOTER     420             /* the bottom band: the keys and the timer */
/* boot_menu_multi=1: more entries than the six the rows above were made for, so they shrink to fit above the footer */
#define MENU_ROW_MULTI  110
#define MENU_ROW_MIN    90

#define MENU_BLACK      0x000000u
#define MENU_WHITE      0xffffffu
#define MENU_GREY       0x909090u
#define MENU_DIM        0xb0b0b0u
#define MENU_BAR        0x1a1a1au
#define MENU_BAR_SEL    0x1e5aa8u
#define MENU_WARN       0xd04030u

enum menu_action { MENU_IOS, MENU_IOS_SAFE, MENU_IOS27, MENU_MACOS, MENU_ANDROID, MENU_RECOVERY, MENU_EFI,
	MENU_DEFAULT, MENU_DIAG, MENU_POWEROFF };

/* the two HKBOOT01 slots the menu looks for (boot_menu_multi=1): their places are in hkboot.h */
#define MENU_SLOT_IOS27 0
#define MENU_SLOT_MACOS 1
#define MENU_SLOTS      2

struct menu_item {
	enum menu_action action;
	int efi;                        /* MENU_EFI: its menu_efi[] (-1: none found) */
	char label[64];
};

static struct {
	struct menu_item items[10 + BOOT_MENU_EFI_MAX];
	int count, cursor, def;
	int timer_on, in_diag, poweroff_armed, rgb, efi_found, multi;
	int hint, safe, sum;            /* 2.9: boot_menu_hint=1, boot_menu_safe=1, boot_menu_sum=1 */
	unsigned timeout, idle, row;
	uint64_t deadline_ms, last_key_ms, armed_ms, shown_s;
	struct menu_input_key keys[MENU_KEYS_KEPT];
	unsigned nkeys;
	struct hk_menu_keys kstate;     /* 2.9: the key machine (hkmenu.h), whose timer is `timer_on` above */
	char alert[72];                 /* 2.9: why the last choice did not start (drawn while it is recent) */
	uint64_t alert_ms;
	char options[72];               /* 2.9: the image's own hardware words ("ufs_write=1 usb_handover=1") */
	uint32_t noptions;
	char diag[32][72];
	int ndiag;
	struct hkboot_slot slot[MENU_SLOTS];    /* boot_menu_multi=1: ios27's and macos's, as probed */
} menu;

/* The EFI applications found (efi_chainload.c, scanned once when the menu comes up) */
static struct efi_chain_entry menu_efi[EFI_CHAIN_MAX];

static uint64_t
menu_now_ms(void)
{
	return READ_SYSREG(CNTVCT_EL0) * 1000 / READ_SYSREG(CNTFRQ_EL0);
}

static void
menu_put(char *d, unsigned cap, const char *s)
{
	unsigned n = (unsigned)str_len(d);

	while (*s && n + 1 < cap) {
		d[n++] = *s++;
	}
	d[n] = 0;
}

static void
menu_put_num(char *d, unsigned cap, uint64_t v, unsigned base)
{
	char t[24], o[24];
	int i = 0, k = 0;

	do {
		t[i++] = "0123456789abcdef"[v % base];
		v /= base;
	} while (v);
	while (i) {
		o[k++] = t[--i];
	}
	o[k] = 0;
	menu_put(d, cap, o);
}

/* ------------------------------------------------------------------------ */
/* The screen: SCREEN, 32 bits a pixel; nothing is drawn without one (QEMU without ramfb)                    */

static void
menu_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb)
{
	uint32_t px = menu.rgb ? ((rgb & 0xff) << 16 | (rgb & 0xff00) | (rgb >> 16 & 0xff)) : rgb;

	if (SCREEN.base == 0 || x >= SCREEN.width || y >= SCREEN.height) {
		return;
	}
	if (w > SCREEN.width - x) {
		w = SCREEN.width - x;
	}
	if (h > SCREEN.height - y) {
		h = SCREEN.height - y;
	}
	for (uint32_t r = 0; r < h; r++) {
		uint32_t *p = (uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)(y + r) * SCREEN.stride) + x;

		for (uint32_t c = 0; c < w; c++) {
			p[c] = px;
		}
	}
}

static void
menu_text(uint32_t x, uint32_t y, unsigned scale, uint32_t rgb, const char *s)
{
	for (; *s; s++, x += MENU_GLYPH_W * scale) {
		unsigned c = (uint8_t)*s;
		const uint16_t *g;

		if (c < 0x20 || c > 0x7e) {
			c = '?';
		}
		g = menu_font[c - 0x20];
		for (unsigned r = 0; r < MENU_GLYPH_H; r++) {
			for (unsigned b = 0; b < MENU_GLYPH_W; b++) {
				if (g[r] & (0x8000u >> b)) {
					menu_fill(x + b * scale, y + r * scale, scale, scale, rgb);
				}
			}
		}
	}
}

static void
menu_draw_footer(void)
{
	char t[72] = "";
	uint32_t y = SCREEN.height > MENU_FOOTER ? SCREEN.height - MENU_FOOTER : 0;

	if (SCREEN.base == 0) {
		return;
	}
	menu_fill(0, y, SCREEN.width, MENU_FOOTER, MENU_BLACK);
	menu_text(MENU_X, y, 1, MENU_GREY, menu.in_diag ? "Any key: back to the menu" : menu.hint ?
	    "Vol+ / Vol-: move   Power: select   any key: the timer waits" : "Vol+ / Vol-: move    Power: select");
	if (menu.poweroff_armed) {
		menu_put(t, sizeof(t), "Power again: OFF");
	} else if (menu.timer_on) {
		uint64_t now = menu_now_ms(), left = menu.deadline_ms > now ? (menu.deadline_ms - now + 999) / 1000 : 0;

		menu_put(t, sizeof(t), menu.items[menu.def].label);
		menu_put(t, sizeof(t), " in ");
		menu_put_num(t, sizeof(t), left, 10);
		menu_put(t, sizeof(t), " s");
	} else {
		menu_put(t, sizeof(t), "Timer off");
	}
	menu_text(MENU_X, y + 80, 2, menu.poweroff_armed ? MENU_WARN : MENU_WHITE, t);
	/*
	 * 2.9 (boot_menu_hint=1): the third line. A slot that would not start says why here, in the warning colour, for
	 * fifteen seconds -- the log has it too, but nobody reads a log with the phone in one hand and nothing on the
	 * screen in front of them. Else the words of the image's own line that touch the phone's hardware, so that a
	 * bring-up image says what it is about to do before it is started; else what Safe Mode is.
	 */
	if (menu.hint) {
		uint64_t now = menu_now_ms();

		if (menu.alert[0] != 0 && now - menu.alert_ms < MENU_ALERT_MS) {
			menu_text(MENU_X, y + 180, 1, MENU_WARN, menu.alert);
		} else if (menu.noptions != 0) {
			char o[72] = "";

			menu_put(o, sizeof(o), "hardware words on: ");
			menu_put(o, sizeof(o), menu.options);
			menu_text(MENU_X, y + 180, 1, MENU_DIM, o);
		} else if (menu.safe) {
			menu_text(MENU_X, y + 180, 1, MENU_GREY, "Safe Mode: Power held on an entry, or its own entry");
		}
	}
}

static void
menu_draw(void)
{
	if (SCREEN.base == 0) {
		return;
	}
	menu_fill(0, 0, SCREEN.width, SCREEN.height, MENU_BLACK);
	if (menu.in_diag) {
		menu_text(MENU_X, MENU_TITLE_Y, 2, MENU_WHITE, "Diagnostics");
		for (int i = 0; i < menu.ndiag; i++) {
			menu_text(MENU_X / 2, MENU_TITLE_Y + 160 + (uint32_t)i * 48, 1, MENU_DIM, menu.diag[i]);
		}
	} else {
		menu_text(MENU_X, MENU_TITLE_Y, 3, MENU_WHITE, "HakiOS boot");
		menu_text(MENU_X, MENU_TITLE_Y + 120, 1, MENU_GREY, menu.multi ?
		    "vayu: HakiOS 16.5 / 27, macOS 13.4, Android" : "vayu: HakiOS, Android, EFI");
		for (int i = 0; i < menu.count; i++) {
			uint32_t y = MENU_ITEMS_Y + (uint32_t)i * menu.row;
			int sel = i == menu.cursor;
			uint32_t colour = sel ? MENU_WHITE : MENU_DIM;

			/*
			 * An entry whose slot is not there (boot_menu_multi=1) is drawn in warning colour rather than white: it
			 * cannot start anything, and the diagnostics say why.
			 */
			if (menu.multi && (menu.items[i].action == MENU_IOS27 || menu.items[i].action == MENU_MACOS) &&
			    !menu.slot[menu.items[i].action == MENU_IOS27 ? MENU_SLOT_IOS27 : MENU_SLOT_MACOS].valid) {
				colour = sel ? MENU_WARN : MENU_GREY;
			}
			menu_fill(MENU_X / 2, y, SCREEN.width - MENU_X, menu.row - 24, sel ? MENU_BAR_SEL : MENU_BAR);
			unsigned scale = str_len(menu.items[i].label) * 2 * MENU_GLYPH_W + MENU_X * 2 > SCREEN.width ? 1 : 2;

			menu_text(MENU_X, y + (menu.row - 24 - scale * MENU_GLYPH_H) / 2, scale, colour, menu.items[i].label);
		}
	}
	menu_draw_footer();
}

/* ------------------------------------------------------------------------ */

static void
menu_add(enum menu_action action, int efi, const char *a, const char *b)
{
	struct menu_item *it = &menu.items[menu.count++];

	it->action = action;
	it->efi = efi;
	it->label[0] = 0;
	menu_put(it->label, sizeof(it->label), a);
	if (b != NULL) {
		menu_put(it->label, sizeof(it->label), b);
	}
}

/* the entry's name: the slot's own label when it has one (hkboot.h), else the one this loader knows it by */
static const char *
menu_slot_label(int s, const char *fallback)
{
	return menu.slot[s].valid && menu.slot[s].info.label[0] != 0 ? menu.slot[s].info.label : fallback;
}

/* the entry of an action, or -1 when it is not on this menu */
static int
menu_index(enum menu_action action)
{
	for (int i = 0; i < menu.count; i++) {
		if (menu.items[i].action == action) {
			return i;
		}
	}
	return -1;
}

static void
menu_diag_line(const char *a, const char *b)
{
	char *l;

	if (menu.ndiag >= (int)(sizeof(menu.diag) / sizeof(menu.diag[0]))) {
		return;
	}
	l = menu.diag[menu.ndiag++];
	l[0] = 0;
	menu_put(l, sizeof(menu.diag[0]), a);
	if (b != NULL) {
		menu_put(l, sizeof(menu.diag[0]), b);
	}
	print("boot_menu: diag: %s\n", l);
}

/* What this start sees, read only: misc's boot control block, darwin's count of starts, the EFI applications, keys */
static void
menu_diagnostics(const struct payload_info *pi)
{
	const char *cmdline = pi->cmdline;
	struct bcb_menu_state st;
	char t[72];
	uint64_t v;

	menu.ndiag = 0;
	bcb_menu_read(pi, &st);
	if (st.command == BCB_MENU_UNREAD) {
		menu_diag_line("misc: ", st.why != NULL ? st.why : "not read");
	} else {
		menu_diag_line("misc command: ", st.command_text[0] ? st.command_text : "(empty)");
		menu_diag_line("misc status: ", st.status_text[0] ? st.status_text : "(empty)");
		menu_diag_line("misc recovery: ", st.recovery_text[0] ? st.recovery_text : "(empty)");
		t[0] = 0;
		menu_put_num(t, sizeof(t), st.dirty, 10);
		menu_put(t, sizeof(t), st.wipe_asked ? " (WIPE ASKED: --wipe_data)" : "");
		menu_diag_line("misc bytes past the command: ", t);
	}
	t[0] = 0;
	if (!st.tries_known) {
		menu_put(t, sizeof(t), "no count (no tries block, or none written)");
	} else {
		menu_put_num(t, sizeof(t), st.tries_count, 10);
		menu_put(t, sizeof(t), " since a good start, ");
		menu_put_num(t, sizeof(t), st.tries_starts, 10);
		menu_put(t, sizeof(t), " starts, ");
		menu_put_num(t, sizeof(t), st.tries_recoveries, 10);
		menu_put(t, sizeof(t), " recoveries");
	}
	menu_diag_line("tries: ", t);
	if (st.tries_known) {
		t[0] = 0;
		menu_put_num(t, sizeof(t), st.tries_cycles, 10);
		menu_diag_line("tries: evacuation cycles ", t);
	}
	t[0] = 0;
	if (cmdline_number(cmdline, "boot_tries=", &v)) {
		menu_put_num(t, sizeof(t), v, 10);
	} else {
		menu_put(t, sizeof(t), "off");
	}
	menu_diag_line("boot_tries=", t);
	if (!aud_word(cmdline, "boot_menu_efi=1")) {
		menu_diag_line("EFI: not looked for (boot_menu_efi=1)", NULL);
	} else {
		t[0] = 0;
		menu_put_num(t, sizeof(t), (uint64_t)menu.efi_found, 10);
		menu_put(t, sizeof(t), " found");
		menu_diag_line("EFI: ", t);
		for (int i = 0; i < menu.efi_found && i < BOOT_MENU_EFI_MAX; i++) {
			menu_diag_line("  ", menu_efi[i].label);
		}
	}
	if (menu.multi) {
		/*
		 * 2.9 (boot_menu_sum=1): the sums, read back from the flash -- "hakios sum" on the phone (hksum.h). darwin is the
		 * image's own payload, which is in RAM; the other two are the Tri-Boot's slots.
		 */
		if (menu.sum) {
			struct hk_slot_sum sum;
			char line[72], sha[72];

			payload_sum(&sum);
			hk_sum_line(line, sizeof(line), &sum);
			hk_sum_sha_line(sha, sizeof(sha), &sum);
			menu_diag_line("darwin: ", line);
			menu_diag_line("", sha);
			for (int k = 0; k < MENU_SLOTS; k++) {
				hkboot_sum_slot(&menu.slot[k], &sum);
				hk_sum_line(line, sizeof(line), &sum);
				hk_sum_sha_line(sha, sizeof(sha), &sum);
				menu_diag_line(k == MENU_SLOT_IOS27 ? "ios27: " : "macos: ", line);
				menu_diag_line("", sha);
			}
		} else {
			menu_diag_line("sums: not read (boot_menu_sum=1 asks for them)", NULL);
		}
		for (int s = 0; s < MENU_SLOTS; s++) {
			t[0] = 0;
			if (menu.slot[s].valid) {
				menu_put(t, sizeof(t), "OK, ");
				menu_put_num(t, sizeof(t), menu.slot[s].info.payload_size, 10);
				menu_put(t, sizeof(t), " bytes, \"");
				menu_put(t, sizeof(t), menu.slot[s].info.label);
				menu_put(t, sizeof(t), "\"");
			} else {
				menu_put(t, sizeof(t), "missing: ");
				menu_put(t, sizeof(t), menu.slot[s].why != NULL ? menu.slot[s].why : "not probed");
			}
			menu_diag_line(s == MENU_SLOT_IOS27 ? "ios27 slot: " : "macos slot: ", t);
		}
		menu_diag_line("macos layout: ", macos_layout.state == 1 ? "OK" : macos_layout.state == 0 ?
		    "not read (macos_ufs=1 is not on this image's line)" :
		    "not right: macos_ufs=1 serves no write (safe, not an error)");
	}
	t[0] = 0;
	for (unsigned i = 0; i < menu.nkeys && i < MENU_KEYS_KEPT; i++) {
		const struct menu_input_key *k = &menu.keys[(menu.nkeys - 1 - i) % MENU_KEYS_KEPT];

		menu_put(t, sizeof(t), i ? " " : "");
		menu_put_num(t, sizeof(t), k->scan, 16);
		menu_put(t, sizeof(t), "/");
		menu_put_num(t, sizeof(t), k->ch, 16);
	}
	menu_diag_line("keys, last first: ", menu.nkeys ? t : "none");
	t[0] = 0;
	menu_put_num(t, sizeof(t), SCREEN.width, 10);
	menu_put(t, sizeof(t), "x");
	menu_put_num(t, sizeof(t), SCREEN.height, 10);
	menu_put(t, sizeof(t), ", timeout ");
	menu_put_num(t, sizeof(t), menu.timeout, 10);
	menu_put(t, sizeof(t), " s, idle ");
	menu_put_num(t, sizeof(t), menu.idle, 10);
	menu_put(t, sizeof(t), " s");
	menu_diag_line("screen ", t);
}

static void
menu_leave(int quiet)
{
	menu_fill(0, 0, SCREEN.width, SCREEN.height, MENU_BLACK);
	screen_quiet = quiet;
}

/*
 * 2.9 (boot_menu_hint=1): why the entry did not start, on the screen and not only in the log. The footer draws it in
 * the warning colour for MENU_ALERT_MS; the menu itself stays where it was, so the next stroke is a choice again.
 */
static void
menu_alert(const char *why)
{
	menu.alert[0] = 0;
	if (why != NULL) {
		menu_put(menu.alert, sizeof(menu.alert), why);
	}
	menu.alert_ms = menu_now_ms();
	if (menu.alert[0] != 0) {
		print("boot_menu: on the screen: %s\n", menu.alert);
	}
}

/* What the chosen entry does: 1 -- HakiOS, the start goes on; 0 -- the menu stays. Every other entry resets. */
static int
menu_select(int i, struct payload_info *pi, int quiet, int by_hand, int hold)
{
	struct menu_item *it = &menu.items[i];

	if (it->action != MENU_POWEROFF && menu.poweroff_armed) {
		menu.poweroff_armed = 0;
	}
	menu.alert[0] = 0;              /* (a new choice: the last one's reason is not about this one) */
	switch (it->action) {
	case MENU_IOS:
	case MENU_IOS_SAFE:
		print("boot_menu: chosen: %s%s\n", it->label, hold ? " (Power held)" : "");
		standalone_by_hand = by_hand;   /* (counted by boot_tries, but not sent elsewhere: notes/m3-bcb/API.md) */
		/*
		 * 2.9 (boot_menu_safe=1): Safe Mode -- its own entry, or the hold on the plain one. The image's line without the
		 * words that touch the phone's hardware, and XNU's -x (hkcmd.h); nothing of the image itself is touched.
		 */
		if (menu.safe && (it->action == MENU_IOS_SAFE || hold)) {
			safe_mode_ask(it->action == MENU_IOS_SAFE ? "its own entry" : "Power held");    /* (the line: loader.c) */
		}
		menu_leave(quiet);
		return 1;
	case MENU_IOS27:
	case MENU_MACOS: {
		struct hkboot_slot *slot = &menu.slot[it->action == MENU_IOS27 ? MENU_SLOT_IOS27 : MENU_SLOT_MACOS];

		if (!slot->valid) {
			print("boot_menu: %s: no usable slot here (%s): the menu stays\n", it->label,
			    slot->why != NULL ? slot->why : "not probed");
			if (menu.hint) {
				char a[72] = "";

				menu_put(a, sizeof(a), it->label);
				menu_put(a, sizeof(a), ": no slot: ");
				menu_put(a, sizeof(a), slot->why != NULL ? slot->why : "not probed");
				menu_alert(a);
			}
			return 0;
		}
		if (hold) {
			/* (a slot starts its own kernel with its own line: Safe Mode here is iOS 16.5's, said rather than implied) */
			print("boot_menu: %s: Power held, but Safe Mode is iOS 16.5's: started as it is\n", it->label);
		}
		print("boot_menu: chosen: %s: its payload is read and checked first\n", it->label);
		if (!hkboot_load_slot(slot, pi)) {
			print("boot_menu: %s: not loaded: the menu stays, and so does the image's own payload\n", it->label);
			if (menu.hint) {
				char a[72] = "";

				menu_put(a, sizeof(a), it->label);
				menu_put(a, sizeof(a), ": not started: ");
				menu_put(a, sizeof(a), slot->why != NULL ? slot->why : "its payload is not the one its header names");
				menu_alert(a);
			}
			return 0;
		}
		standalone_by_hand = by_hand;
		menu_leave(quiet);
		return 1;
	}
	case MENU_ANDROID:
		print("boot_menu: chosen: %s\n", it->label);
		menu_leave(quiet);
		bcb_menu_android();
		reboot();
		return 0;
	case MENU_RECOVERY: {
		const char *why;

		print("boot_menu: chosen: %s\n", it->label);
		menu_leave(quiet);
		why = bcb_menu_recovery(pi);
		print("boot_menu: recovery: %s\n", why == NULL ? "misc asks for \"boot-recovery\": restarting, ABL starts "
		    "the recovery (PBRP)" : why);
		if (why != NULL) {
			print("boot_menu: recovery: restarting all the same: ABL starts what misc's command says\n");
		}
		flush_log();
		BS->stall(1500000);     /* (a moment to read it on the screen) */
		reboot();
		return 0;
	}
	case MENU_EFI:
		if (it->efi < 0) {
			print("boot_menu: no EFI applications found: nothing to start\n");
			return 0;
		}
		print("boot_menu: chosen: %s\n", it->label);
		menu_leave(quiet);
		if (USB != NULL) {      /* (what is started would inherit a running USB stack) */
			if (USB->abort_xfer != NULL) {
				USB->abort_xfer(USB_EP_OUT);
				USB->abort_xfer(USB_EP_IN);
			}
			print("boot_menu: the loader's USB stack stopped first: %x\n", (uint64_t)USB->stop());
		}
		efi_chain_start(&efi_host, &menu_efi[it->efi], NULL);
		return 0;
	case MENU_DEFAULT:
		it->label[0] = 0;
		menu_put(it->label, sizeof(it->label), "Default: ");
		menu_put(it->label, sizeof(it->label), bcb_menu_default_next());
		print("boot_menu: chosen: %s\n", it->label);
		return 0;
	case MENU_DIAG:
		print("boot_menu: chosen: diagnostics\n");
		menu_diagnostics(pi);
		menu.in_diag = 1;
		return 0;
	case MENU_POWEROFF:
		if (!menu.poweroff_armed) {
			menu.poweroff_armed = 1;
			menu.armed_ms = menu_now_ms();
			print("boot_menu: power off asked: Power again within 5 s powers the phone off\n");
			return 0;
		}
		print("boot_menu: power off confirmed: EfiResetShutdown\n");
		menu_leave(quiet);
		hc_take_back("before the power off");
		flush_log();
		ST->rt->reset_system(2 /* EfiResetShutdown */, 0, 0, NULL);
		for (;;) {
		}
	}
	return 0;
}

static void
menu_key_kept(const struct menu_input_key *k)
{
	menu.keys[menu.nkeys % MENU_KEYS_KEPT] = *k;
	menu.nkeys++;
}

/*
 * boot_menu=1: the menu, until an entry is chosen or the timer chooses the default. Comes back only for HakiOS
 * (the standalone start goes on); every other way out is a reset or the power off.
 */
static void
boot_menu(struct payload_info *pi)
{
	const char *cmdline = pi->cmdline;
	menu_text_input *in = (menu_text_input *)ST->con_in;
	struct menu_input_key k;
	uint64_t v, start, now;
	int quiet = screen_quiet, android;

	if (!aud_word(cmdline, "boot_menu=1")) {
		return;
	}
	memset(&menu, 0, sizeof(menu));
	menu.timeout = MENU_TIMEOUT_DEFAULT;
	if (cmdline_number(cmdline, "boot_menu_timeout=", &v)) {
		if (v == 0) {
			print("boot_menu: boot_menu_timeout=0 is not taken (the phone would wait for a key for good): %d s\n",
			    (uint64_t)MENU_TIMEOUT_DEFAULT);
		} else if (v > MENU_TIMEOUT_MAX) {
			print("boot_menu: boot_menu_timeout=%d: %d s at most\n", v, (uint64_t)MENU_TIMEOUT_MAX);
			menu.timeout = MENU_TIMEOUT_MAX;
		} else {
			menu.timeout = (unsigned)v;
		}
	}
	menu.idle = MENU_IDLE_DEFAULT;
	if (cmdline_number(cmdline, "boot_menu_idle=", &v)) {
		if (v == 0 || v > MENU_TIMEOUT_MAX) {
			print("boot_menu: boot_menu_idle=%d is not taken: %d s\n", v, (uint64_t)MENU_IDLE_DEFAULT);
		} else {
			menu.idle = (unsigned)v;
		}
	}
	android = aud_word(cmdline, "boot_menu_default=android");
	menu.multi = aud_word(cmdline, "boot_menu_multi=1");
	/*
	 * 2.9: the four pieces of it, each behind its own word, and boot_menu29=1 for all of them at once (the one line to
	 * add to an image that wants the whole of it). With none of them here the menu below is 2.8's.
	 */
	{
		int all29 = aud_word(cmdline, "boot_menu29=1");

		menu.hint = all29 || aud_word(cmdline, "boot_menu_hint=1");
		menu.safe = all29 || aud_word(cmdline, "boot_menu_safe=1");
		menu.sum = all29 || aud_word(cmdline, "boot_menu_sum=1");
		menu.kstate.pause_first = all29 || aud_word(cmdline, "boot_menu_pause_key=1");
		menu.kstate.hold_ms = menu.safe ? MENU_HOLD_MS : 0;
		if (menu.hint) {
			/* (the words of the image's own line that touch the phone's hardware: shown, not judged) */
			hk_risky_list(cmdline, menu.options, sizeof(menu.options), &menu.noptions);
		}
		print("boot_menu: 2.9: hints %s, pause on the first key %s, Safe Mode %s, sums %s; %d hardware words\n",
		    menu.hint ? "on" : "off", menu.kstate.pause_first ? "on" : "off", menu.safe ? "on" : "off",
		    menu.sum ? "on" : "off", (uint64_t)menu.noptions);
		if (menu.noptions != 0) {
			print("boot_menu: the image's own line touches the hardware: %s\n", menu.options);
		}
	}
	menu.row = MENU_ROW;
	if (!menu.multi) {
		if (!android && !aud_word(cmdline, "boot_menu_default=ios") &&
		    cmdline_number(cmdline, "boot_menu_default=", &v)) {
			print("boot_menu: boot_menu_default= is neither ios nor android: ios\n");
		}
		menu_add(MENU_IOS, 0, "HakiOS (iOS)", NULL);
		menu_add(MENU_ANDROID, 0, "Android", NULL);
	} else {
		/* the Tri-Boot's three systems: the image's own payload, and the two HKBOOT01 slots (hkboot.h) */
		menu_add(MENU_IOS, 0, "iOS 16.5 (HakiOS)", NULL);
		if (menu.safe) {
			/* (2.9: the same payload, started with the image's line minus its hardware words, and XNU's -x) */
			menu_add(MENU_IOS_SAFE, 0, "iOS 16.5 (Safe Mode)", NULL);
		}
		hkboot_probe_slot("ios27", HKBOOT_SLOT_IOS27_LBA, HKBOOT_SLOT_IOS27_MAX, &menu.slot[MENU_SLOT_IOS27]);
		hkboot_probe_slot("macos", HKBOOT_SLOT_MACOS_LBA, HKBOOT_SLOT_MACOS_MAX, &menu.slot[MENU_SLOT_MACOS]);
		menu_add(MENU_IOS27, 0, menu_slot_label(MENU_SLOT_IOS27, "iOS 27 (HakiOS)"),
		    menu.slot[MENU_SLOT_IOS27].valid ? NULL : " [no slot]");
		menu_add(MENU_MACOS, 0, menu_slot_label(MENU_SLOT_MACOS, "macOS 13.4 (HakiOS)"),
		    menu.slot[MENU_SLOT_MACOS].valid ? NULL : " [no slot]");
		menu_add(MENU_ANDROID, 0, "Android", NULL);
		menu_add(MENU_RECOVERY, 0, "Recovery (PBRP)", NULL);
	}
	if (aud_word(cmdline, "boot_menu_efi=1")) {
		struct efi_chain_diag diag;

		efi_chain_host_init(cmdline);
		if (aud_word(cmdline, "boot_efi_connect=1")) {
			efi_chain_connect(&efi_host);
		}
		efi_chain_diag(&efi_host, &diag);
		menu.efi_found = efi_chain_scan(&efi_host, menu_efi, EFI_CHAIN_MAX);
		if (menu.efi_found < 0) {
			menu.efi_found = 0;
		}
		for (int i = 0; i < menu.efi_found && i < BOOT_MENU_EFI_MAX; i++) {
			menu_add(MENU_EFI, i, "EFI: ", menu_efi[i].label);
		}
		if (menu.efi_found == 0) {
			menu_add(MENU_EFI, -1, "EFI: none found", NULL);
		}
		if (menu.efi_found > BOOT_MENU_EFI_MAX) {
			print("boot_menu: %d EFI applications found, the first %d shown\n", (uint64_t)menu.efi_found,
			    (uint64_t)BOOT_MENU_EFI_MAX);
		}
	}
	if (aud_word(cmdline, "boot_menu_bcb=1")) {
		menu_add(MENU_DEFAULT, 0, "Default: ", bcb_menu_default_name());
	}
	menu_add(MENU_DIAG, 0, "Diagnostics", NULL);
	if (aud_word(cmdline, "boot_menu_poweroff=1")) {
		menu_add(MENU_POWEROFF, 0, "Power Off", NULL);
	}
	if (!menu.multi) {
		menu.def = menu.cursor = android ? 1 : 0;
	} else {
		int want = -1;

		if (android) {
			want = menu_index(MENU_ANDROID);
		} else if (aud_word(cmdline, "boot_menu_default=ios27")) {
			want = menu_index(MENU_IOS27);
		} else if (aud_word(cmdline, "boot_menu_default=macos")) {
			want = menu_index(MENU_MACOS);
		} else if (cmdline_number(cmdline, "boot_menu_default=", &v) &&
		    !aud_word(cmdline, "boot_menu_default=ios") && !aud_word(cmdline, "boot_menu_default=ios16")) {
			print("boot_menu: boot_menu_default= is neither ios16 (ios), ios27, macos nor android: iOS 16.5\n");
		}
		if (want >= 0 && (menu.items[want].action == MENU_IOS27 || menu.items[want].action == MENU_MACOS)) {
			int slot = menu.items[want].action == MENU_IOS27 ? MENU_SLOT_IOS27 : MENU_SLOT_MACOS;

			if (!menu.slot[slot].valid) {
				print("boot_menu: boot_menu_default= names %s, whose slot is not usable: iOS 16.5\n",
				    menu.items[want].label);
				want = -1;
			}
		}
		if (want < 0) {
			want = menu_index(MENU_IOS);
		}
		menu.def = menu.cursor = want >= 0 ? want : 0;
		/*
		 * More than six entries do not fit in 150-pixel rows over the footer band (eight or nine of the Tri-Boot's
		 * are what this is for): 110 pixels, and fewer only where the screen itself is shorter.
		 */
		if (menu.count > 6) {
			uint32_t room = SCREEN.height > MENU_ITEMS_Y + MENU_FOOTER + 16 ?
			    SCREEN.height - MENU_ITEMS_Y - MENU_FOOTER - 16 : 0;

			menu.row = MENU_ROW_MULTI;
			if (room / (uint32_t)menu.count < menu.row) {
				menu.row = room / (uint32_t)menu.count;
			}
			if (menu.row < MENU_ROW_MIN) {
				menu.row = MENU_ROW_MIN;
			}
			print("boot_menu: %d entries: rows of %d px\n", (uint64_t)menu.count, (uint64_t)menu.row);
		}
	}
	menu.rgb = GOP != NULL && SCREEN.base == GOP->mode->fb_base && GOP->mode->info->pixel_format == 0;

	print("boot_menu=1: %d entries; %s in %d s unless a key\n", (uint64_t)menu.count, menu.items[menu.def].label,
	    (uint64_t)menu.timeout);
	for (int i = 0; i < menu.count; i++) {
		print("boot_menu: entry %d: %s\n", (uint64_t)i, menu.items[i].label);
	}
	if (in == NULL || in->read_key_stroke == NULL) {
		print("boot_menu: no console input: only the timer chooses\n");
		in = NULL;
	}

	/* Keys from before the menu (held through the logo, a bounce of Power) are not choices: dropped, logged */
	for (start = menu_now_ms(); in != NULL && menu_now_ms() - start < MENU_DRAIN_MS;) {
		while (!EFI_ERROR(in->read_key_stroke(in, &k))) {
			print("boot_menu: dropped a key from before the menu: scan %x char %x\n", (uint64_t)k.scan,
			    (uint64_t)k.ch);
		}
		BS->stall(10000);
	}

	if (SCREEN.base != 0 && PLAT != &platform_qemu_virt) {
		screen_quiet = 1;       /* (the console's text would land on the menu; QEMU's goes to the serial line too) */
	}
	now = menu_now_ms();
	menu.timer_on = 1;
	menu.deadline_ms = now + (uint64_t)menu.timeout * 1000;
	menu.last_key_ms = now;
	menu.shown_s = now / 1000;
	menu_draw();
	print("boot_menu: shown, cursor on %s\n", menu.items[menu.cursor].label);
	flush_log();

	for (;;) {
		wdt_pet();
		now = menu_now_ms();
		if (in != NULL && !EFI_ERROR(in->read_key_stroke(in, &k))) {
			menu_key_kept(&k);
			print("boot_menu: key scan %x char %x\n", (uint64_t)k.scan, (uint64_t)k.ch);
			menu.last_key_ms = now;
			/*
			 * What the stroke means is hkmenu.h's to say (one function, and the one a host test drives): in 2.8 the loop
			 * below decided all of it itself, and with neither of 2.9's two arguments it still answers the same for
			 * every key -- the timer stops on any stroke, up and down move, Enter selects.
			 */
			{
				enum hk_menu_act act;

				menu.kstate.timer_on = menu.timer_on;
				menu.kstate.in_diag = menu.in_diag;
				act = hk_menu_key(&menu.kstate, k.scan, k.ch, now);
				if (menu.timer_on && !menu.kstate.timer_on) {
					print("boot_menu: a key: the timer is off (idle %d s)\n", (uint64_t)menu.idle);
				}
				menu.timer_on = menu.kstate.timer_on;
				menu.in_diag = menu.kstate.in_diag;
				switch (act) {
				case HK_MENU_ACT_PAUSE:
					print("boot_menu: boot_menu_pause_key=1: the timer is stopped, and the menu waits\n");
					break;
				case HK_MENU_ACT_DIAG_BACK:
					break;
				case HK_MENU_ACT_UP:
				case HK_MENU_ACT_DOWN:
					menu.cursor = (menu.cursor + (act == HK_MENU_ACT_UP ? menu.count - 1 : 1)) % menu.count;
					if (menu.poweroff_armed) {
						menu.poweroff_armed = 0;
						print("boot_menu: power off not confirmed\n");
					}
					print("boot_menu: cursor on %s\n", menu.items[menu.cursor].label);
					break;
				case HK_MENU_ACT_SELECT:
				case HK_MENU_ACT_SELECT_SAFE:
					if (menu_select(menu.cursor, pi, quiet, 1, act == HK_MENU_ACT_SELECT_SAFE)) {
						return;
					}
					break;
				case HK_MENU_ACT_NONE:
				default:
					print("boot_menu: that key does nothing here\n");
					break;
				}
			}
			menu_draw();
		} else if (menu.timer_on && now >= menu.deadline_ms) {
			print("boot_menu: the timer: %s\n", menu.items[menu.def].label);
			if (menu_select(menu.def, pi, quiet, 0, 0)) {
				return;
			}
		} else if (!menu.timer_on && now - menu.last_key_ms >= (uint64_t)menu.idle * 1000) {
			print("boot_menu: no key for %d s: %s\n", (uint64_t)menu.idle, menu.items[menu.def].label);
			menu.in_diag = 0;
			menu.kstate.in_diag = 0;
			if (menu_select(menu.def, pi, quiet, 0, 0)) {
				return;
			}
		}
		if (menu.poweroff_armed && menu_now_ms() - menu.armed_ms >= MENU_CONFIRM_MS) {
			menu.poweroff_armed = 0;
			print("boot_menu: power off not confirmed in 5 s\n");
			menu_draw_footer();
		}
		if (menu.timer_on && now / 1000 != menu.shown_s) {
			menu.shown_s = now / 1000;
			menu_draw_footer();
		}
		BS->stall(MENU_POLL_US);
	}
}
