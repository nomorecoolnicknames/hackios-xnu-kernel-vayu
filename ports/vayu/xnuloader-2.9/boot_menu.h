/*
 * The boot menu of a standalone start (boot_menu=1): what it needs from UEFI and from the other parts of the
 * loader. boot_menu.c is compiled as part of loader.c (included by it, like bcb.h), after everything it calls.
 *
 * What the other entries' parts provide, defined before boot_menu.c is included:
 *
 *   EFI applications (efi_chainload.h, m2: notes/m2-efi/API.md), with boot_menu_efi=1: efi_chain_host_init(),
 *     efi_chain_diag(), efi_chain_scan() once as the menu comes up, efi_chain_start() for the one chosen (never
 *     returns: a cold reset whatever happens)
 *   misc's boot control block (loader.c, m3: notes/m3-bcb/API.md): bcb_menu_android() (never returns),
 *     bcb_menu_default_name() / bcb_menu_default_next() with boot_menu_bcb=1, bcb_menu_read() for the
 *     diagnostics, standalone_by_hand (set when HakiOS is chosen with a key: counted, never sent elsewhere)
 *
 * Loader 2.8, with boot_menu_multi=1 (the Tri-Boot: iOS 16.5, iOS 27, macOS 13.4):
 *
 *   HKBOOT01 payload slots (hkboot.h): hkboot_probe_slot() once per slot as the menu comes up, its answer kept in
 *     struct hkboot_slot (the label, the size, and why a slot is not usable), hkboot_load_slot() for the one chosen
 *     -- it reads, checks and copies that slot's payload over the running one, and parses it into the menu's own
 *     payload_info, so that the start goes on with iOS 27's or macOS's kernel and arguments
 *   macOS's layout block (loader.c): macos_layout for the diagnostics (whether a write would be served at all)
 *   bcb_menu_recovery() for "Recovery (PBRP)": misc's command set to "boot-recovery" (with bcb_reboot=1) and a
 *     cold reset, so that ABL starts the recovery partition
 *
 * Loader 2.9, the menu's own part of it (boot_menu.c has the arguments; every one of them is off by default, and with
 * none given the menu is 2.8's):
 *
 *   hkmenu.h        what one key stroke means (the timer, the cursor, the choice, and a hold)
 *   hkcmd.h         the words of the image's own line that touch the phone's hardware, for the screen; and the Safe
 *                   Mode line (safe_cmdline_apply(), loader.c)
 *   hksum.h         a slot's sums, and their two lines (loader.c: hkboot_sum_slot(), payload_sum())
 *   hkcheck.h       what a slot's payload and kernel may be, before one byte of them is copied
 */
#ifndef XNULOADER_BOOT_MENU_H
#define XNULOADER_BOOT_MENU_H

/* EFI_SIMPLE_TEXT_INPUT_PROTOCOL: ST->con_in. On vayu the firmware's ButtonsDxe is behind it. */
struct menu_input_key {
	uint16_t scan;
	char16 ch;
};

typedef struct menu_text_input {
	efi_status (EFIAPI *reset)(struct menu_text_input *self, uint8_t extended);
	efi_status (EFIAPI *read_key_stroke)(struct menu_text_input *self, struct menu_input_key *key);
	void *wait_for_key;
} menu_text_input;

/* UEFI scan codes (UEFI 2.x, 12.3: EFI_INPUT_KEY) */
#define MENU_SCAN_UP     0x01
#define MENU_SCAN_DOWN   0x02
#define MENU_SCAN_HOME   0x05
#define MENU_SCAN_DELETE 0x08
#define MENU_SCAN_ESC    0x17

#define BOOT_MENU_EFI_MAX 4

#endif /* XNULOADER_BOOT_MENU_H */
