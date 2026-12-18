/*
 * The boot menu's keys, loader 2.9: what one key stroke means to the Tri-Boot's menu -- the timer, the cursor, the
 * choice, and (with boot_menu_safe=1) the hold that makes a choice a Safe Mode one.
 *
 * The menu's loop in boot_menu.c used to decide all of this itself; the decisions are here so that they are one thing
 * to reason about and one thing to test, and so that the two arguments of 2.9 -- boot_menu_pause_key=1 (the first key
 * stops the timer and does nothing else: the phone waits while its owner thinks) and boot_menu_safe=1 (Power twice
 * inside 900 ms is a hold, and a hold on "iOS 16.5" starts it in Safe Mode) -- are the only difference there is:
 * with both of them off this returns exactly what the loop did on its own in 2.8, key for key.
 *
 * Self-contained (uint16_t/uint32_t/uint64_t and nothing else), so that a host test drives the same state machine:
 * a sequence of strokes and milliseconds in, the actions the menu took out.
 */
#ifndef XNULOADER_HKMENU_H
#define XNULOADER_HKMENU_H

#include <stdint.h>

#if defined(__GNUC__)
#define HK_MENU_UNUSED __attribute__((unused))
#else
#define HK_MENU_UNUSED
#endif

/* UEFI 2.x, 12.3: EFI_INPUT_KEY (the same numbers boot_menu.h's MENU_SCAN_UP / MENU_SCAN_DOWN have) */
#define HK_SCAN_UP 0x01
#define HK_SCAN_DOWN 0x02

enum hk_menu_act {
	HK_MENU_ACT_NONE = 0,           /* nothing to do (the stroke was logged all the same) */
	HK_MENU_ACT_PAUSE,              /* boot_menu_pause_key=1: the timer stopped, and that is all */
	HK_MENU_ACT_DIAG_BACK,          /* the diagnostics page: any key goes back to the menu */
	HK_MENU_ACT_UP,
	HK_MENU_ACT_DOWN,
	HK_MENU_ACT_SELECT,             /* this entry, as it is */
	HK_MENU_ACT_SELECT_SAFE,        /* this entry, in Safe Mode (boot_menu_safe=1, the key held) */
};

struct hk_menu_keys {
	int timer_on;                   /* the timer is still counting */
	int pause_first;                /* boot_menu_pause_key=1 */
	int paused;                     /* a stroke has paused the timer */
	int in_diag;
	uint32_t hold_ms;               /* boot_menu_safe=1: 900; 0: a repeated stroke is another press */
	uint64_t last_ms;               /* when the select below was taken */
	uint16_t last_scan, last_ch;
	int pending;                    /* a select was taken, and the same stroke inside hold_ms makes it a hold */
};

/*
 * One stroke (UEFI's scan code and character, and the clock in milliseconds) into what the menu does with it. The
 * timer stops on *any* stroke, as it did in 2.8 -- with pause_first the stroke that stops it is spent on that alone.
 */
static HK_MENU_UNUSED enum hk_menu_act
hk_menu_key(struct hk_menu_keys *k, uint16_t scan, uint16_t ch, uint64_t now)
{
	if (k->in_diag) {
		k->timer_on = 0;
		k->in_diag = 0;
		return HK_MENU_ACT_DIAG_BACK;
	}
	if (k->timer_on && k->pause_first && !k->paused) {
		k->timer_on = 0;
		k->paused = 1;
		return HK_MENU_ACT_PAUSE;
	}
	k->timer_on = 0;
	if (scan == HK_SCAN_UP || scan == HK_SCAN_DOWN) {
		k->pending = 0;
		return scan == HK_SCAN_UP ? HK_MENU_ACT_UP : HK_MENU_ACT_DOWN;
	}
	if (scan == 0 && (ch == '\r' || ch == '\n' || ch == ' ')) {
		if (k->hold_ms != 0 && k->pending && scan == k->last_scan && ch == k->last_ch &&
		    now >= k->last_ms && now - k->last_ms <= (uint64_t)k->hold_ms) {
			k->pending = 0;         /* (the hold is this one stroke's: a third is another press) */
			return HK_MENU_ACT_SELECT_SAFE;
		}
		k->pending = 1;
		k->last_ms = now;
		k->last_scan = scan;
		k->last_ch = ch;
		return HK_MENU_ACT_SELECT;
	}
	return HK_MENU_ACT_NONE;
}

#endif /* XNULOADER_HKMENU_H */
