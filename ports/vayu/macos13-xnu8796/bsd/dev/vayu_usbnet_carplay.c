/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * Kernel glue for Apple CarPlay EP0 role-switch handling (bRequest=0x51) and
 * read-only sysctl `kern.vayu_carplay_state` on POCO X3 Pro (vayu / SM8150).
 *
 * Safety invariants:
 *   - Default-off: when `vayu_carplay` is absent or 0, every hook is a no-op
 *     and `vayu_usbnet_carplay_vendor_req()` returns -1 with zero side effects.
 *   - No DWC3 GCTL.PRTCAPDIR mutation inside EP0 callback.
 *   - No PMIC VBUS register access anywhere in this module.
 *   - OTG role-swap readiness is ONLY signaled when the second explicit opt-in
 *     `vayu_carplay_otg_swap=1` is also present alongside `vayu_carplay=1`.
 */
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/vayu_carplay_proto.h>
#include <sys/vayu_usbnet_carplay.h>

static bool cp_args_parsed;
static vayu_cp_ep0_state_t cp_ep0_state;
static uint32_t cp_log_budget = 8u;

static void
carplay_parse_args(void)
{
	uint32_t cp_val = 0u;
	uint32_t otg_val = 0u;
	bool enabled = false;
	bool otg_swap = false;

	if (cp_args_parsed) {
		return;
	}
	cp_args_parsed = true;

	if (PE_parse_boot_argn("vayu_carplay", &cp_val, sizeof(cp_val)) && cp_val == 1u) {
		enabled = true;
	}
	if (enabled &&
	    PE_parse_boot_argn("vayu_carplay_otg_swap", &otg_val, sizeof(otg_val)) &&
	    otg_val == 1u) {
		otg_swap = true;
	}

	vayu_cp_ep0_init(&cp_ep0_state, enabled, otg_swap);
	if (enabled) {
		printf("vayu-carplay: enabled (otg_swap=%u, gctl=untouched, pmic_vbus=untouched)\n",
		    otg_swap ? 1u : 0u);
	}
}

bool
vayu_usbnet_carplay_wanted(void)
{
	carplay_parse_args();
	return __atomic_load_n(&cp_ep0_state.enabled, __ATOMIC_ACQUIRE) != 0u;
}

bool
vayu_usbnet_carplay_otg_swap_wanted(void)
{
	carplay_parse_args();
	return __atomic_load_n(&cp_ep0_state.otg_swap_enabled, __ATOMIC_ACQUIRE) != 0u;
}

int
vayu_usbnet_carplay_vendor_req(uint8_t type, uint8_t req, uint16_t value,
    uint16_t index, uint16_t wlength, uint8_t *out, uint32_t *out_len)
{
	int rc;

	carplay_parse_args();
	if (__atomic_load_n(&cp_ep0_state.enabled, __ATOMIC_ACQUIRE) == 0u) {
		return -1;
	}

	rc = vayu_carplay_handle_ep0(&cp_ep0_state, type, req, value, index,
	    wlength, out, out_len);
	if (rc == 0 && cp_log_budget > 0u) {
		cp_log_budget--;
		printf("vayu-carplay: EP0 bRequest=0x51 ACKed (count=%llu pending=1 otg_swap_ready=%u; "
		    "DWC3 GCTL & PMIC VBUS untouched)\n",
		    (unsigned long long)__atomic_load_n(&cp_ep0_state.role_switch_count, __ATOMIC_RELAXED),
		    __atomic_load_n(&cp_ep0_state.otg_swap_ready, __ATOMIC_ACQUIRE));
	}
	return rc;
}

void
vayu_usbnet_carplay_reset(void)
{
	carplay_parse_args();
	if (__atomic_load_n(&cp_ep0_state.enabled, __ATOMIC_ACQUIRE) == 0u) {
		return;
	}
	vayu_cp_ep0_reset_pending(&cp_ep0_state);
}

void
vayu_usbnet_carplay_get_state(vayu_cp_sysctl_state_t *out)
{
	if (out == NULL) {
		return;
	}
	carplay_parse_args();
	memset(out, 0, sizeof(*out));
	out->version = VAYU_CP_SYSCTL_VERSION;
	out->size = (uint32_t)sizeof(*out);
	out->enabled = __atomic_load_n(&cp_ep0_state.enabled, __ATOMIC_ACQUIRE);
	out->otg_swap_enabled = __atomic_load_n(&cp_ep0_state.otg_swap_enabled, __ATOMIC_ACQUIRE);
	out->role_switch_pending = __atomic_load_n(&cp_ep0_state.role_switch_pending, __ATOMIC_ACQUIRE);
	out->otg_swap_ready = __atomic_load_n(&cp_ep0_state.otg_swap_ready, __ATOMIC_ACQUIRE);
	out->role_switch_count = __atomic_load_n(&cp_ep0_state.role_switch_count, __ATOMIC_RELAXED);
	out->vendor_req_ignored = __atomic_load_n(&cp_ep0_state.vendor_req_ignored, __ATOMIC_RELAXED);
	out->link_state = (uint32_t)CP_LINK_DETACHED;
	out->flags = VAYU_CP_FLAG_GCTL_UNTOUCHED | VAYU_CP_FLAG_PMIC_UNTOUCHED;
}

static int
sysctl_vayu_carplay_state SYSCTL_HANDLER_ARGS
{
	vayu_cp_sysctl_state_t snap;

	(void)oidp;
	(void)arg1;
	(void)arg2;

	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	vayu_usbnet_carplay_get_state(&snap);
	return SYSCTL_OUT(req, &snap, sizeof(snap));
}

SYSCTL_PROC(_kern, OID_AUTO, vayu_carplay_state,
    CTLTYPE_STRUCT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_vayu_carplay_state, "S,vayu_cp_sysctl_state",
    "HakiOS vayu CarPlay EP0 role-switch and opt-in state");
