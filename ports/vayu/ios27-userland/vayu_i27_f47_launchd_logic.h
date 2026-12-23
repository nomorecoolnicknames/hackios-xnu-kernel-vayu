/*
 * vayu_i27_f47_launchd_logic.h -- Pure freestanding C11 logic for Track F47-06:
 * iOS 27 PID-1-Safe Daemon & MiRemote Registration, /dev/vayu-ir, Settings->About,
 * sapd=2, and LaunchDaemon MachServices / CodeSign / Zero-PAC Invariants.
 *
 * Target: POCO X3 Pro (vayu, SM8150 / Kryo 485 — NO ARMv8.3 PAC hardware),
 *         HakiOS iOS 27 (XNU-12377, iPhoneOS27.2.sdk).
 *
 * Forensic context (i27-f46 bisect):
 *   - i27-f46-nofp-signed.img (which shipped vayu_launchd_merge.f46 + patched
 *     /xpc/launchd.plist with com.hakios.{ctshimd,apphangd,net_test,lsreg27})
 *     bounced PID 1 launchd before USB 5141 stayed up, even after all binaries
 *     were re-signed with Apple codesign (flags=0x2, SHA-256, 16K pages, pac=0).
 *   - i27-f46-bisect-A.img and i27-f46-daily-probe.img (which reverted ONLY
 *     vayu_launchd_merge -> f44 and /xpc/launchd.plist -> clean 718 jobs while
 *     keeping all 17 Zero-PAC f46 binaries) booted 100% cleanly (+127.8s, 55.3C,
 *     RUCA 10/10, Venus SESSION_OPEN[0] OK, AFC rc=0).
 *   - Root causes fixed here:
 *       1. Never auto-inject brand-new com.hakios.* jobs into PID 1's
 *          /System/Library/xpc/launchd.plist under vayu_cell27=1. Spawn
 *          vayu_lsreg and net_test safely from vayu-preboot (just like sweetd,
 *          vayu_lockdown_bridge, and sapd=2) so PID 1 launchd can NEVER abort.
 *       2. Gate opt-in launchd.plist cell daemon registration (ctshimd/apphangd)
 *          strictly behind explicit vayu_f47_cell_daemons=1 (default OFF).
 *       3. Neutralize conflicting stock daemons (CommCenter, callservicesd) by
 *          Label AND MachServices scan, stripping the ENTIRE MachServices dict
 *          (never leaving 25 dangling services), and FAIL-CLOSED refuse ctshimd
 *          if a standalone /System/Library/LaunchDaemons/com.apple.CommCenter.plist
 *          cannot be neutralized before PID 1 launchd starts.
 *       4. Require Apple codesign (flags=0x2, SHA-256, 16K pages, never ldid),
 *          pac_ret=0 & pac_call=0, and MiRemote ATS NSAllowsArbitraryLoads=false
 *          with CFBundleVersion=29.
 *
 * Freestanding C11 guarantees:
 *   - Only <stdbool.h>, <stddef.h>, <stdint.h> (zero libc/ObjC/CF headers).
 *   - Clean under GCC & Clang -std=c11 -ffreestanding -Wall -Wextra -Werror
 *     -Wshadow -Wconversion.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef VAYU_I27_F47_LAUNCHD_LOGIC_H
#define VAYU_I27_F47_LAUNCHD_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* =========================================================================
 * Canonical Paths, Labels, and Constants
 * ========================================================================= */

#define VF47_LAUNCHD_PLIST_PATH        "/System/Library/xpc/launchd.plist"
#define VF47_LAUNCHD_STOCK_PATH        "/System/Library/xpc/launchd.plist.stock"
#define VF47_LAUNCHD_TMP_PATH          "/System/Library/xpc/launchd.plist.tmp"
#define VF47_LAUNCHDAEMONS_DIR         "/System/Library/LaunchDaemons"
#define VF47_LAUNCHDAEMONS_DISABLED    "/System/Library/LaunchDaemons.disabled"

#define VF47_BIN_VAYU_LSREG            "/private/bootstrap/bin/vayu_lsreg"
#define VF47_BIN_NET_TEST              "/private/bootstrap/bin/net_test"
#define VF47_BIN_CTSHIMD               "/private/bootstrap/bin/ctshimd"
#define VF47_BIN_APPHANGD              "/private/bootstrap/bin/apphangd"
#define VF47_BIN_SAPD                  "/private/bootstrap/bin/sapd"

#define VF47_KEY_LSREG27               "/System/Library/LaunchDaemons/com.hakios.lsreg27.plist"
#define VF47_KEY_NET_TEST              "/System/Library/LaunchDaemons/com.hakios.net_test.plist"
#define VF47_KEY_CTSHIMD               "/System/Library/LaunchDaemons/com.hakios.ctshimd.plist"
#define VF47_KEY_APPHANGD              "/System/Library/LaunchDaemons/com.hakios.apphangd.plist"

#define VF47_LABEL_LSREG27             "com.hakios.lsreg27"
#define VF47_LABEL_NET_TEST            "com.hakios.net_test"
#define VF47_LABEL_CTSHIMD             "com.hakios.ctshimd"
#define VF47_LABEL_APPHANGD            "com.hakios.apphangd"

#define VF47_CONFLICT_COMMCENTER_KEY   "/System/Library/LaunchDaemons/com.apple.CommCenter.plist"
#define VF47_CONFLICT_COMMCENTER_LBL   "com.apple.CommCenter"
#define VF47_CONFLICT_CALLSERVICES_KEY "/System/Library/LaunchDaemons/com.apple.telephonyutilities.callservicesd.plist"
#define VF47_CONFLICT_CALLSERVICES_LBL "com.apple.telephonyutilities.callservicesd"

#define VF47_PREBOOT_LSREG_MARKER      "/tmp/.vayu_lsreg27.spawned"
#define VF47_PREBOOT_LSREG_LOG         "/private/var/tmp/vayu-lsreg27.log"
#define VF47_PREBOOT_NETTEST_MARKER    "/tmp/.vayu_net_test27.spawned"
#define VF47_PREBOOT_NETTEST_LOG       "/private/var/tmp/vayu-net-test27.log"
#define VF47_PREBOOT_SAPD_MARKER       "/tmp/.vayu_sapd27.spawned"
#define VF47_PREBOOT_SAPD_LOG          "/private/var/tmp/sapd.log"

#define VF47_MIREMOTE_BUNDLE_ID        "com.hakios.miremote"
#define VF47_MIREMOTE_BUNDLE_VER       29U
#define VF47_LSREG_MAX_ATTEMPTS        6U
#define VF47_LSREG_TOTAL_BUDGET_SEC    90U
#define VF47_LSREG_MOBILE_UID          501U

/* Apple codesign / CodeDirectory requirements for iOS 27 arm64e */
#define VF47_CS_FLAG_ADHOC             0x00000002U
#define VF47_CS_HASHTYPE_SHA1          1U
#define VF47_CS_HASHTYPE_SHA256        2U
#define VF47_CS_PAGE_SIZE_IOS27        16384U

/* Minimum sanity floor on launchd.plist LaunchDaemons count after merge */
#define VF47_LAUNCHD_MIN_JOBS          500U
#define VF47_LAUNCHD_MAX_DROP          16U

#define VF47_CTSHIMD_MACH_COUNT        2U
#define VF47_APPHANGD_MACH_COUNT       10U
#define VF47_TOTAL_CLAIMED_MACH_COUNT  12U
#define VF47_CONFLICT_STOCK_COUNT      2U
#define VF47_STRIP_TRIGGER_KEY_COUNT   5U

static const char *const VF47_CTSHIMD_MACH_SERVICES[VF47_CTSHIMD_MACH_COUNT] = {
	"com.apple.commcenter.coretelephony.xpc",
	"com.apple.commcenter.xpc",
};

static const char *const VF47_APPHANGD_MACH_SERVICES[VF47_APPHANGD_MACH_COUNT] = {
	"com.apple.telephonyutilities.callservicesdaemon.callcapabilities",
	"com.apple.telephonyutilities.callservicesdaemon.callstatecontroller",
	"com.apple.telephonyutilities.callservicesdaemon.callprovidermanager",
	"com.apple.telephonyutilities.callservicesdaemon.conversationmanager",
	"com.apple.telephonyutilities.callservicesdaemon.callhistorymanager",
	"com.apple.telephonyutilities.callservicesdaemon.callhistorycontroller",
	"com.apple.telephonyutilities.callservicesdaemon.momentscontroller",
	"com.apple.telephonyutilities.callservicesdaemon.reportingcontroller",
	"com.apple.telephonyutilities.callservicesdaemon.usernotificationprovider",
	"com.apple.telephonyutilities.callservicesdaemon.neighborhood-activities",
};

static const char *const VF47_CONFLICT_STOCK_KEYS[VF47_CONFLICT_STOCK_COUNT] = {
	VF47_CONFLICT_COMMCENTER_KEY,
	VF47_CONFLICT_CALLSERVICES_KEY,
};

static const char *const VF47_CONFLICT_STOCK_LABELS[VF47_CONFLICT_STOCK_COUNT] = {
	VF47_CONFLICT_COMMCENTER_LBL,
	VF47_CONFLICT_CALLSERVICES_LBL,
};

/* Every trigger key that MUST be removed when disabling a stock daemon */
static const char *const VF47_STRIP_TRIGGER_KEYS[VF47_STRIP_TRIGGER_KEY_COUNT] = {
	"KeepAlive",
	"MachServices",
	"RunAtLoad",
	"LaunchEvents",
	"EnableTransactions",
};

/* =========================================================================
 * Freestanding String & Boot-Arg Helpers (Zero libc Dependencies)
 * ========================================================================= */

static inline size_t
vf47_strlen(const char *s)
{
	size_t n = 0U;
	if (s == NULL) {
		return 0U;
	}
	while (s[n] != '\0') {
		n++;
	}
	return n;
}

static inline bool
vf47_streq(const char *a, const char *b)
{
	size_t i = 0U;
	if (a == NULL || b == NULL) {
		return false;
	}
	while (a[i] != '\0' && b[i] != '\0') {
		if (a[i] != b[i]) {
			return false;
		}
		i++;
	}
	return a[i] == b[i];
}

static inline bool
vf47_memeq(const char *a, const char *b, size_t n)
{
	for (size_t i = 0U; i < n; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static inline bool
vf47_is_space(char c)
{
	return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

/*
 * Strict token-bounded, last-wins signed integer boot-arg parser.
 * Rejects prefix/suffix partial matches (e.g. "vayu_ir27=1" does NOT match
 * "vayu_ir", and "my_vayu_ir=1" does NOT match "vayu_ir").
 * Supports decimal and 0x-prefixed hex values; rejects trailing garbage.
 */
static inline bool
vf47_bootarg_get_int(const char *bootargs, const char *key, int64_t *out_val)
{
	size_t klen;
	const char *p;
	bool found = false;
	int64_t last_val = 0;

	if (bootargs == NULL || key == NULL || key[0] == '\0') {
		return false;
	}
	klen = vf47_strlen(key);
	p = bootargs;

	while (*p != '\0') {
		const char *tok_start;
		const char *tok_end;
		size_t tlen;

		while (*p != '\0' && vf47_is_space(*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		tok_start = p;
		while (*p != '\0' && !vf47_is_space(*p)) {
			p++;
		}
		tok_end = p;
		tlen = (size_t)(tok_end - tok_start);

		if (tlen > klen + 1U &&
		    tok_start[klen] == '=' &&
		    vf47_memeq(tok_start, key, klen)) {
			const char *v = tok_start + klen + 1U;
			bool neg = false;
			uint64_t acc = 0U;
			bool ok = true;

			if (v < tok_end && *v == '-') {
				neg = true;
				v++;
			} else if (v < tok_end && *v == '+') {
				v++;
			}

			if (v >= tok_end) {
				ok = false;
			} else if (!neg && (tok_end - v) > 2 &&
			    v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
				v += 2;
				while (v < tok_end) {
					unsigned d;
					if (*v >= '0' && *v <= '9') {
						d = (unsigned)(*v - '0');
					} else if (*v >= 'a' && *v <= 'f') {
						d = 10U + (unsigned)(*v - 'a');
					} else if (*v >= 'A' && *v <= 'F') {
						d = 10U + (unsigned)(*v - 'A');
					} else {
						ok = false;
						break;
					}
					if (acc > (UINT64_MAX >> 4)) {
						ok = false;
						break;
					}
					acc = (acc << 4) | (uint64_t)d;
					v++;
				}
			} else {
				while (v < tok_end) {
					unsigned d;
					if (*v < '0' || *v > '9') {
						ok = false;
						break;
					}
					d = (unsigned)(*v - '0');
					if (acc > (UINT64_MAX - (uint64_t)d) / 10U) {
						ok = false;
						break;
					}
					acc = acc * 10U + (uint64_t)d;
					v++;
				}
			}

			if (ok) {
				if (neg) {
					if (acc > (uint64_t)INT64_MAX) {
						continue;
					}
					last_val = -(int64_t)acc;
				} else {
					if (acc > (uint64_t)INT64_MAX) {
						continue;
					}
					last_val = (int64_t)acc;
				}
				found = true;
			}
		}
	}

	if (found && out_val != NULL) {
		*out_val = last_val;
	}
	return found;
}

static inline bool
vf47_bootarg_nonzero(const char *bootargs, const char *key)
{
	int64_t v = 0;
	return vf47_bootarg_get_int(bootargs, key, &v) && (v != 0);
}

static inline bool
vf47_resolve_bool(const char *bootargs, const char *explicit_key, bool default_val)
{
	int64_t v = 0;
	if (vf47_bootarg_get_int(bootargs, explicit_key, &v)) {
		return (v != 0);
	}
	return default_val;
}

/* =========================================================================
 * 1. PID-1-SAFE launchd_merge.f47 Policy (NEVER Auto-Injects into PID 1!)
 * ========================================================================= */

struct vf47_launchd_merge_policy {
	bool merge_enabled;               /* nbdroot_launchd_merge=1 */
	bool register_cell_daemons;       /* STRICTLY opt-in: vayu_f47_cell_daemons=1 ONLY */
	bool register_lsreg_in_launchd;   /* STRICTLY opt-in: vayu_f47_lsreg_launchd=1 ONLY */
	bool require_roundtrip_validate;  /* ALWAYS true in f47 */
	bool require_zero_mach_dups;      /* ALWAYS true in f47 */
	bool strip_all_disabled_mach;     /* ALWAYS true in f47 */
};

/*
 * Key fix over f46:
 *   In f46, vayu_f46_launchd_daemons_enabled() returned TRUE automatically on
 *   the daily cmdline (vayu_cell27=1 vayu_i27_f43=1 vayu_cell27_data=1), which
 *   blindly injected ctshimd/apphangd/net_test + lsreg27 into PID 1's
 *   /System/Library/xpc/launchd.plist and aborted PID 1 launchd!
 *
 *   In f47:
 *     - register_cell_daemons is STRICTLY OFF by default, even when
 *       vayu_cell27=1 vayu_i27_f43=1 vayu_cell27_data=1 vayu_cell27_outdoor=1
 *       are set! It activates ONLY on explicit vayu_f47_cell_daemons=1
 *       (and explicit =0 always wins).
 *     - register_lsreg_in_launchd is STRICTLY OFF by default (vayu_lsreg is
 *       spawned cleanly from vayu-preboot instead!). Activates ONLY on
 *       explicit vayu_f47_lsreg_launchd=1.
 */
static inline struct vf47_launchd_merge_policy
vf47_resolve_launchd_merge_policy(const char *bootargs)
{
	struct vf47_launchd_merge_policy p;
	p.merge_enabled = vf47_bootarg_nonzero(bootargs, "nbdroot_launchd_merge");
	p.register_cell_daemons = vf47_resolve_bool(bootargs, "vayu_f47_cell_daemons", false);
	p.register_lsreg_in_launchd = vf47_resolve_bool(bootargs, "vayu_f47_lsreg_launchd", false);
	p.require_roundtrip_validate = true;
	p.require_zero_mach_dups = true;
	p.strip_all_disabled_mach = true;
	return p;
}

/* =========================================================================
 * 2. PID-1-SAFE vayu-preboot Detached Spawner Policy (lsreg, net_test, sapd)
 * ========================================================================= */

enum vf47_sapd_trigger {
	VF47_SAPD_OFF = 0,
	VF47_SAPD_BY_SAPD2 = 1,
	VF47_SAPD_BY_VAYU_SAPD27 = 2,
	VF47_SAPD_BY_I27_F38 = 3,
};

struct vf47_preboot_spawn_policy {
	bool preboot_enabled;          /* vayu_preboot=1 */
	bool spawn_lsreg;              /* detached /private/bootstrap/bin/vayu_lsreg --daemon */
	bool spawn_net_test;           /* detached /private/bootstrap/bin/net_test cell-net */
	bool spawn_sapd;               /* detached /private/bootstrap/bin/sapd serve */
	enum vf47_sapd_trigger sapd_trigger;
};

/*
 * Resolves what vayu-preboot (running as uid 0 inside keybagd AFTER PID 1
 * launchd is already up!) should spawn safely:
 *   - spawn_sapd: matches live verified i27_f46_final_5140.log:2430 behavior
 *     (sapd=2, or vayu_sapd27=1, or vayu_i27_f38=1; explicit sapd=0 wins).
 *   - spawn_lsreg: enabled when vayu_preboot=1 AND (vayu_ir=1 || vayu_ir27=1 ||
 *     vayu_lsreg27=1 || vayu_i27_f47=1), UNLESS vayu_lsreg27=0 OR
 *     vayu_f47_preboot_lsreg=0 OR vayu_f47_lsreg_launchd=1 (no double spawn).
 *   - spawn_net_test: enabled when vayu_preboot=1 AND explicit
 *     vayu_f47_preboot_net_test=1 (default OFF on daily until opted in, OR
 *     explicitly disabled if vayu_f47_cell_daemons=1 handles it via launchd).
 */
static inline struct vf47_preboot_spawn_policy
vf47_resolve_preboot_spawns(const char *bootargs)
{
	struct vf47_preboot_spawn_policy s;
	int64_t sapd_val = 0;
	bool has_sapd = false;
	bool ir_any = false;
	bool lsreg_in_launchd = false;
	bool cell_in_launchd = false;

	s.preboot_enabled = vf47_bootarg_nonzero(bootargs, "vayu_preboot");
	s.spawn_lsreg = false;
	s.spawn_net_test = false;
	s.spawn_sapd = false;
	s.sapd_trigger = VF47_SAPD_OFF;

	if (bootargs == NULL) {
		return s;
	}

	/* sapd=2 path (verified in i27_f46_final_5140.log:2430) */
	has_sapd = vf47_bootarg_get_int(bootargs, "sapd", &sapd_val);
	if (has_sapd) {
		if (sapd_val == 2) {
			s.spawn_sapd = true;
			s.sapd_trigger = VF47_SAPD_BY_SAPD2;
		} else {
			s.spawn_sapd = false;
			s.sapd_trigger = VF47_SAPD_OFF;
		}
	} else if (vf47_bootarg_nonzero(bootargs, "vayu_sapd27")) {
		s.spawn_sapd = true;
		s.sapd_trigger = VF47_SAPD_BY_VAYU_SAPD27;
	} else if (vf47_bootarg_nonzero(bootargs, "vayu_i27_f38")) {
		s.spawn_sapd = true;
		s.sapd_trigger = VF47_SAPD_BY_I27_F38;
	}

	if (!s.preboot_enabled) {
		return s;
	}

	lsreg_in_launchd = vf47_bootarg_nonzero(bootargs, "vayu_f47_lsreg_launchd");
	cell_in_launchd = vf47_bootarg_nonzero(bootargs, "vayu_f47_cell_daemons");

	/* MiRemote / vayu_lsreg spawn (100% PID-1-safe) */
	{
		int64_t ir27 = 0, ir_common = 0;
		bool has_ir27 = vf47_bootarg_get_int(bootargs, "vayu_ir27", &ir27);
		bool has_ir = vf47_bootarg_get_int(bootargs, "vayu_ir", &ir_common);
		ir_any = has_ir27 ? (ir27 != 0) : (has_ir && ir_common != 0);
	}
	if (!lsreg_in_launchd) {
		bool lsreg_default = ir_any || vf47_bootarg_nonzero(bootargs, "vayu_i27_f47");
		bool lsreg_want = vf47_resolve_bool(bootargs, "vayu_lsreg27", lsreg_default);
		s.spawn_lsreg = vf47_resolve_bool(bootargs, "vayu_f47_preboot_lsreg", lsreg_want);
	}

	/* net_test detached preboot spawn (opt-in, never collides with launchd) */
	if (!cell_in_launchd) {
		bool nt_want = vf47_resolve_bool(bootargs, "vayu_f47_preboot_net_test", false);
		s.spawn_net_test = vf47_resolve_bool(bootargs, "vayu_net_test27", nt_want);
	}

	return s;
}

/* =========================================================================
 * 3. /dev/vayu-ir Opt-In Policy (Exact Mirror of vayu_ir.c:801-809)
 * ========================================================================= */

struct vf47_ir_cfg {
	bool clk_enabled;     /* vayu_ir_clk=1 (loader votes GCC QUP0 SE1 TCXO) */
	bool pins_enabled;    /* vayu_ir_pins=1 (loader muxes TLMM pins 114-117) */
	bool dev_enabled;     /* vayu_ir27=1 or vayu_ir=1 (vayu_ir27=0 wins) */
	bool hw_fully_wired;  /* clk_enabled && pins_enabled && dev_enabled */
};

static inline struct vf47_ir_cfg
vf47_resolve_ir_cfg(const char *bootargs)
{
	struct vf47_ir_cfg c;
	int64_t ir27 = 0, ir_common = 0;
	bool has_ir27;
	bool has_ir;

	c.clk_enabled = vf47_bootarg_nonzero(bootargs, "vayu_ir_clk");
	c.pins_enabled = vf47_bootarg_nonzero(bootargs, "vayu_ir_pins");
	has_ir27 = vf47_bootarg_get_int(bootargs, "vayu_ir27", &ir27);
	has_ir = vf47_bootarg_get_int(bootargs, "vayu_ir", &ir_common);
	c.dev_enabled = has_ir27 ? (ir27 != 0) : (has_ir && ir_common != 0);
	c.hw_fully_wired = c.clk_enabled && c.pins_enabled && c.dev_enabled;
	return c;
}

/* =========================================================================
 * 4. Settings -> General -> About (libprefs27.f46/f47) Policy
 * ========================================================================= */

struct vf47_prefs27_cfg {
	bool enabled;
	bool guard_seid;          /* ALWAYS true when enabled (even under vayu_cell27=1!) */
	bool guard_postponement;  /* ALWAYS true when enabled (even under vayu_cell27=1!) */
	bool mg_patch;            /* STRICTLY OFF by default (opt-in vayu_about27_mg_patch=1) */
	bool cell27_active;
};

static inline struct vf47_prefs27_cfg
vf47_resolve_prefs27_cfg(const char *bootargs)
{
	struct vf47_prefs27_cfg c;
	bool base_on = vf47_bootarg_nonzero(bootargs, "vayu_prefs27") ||
	    vf47_bootarg_nonzero(bootargs, "vayu_prefs27_f46") ||
	    vf47_bootarg_nonzero(bootargs, "vayu_prefs27_f47");
	bool eff_on = vf47_resolve_bool(bootargs, "vayu_prefs27_f46", base_on);
	eff_on = vf47_resolve_bool(bootargs, "vayu_prefs27_f47", eff_on);

	c.enabled = eff_on;
	c.cell27_active = vf47_bootarg_nonzero(bootargs, "vayu_cell27");
	/* POCO X3 Pro has no Apple Secure Element (SEID) and ctshimd does not
	 * serve CoreTelephony Postponement XPC — guards stay ON even if cell27=1! */
	c.guard_seid = eff_on;
	c.guard_postponement = eff_on;
	c.mg_patch = eff_on && vf47_bootarg_nonzero(bootargs, "vayu_about27_mg_patch");
	return c;
}

/* =========================================================================
 * 5. MachServices Conflict & Fail-Closed Registration Gate
 * ========================================================================= */

static inline bool
vf47_is_ctshimd_mach_service(const char *svc)
{
	if (svc == NULL || svc[0] == '\0') {
		return false;
	}
	for (size_t i = 0U; i < VF47_CTSHIMD_MACH_COUNT; i++) {
		if (vf47_streq(svc, VF47_CTSHIMD_MACH_SERVICES[i])) {
			return true;
		}
	}
	return false;
}

static inline bool
vf47_is_apphangd_mach_service(const char *svc)
{
	if (svc == NULL || svc[0] == '\0') {
		return false;
	}
	for (size_t i = 0U; i < VF47_APPHANGD_MACH_COUNT; i++) {
		if (vf47_streq(svc, VF47_APPHANGD_MACH_SERVICES[i])) {
			return true;
		}
	}
	return false;
}

static inline bool
vf47_is_claimed_mach_service(const char *svc)
{
	return vf47_is_ctshimd_mach_service(svc) || vf47_is_apphangd_mach_service(svc);
}

static inline bool
vf47_is_conflict_stock_label(const char *label)
{
	if (label == NULL || label[0] == '\0') {
		return false;
	}
	for (size_t i = 0U; i < VF47_CONFLICT_STOCK_COUNT; i++) {
		if (vf47_streq(label, VF47_CONFLICT_STOCK_LABELS[i])) {
			return true;
		}
	}
	return false;
}

static inline bool
vf47_is_conflict_stock_key(const char *daemon_key)
{
	if (daemon_key == NULL || daemon_key[0] == '\0') {
		return false;
	}
	for (size_t i = 0U; i < VF47_CONFLICT_STOCK_COUNT; i++) {
		if (vf47_streq(daemon_key, VF47_CONFLICT_STOCK_KEYS[i])) {
			return true;
		}
	}
	return false;
}

/*
 * Fail-closed gate before inserting a HakiOS daemon that owns MachServices
 * previously owned by a stock daemon (CommCenter or callservicesd):
 *   - Every conflicting entry in launchd.plist MUST be neutralized (Disabled=true
 *     AND MachServices completely stripped: remaining_stock_mach == 0).
 *   - If a standalone /System/Library/LaunchDaemons/<stock>.plist exists on
 *     disk outside the cache, it MUST ALSO be neutralized (moved to
 *     LaunchDaemons.disabled/) before installing the HakiOS owner!
 *   - Binary MUST exist & be executable.
 */
struct vf47_mach_install_precheck {
	bool bin_executable;
	bool cache_conflicts_neutralized;
	uint32_t remaining_stock_mach_on_disabled;
	bool standalone_plist_exists;
	bool standalone_plist_neutralized;
};

enum vf47_precheck_err {
	VF47_PRE_OK                     = 0U,
	VF47_PRE_ERR_NO_BINARY          = 1U << 0,
	VF47_PRE_ERR_CACHE_CONFLICT     = 1U << 1,
	VF47_PRE_ERR_DANGLING_MACH      = 1U << 2,
	VF47_PRE_ERR_STANDALONE_ACTIVE  = 1U << 3,
};

static inline uint32_t
vf47_check_safe_mach_install(const struct vf47_mach_install_precheck *c)
{
	uint32_t mask = VF47_PRE_OK;
	if (c == NULL) {
		return VF47_PRE_ERR_NO_BINARY | VF47_PRE_ERR_CACHE_CONFLICT;
	}
	if (!c->bin_executable) {
		mask |= VF47_PRE_ERR_NO_BINARY;
	}
	if (!c->cache_conflicts_neutralized) {
		mask |= VF47_PRE_ERR_CACHE_CONFLICT;
	}
	if (c->remaining_stock_mach_on_disabled != 0U) {
		mask |= VF47_PRE_ERR_DANGLING_MACH;
	}
	if (c->standalone_plist_exists && !c->standalone_plist_neutralized) {
		mask |= VF47_PRE_ERR_STANDALONE_ACTIVE;
	}
	return mask;
}

/*
 * Post-merge sanity check before atomically replacing /System/Library/xpc/launchd.plist.
 * Prevents writing a corrupted, truncated, or duplicate-MachService plist.
 */
struct vf47_plist_write_gate {
	bool roundtrip_parsed_ok;
	uint32_t jobs_before;
	uint32_t jobs_after;
	uint32_t dup_claimed_mach_owners;
	uint32_t disabled_stock_with_mach;
};

enum vf47_write_gate_err {
	VF47_WG_OK                 = 0U,
	VF47_WG_ERR_PARSE          = 1U << 0,
	VF47_WG_ERR_TRUNCATED      = 1U << 1,
	VF47_WG_ERR_DUP_MACH       = 1U << 2,
	VF47_WG_ERR_DANGLING_MACH  = 1U << 3,
};

static inline uint32_t
vf47_validate_plist_write_gate(const struct vf47_plist_write_gate *g)
{
	uint32_t mask = VF47_WG_OK;
	if (g == NULL) {
		return VF47_WG_ERR_PARSE;
	}
	if (!g->roundtrip_parsed_ok) {
		mask |= VF47_WG_ERR_PARSE;
	}
	if (g->jobs_after < VF47_LAUNCHD_MIN_JOBS) {
		mask |= VF47_WG_ERR_TRUNCATED;
	}
	if (g->jobs_before > VF47_LAUNCHD_MAX_DROP &&
	    g->jobs_after < g->jobs_before - VF47_LAUNCHD_MAX_DROP) {
		mask |= VF47_WG_ERR_TRUNCATED;
	}
	if (g->dup_claimed_mach_owners != 0U) {
		mask |= VF47_WG_ERR_DUP_MACH;
	}
	if (g->disabled_stock_with_mach != 0U) {
		mask |= VF47_WG_ERR_DANGLING_MACH;
	}
	return mask;
}

/* =========================================================================
 * 6. iOS 27 arm64e Binary & MiRemote Info.plist Safety Validators
 * ========================================================================= */

struct vf47_macho_audit {
	bool is_arm64e;
	uint32_t pac_ret_count;
	uint32_t pac_call_count;
	bool has_codesig;
	uint32_t cd_flags;         /* MUST have VF47_CS_FLAG_ADHOC (0x2) */
	uint8_t cd_hash_type;      /* MUST be VF47_CS_HASHTYPE_SHA256 (2) */
	uint32_t cd_page_size;     /* MUST be VF47_CS_PAGE_SIZE_IOS27 (16384) */
	uint32_t cd_count;         /* Apple codesign = 1; ldid dual SHA1+SHA256 = 2 */
};

enum vf47_macho_err {
	VF47_MO_OK              = 0U,
	VF47_MO_ERR_ARCH        = 1U << 0,
	VF47_MO_ERR_PAC_RET     = 1U << 1,
	VF47_MO_ERR_PAC_CALL    = 1U << 2,
	VF47_MO_ERR_NO_CODESIG  = 1U << 3,
	VF47_MO_ERR_LDID_FLAGS  = 1U << 4,
	VF47_MO_ERR_HASH_TYPE   = 1U << 5,
	VF47_MO_ERR_PAGE_SIZE   = 1U << 6,
	VF47_MO_ERR_DUAL_CD     = 1U << 7,
};

static inline uint32_t
vf47_validate_macho_audit(const struct vf47_macho_audit *m)
{
	uint32_t mask = VF47_MO_OK;
	if (m == NULL) {
		return VF47_MO_ERR_ARCH | VF47_MO_ERR_NO_CODESIG;
	}
	if (!m->is_arm64e) {
		mask |= VF47_MO_ERR_ARCH;
	}
	if (m->pac_ret_count != 0U) {
		mask |= VF47_MO_ERR_PAC_RET;
	}
	if (m->pac_call_count != 0U) {
		mask |= VF47_MO_ERR_PAC_CALL;
	}
	if (!m->has_codesig) {
		mask |= VF47_MO_ERR_NO_CODESIG;
	} else {
		if ((m->cd_flags & VF47_CS_FLAG_ADHOC) == 0U) {
			mask |= VF47_MO_ERR_LDID_FLAGS;
		}
		if (m->cd_hash_type != VF47_CS_HASHTYPE_SHA256) {
			mask |= VF47_MO_ERR_HASH_TYPE;
		}
		if (m->cd_page_size != VF47_CS_PAGE_SIZE_IOS27) {
			mask |= VF47_MO_ERR_PAGE_SIZE;
		}
		if (m->cd_count != 1U) {
			mask |= VF47_MO_ERR_DUAL_CD;
		}
	}
	return mask;
}

struct vf47_miremote_plist_audit {
	const char *bundle_id;
	uint32_t bundle_version;
	bool ats_present;
	bool ats_allows_arbitrary_loads;  /* MUST be false */
	bool has_icon_2x;
	bool has_icon_3x;
	bool has_category_utilities;
};

enum vf47_miremote_err {
	VF47_MR_OK              = 0U,
	VF47_MR_ERR_BUNDLE_ID   = 1U << 0,
	VF47_MR_ERR_VERSION     = 1U << 1,
	VF47_MR_ERR_ATS_MISSING = 1U << 2,
	VF47_MR_ERR_ATS_OPEN    = 1U << 3,
	VF47_MR_ERR_ICONS       = 1U << 4,
	VF47_MR_ERR_CATEGORY    = 1U << 5,
};

static inline uint32_t
vf47_validate_miremote_plist(const struct vf47_miremote_plist_audit *mr)
{
	uint32_t mask = VF47_MR_OK;
	if (mr == NULL) {
		return VF47_MR_ERR_BUNDLE_ID;
	}
	if (!vf47_streq(mr->bundle_id, VF47_MIREMOTE_BUNDLE_ID)) {
		mask |= VF47_MR_ERR_BUNDLE_ID;
	}
	if (mr->bundle_version != VF47_MIREMOTE_BUNDLE_VER) {
		mask |= VF47_MR_ERR_VERSION;
	}
	if (!mr->ats_present) {
		mask |= VF47_MR_ERR_ATS_MISSING;
	} else if (mr->ats_allows_arbitrary_loads) {
		mask |= VF47_MR_ERR_ATS_OPEN;
	}
	if (!mr->has_icon_2x || !mr->has_icon_3x) {
		mask |= VF47_MR_ERR_ICONS;
	}
	if (!mr->has_category_utilities) {
		mask |= VF47_MR_ERR_CATEGORY;
	}
	return mask;
}

/* =========================================================================
 * 7. Declarative Static Table Self-Validator
 * ========================================================================= */

static inline uint32_t
vf47_self_validate(void)
{
	uint32_t err = 0U;

	/* Verify ctshimd MachServices non-empty and pairwise distinct */
	for (size_t i = 0U; i < VF47_CTSHIMD_MACH_COUNT; i++) {
		if (VF47_CTSHIMD_MACH_SERVICES[i] == NULL ||
		    VF47_CTSHIMD_MACH_SERVICES[i][0] == '\0') {
			err |= (1U << 0);
		}
		for (size_t j = i + 1U; j < VF47_CTSHIMD_MACH_COUNT; j++) {
			if (vf47_streq(VF47_CTSHIMD_MACH_SERVICES[i],
			    VF47_CTSHIMD_MACH_SERVICES[j])) {
				err |= (1U << 1);
			}
		}
	}

	/* Verify apphangd MachServices non-empty, distinct, and disjoint from ctshimd */
	for (size_t i = 0U; i < VF47_APPHANGD_MACH_COUNT; i++) {
		if (VF47_APPHANGD_MACH_SERVICES[i] == NULL ||
		    VF47_APPHANGD_MACH_SERVICES[i][0] == '\0') {
			err |= (1U << 2);
		}
		if (vf47_is_ctshimd_mach_service(VF47_APPHANGD_MACH_SERVICES[i])) {
			err |= (1U << 3);
		}
		for (size_t j = i + 1U; j < VF47_APPHANGD_MACH_COUNT; j++) {
			if (vf47_streq(VF47_APPHANGD_MACH_SERVICES[i],
			    VF47_APPHANGD_MACH_SERVICES[j])) {
				err |= (1U << 4);
			}
		}
	}

	/* Verify MachServices is always included in VF47_STRIP_TRIGGER_KEYS */
	{
		bool has_ms = false;
		for (size_t i = 0U; i < VF47_STRIP_TRIGGER_KEY_COUNT; i++) {
			if (vf47_streq(VF47_STRIP_TRIGGER_KEYS[i], "MachServices")) {
				has_ms = true;
				break;
			}
		}
		if (!has_ms) {
			err |= (1U << 5);
		}
	}

	/* Verify total count consistency */
	if (VF47_CTSHIMD_MACH_COUNT + VF47_APPHANGD_MACH_COUNT != VF47_TOTAL_CLAIMED_MACH_COUNT) {
		err |= (1U << 6);
	}

	return err;
}

#endif /* VAYU_I27_F47_LAUNCHD_LOGIC_H */
