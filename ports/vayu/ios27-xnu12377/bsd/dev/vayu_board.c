/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * VAYU (POCO X3 Pro): where the vayu drivers start (sys/vayu_12377_abi.h). bsd_init.c calls vayu_hooks_run() at its two
 * fixed points; every driver's VAYU_HOOK() record is in one section, and runs from here in link order. Touches no
 * hardware itself. Owner: A-K0 (the integrator).
 *
 * A-D17 (the sensors on the SLPI and GNSS on the modem) adds no line here: both bring their own VAYU_HOOK records
 * (bsd/dev/vayu_slpi.c, bsd/dev/vayu_gnss.c), and a hook starts a thread instead of working in this one, so the hooks
 * after it are not held up. Their gate is their own argument on top of vayu27=1 (vayu_sensors27=1,
 * vayu_gnss27=1), and both take their hardware from the processor beside ours -- PAS, GLINK and QRTR for the sensors,
 * the modem's router for GNSS -- so their lines in bsd/conf/files come after every other driver's, which is what puts
 * them last in link order here: moving that block above another driver's is the one way to get them started before the
 * base they wait for.
 * i27-04 (the Wi-Fi WCN3990, the Bluetooth WCN3998 and the modem's clients) adds no line here either: its three entry
 * points are VAYU_HOOK records of their own -- bsd/dev/vayu_wifi27_deps.c (wifi27), bsd/dev/vayu_bt.c (bt) and
 * bsd/dev/vayu_modem.c (modem) -- and its clients (ipa, cell, sms, voice, wifi) are started by the modem's step 3
 * behind vayu_modem27_clients=1, not by a phase.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/vayu_12377_abi.h>
#include <pexpert/pexpert.h>

extern const struct vayu_hook vayu_hooks_start[] __SECTION_START_SYM(VAYU_HOOK_SEGMENT, VAYU_HOOK_SECTION);
extern const struct vayu_hook vayu_hooks_end[] __SECTION_END_SYM(VAYU_HOOK_SEGMENT, VAYU_HOOK_SECTION);

/* The section exists even with no driver in it: bsd_init.c's call then finds nothing to run. */
static __used __attribute__((section(VAYU_HOOK_SEGMENT "," VAYU_HOOK_SECTION)))
const struct vayu_hook __vayu_hook_none = { 0, "none", NULL };

bool
vayu_arg(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

bool
vayu27_enabled(void)
{
	static int known = -1;

	if (known < 0) {
		known = vayu_arg("vayu27") ? 1 : 0;
	}
	return known == 1;
}

bool
vayu_apps27_enabled(void)
{
	static int known = -1;

	if (known < 0) {
		known = (vayu27_enabled() && vayu_arg("vayu_apps27_fix")) ? 1 : 0;
	}
	return known == 1;
}

/* F43-06: vayu_i27_f43=1 umbrella (cached once like vayu27_enabled; explicit =0 overrides). */
bool
vayu_i27_f43_on(void)
{
	static int known = -1;

	if (known < 0) {
		known = (vayu27_enabled() && vayu_arg("vayu_i27_f43")) ? 1 : 0;
	}
	return known == 1;
}

/* F43-06: vayu_cell27_data=1 umbrella (active ONLY when vayu27=1 && vayu_cell27=1; explicit =0 overrides). */
bool
vayu_cell27_data_on(void)
{
	static int known = -1;

	if (known < 0) {
		uint32_t c27 = 0, d27 = 0;
		bool has_c27 = PE_parse_boot_argn("vayu_cell27", &c27, sizeof(c27)) && c27 == 1;
		bool has_d27 = PE_parse_boot_argn("vayu_cell27_data", &d27, sizeof(d27)) && d27 == 1;
		known = (vayu27_enabled() && has_c27 && has_d27) ? 1 : 0;
	}
	return known == 1;
}

bool
vayu_arg_or(const char *name, bool umbrella_implied)
{
	uint32_t value = 0;

	if (PE_parse_boot_argn(name, &value, sizeof(value))) {
		return value != 0;
	}
	return umbrella_implied;
}

bool
vayu_arg_eq1_or(const char *name, bool umbrella_implied)
{
	uint32_t value = 0;

	if (PE_parse_boot_argn(name, &value, sizeof(value))) {
		return value == 1;
	}
	return umbrella_implied;
}

/* osfmk/arm64/machine_routines.c, osfmk/arm64/locore.s; boot argument vayu_fast_clock_trap=1 */
extern int vayu_fast_clock_trap;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, fast_clock_trap, CTLFLAG_RW | CTLFLAG_LOCKED, &vayu_fast_clock_trap, 0,
    "1: the EL0 vector answers the mach absolute and continuous time traps itself");

void
vayu_hooks_run(enum vayu_phase phase)
{
	const char *what = phase == VAYU_PHASE_BEFORE_ROOT ? "before root" : "after devfs";
	unsigned int ran = 0;

	if (!vayu27_enabled()) {
		printf("VAYU: %s: no hook runs without vayu27=1\n", what);
		return;
	}
	for (const struct vayu_hook *h = vayu_hooks_start; h < vayu_hooks_end; h++) {
		if (h->vh_phase != (uint32_t)phase || h->vh_fn == NULL) {
			continue;
		}
		printf("VAYU: %s: %s\n", what, h->vh_name);
		h->vh_fn();
		ran++;
	}
	printf("VAYU: %s: %u hook(s), ABI %d, vayu27=%d\n", what, ran, VAYU_12377_ABI_VERSION, vayu27_enabled());
}
