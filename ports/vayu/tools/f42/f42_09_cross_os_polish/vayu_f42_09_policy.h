/*
 * vayu_f42_09_policy.h -- Cross-OS Polish Freestanding C11 Policy & Verification Header (F42-09)
 *
 * Covers:
 *   1. Strict Russian-Only MinCifry RUCA v2 (`vayu_ruca_scoped=2`) fail-strict Seatbelt EPERM
 *      resolution + global TrustStore prohibition guard (iOS 16.5 + iOS 27).
 *   2. iOS 27 AirDrop (`awdl0` + `vayu_bt_adv_bridge` + `bluetoothd` + `sharingd` + `rapportd`
 *      + `mDNSResponder.reloaded`) boot-arg, launchd & calm27 gating logic.
 *   3. iOS 16.5 Touch ID BFU override (`vayu_bio_bfu_ok=0` precedence over `vayu_bio_unlock_f41=1`)
 *      and `kHKBioUnlock` no-passcode / strict-BFU policy evaluator.
 *   4. iOS 27 `vayu_cam27` / `vayu_bio27` safety arbiter & cmdline budget checker (<= 3950 B).
 *
 * Pure freestanding C11: zero libc/heap/platform dependencies, zero secrets, zero gamepad code.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _VAYU_F42_09_POLICY_H_
#define _VAYU_F42_09_POLICY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vayu_ruca_policy.h"
#include "vayu_f41_conn_logic.h"

/* ============================================================================================
 * 1. Strict Russian-Only MinCifry RUCA v2 (iOS 16.5 + iOS 27)
 * ============================================================================================ */

/*
 * Resolve effective RUCA mode from kern.bootargs (or Seatbelt EPERM error).
 *
 * SECURITY FIX (F42-09):
 *   In F41-09 inject_ruca.c, when sysctlbyname("kern.bootargs") failed with EPERM inside a
 *   Seatbelt sandbox (e.g. com.apple.WebKit.Networking / MobileSafari / bank apps), it returned
 *   VAYU_RUCA_MODE_RU_TLD (1), silently downgrading `vayu_ruca_scoped=2` to broad TLD mode!
 *   F42-09 fails STRICT: on EPERM (when dyld loaded libhakios.ruca.dylib because init/preboot
 *   explicitly enabled it), return VAYU_RUCA_MODE_STRICT_RU (2) so sandboxed processes NEVER
 *   accept MinCifry CA outside the explicit Russian gov/bank/NSPK allowlist!
 *   On any non-EPERM sysctl error, fail CLOSED (VAYU_RUCA_MODE_OFF = 0).
 */
static inline uint32_t
vayu_f42_ruca_resolve_mode(bool sysctl_ok, int sysctl_errno, int eperm_val,
    const char *bootargs)
{
	if (!sysctl_ok) {
		if (sysctl_errno == eperm_val) {
			return VAYU_RUCA_MODE_STRICT_RU; /* Fail-strict (Mode 2), NEVER Mode 1 */
		}
		return VAYU_RUCA_MODE_OFF;
	}
	uint32_t m = vayu_ruca_parse_bootarg(bootargs, "vayu_ruca_scoped");
	if (m > VAYU_RUCA_MODE_STRICT_RU) {
		m = VAYU_RUCA_MODE_STRICT_RU;
	}
	return m;
}

static inline bool
vayu_f42_str_contains_ci(const char *haystack, const char *needle)
{
	if (haystack == NULL || needle == NULL || needle[0] == '\0') {
		return false;
	}
	for (size_t i = 0; haystack[i] != '\0'; i++) {
		size_t j = 0;
		while (needle[j] != '\0' && haystack[i + j] != '\0') {
			unsigned char a = (unsigned char)haystack[i + j];
			unsigned char b = (unsigned char)needle[j];
			if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
			if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
			if (a != b) break;
			j++;
		}
		if (needle[j] == '\0') return true;
	}
	return false;
}

/*
 * Guard against accidental global installation of MinCifry root CA via .mobileconfig or
 * global iOS TrustStore databases. Returns true if a path is FORBIDDEN for RUCA installation.
 */
static inline bool
vayu_f42_ruca_is_forbidden_global_target(const char *path)
{
	if (path == NULL || path[0] == '\0') return true;
	if (vayu_f42_str_contains_ci(path, ".mobileconfig")) return true;
	if (vayu_f42_str_contains_ci(path, "TrustStore.sqlite3")) return true;
	if (vayu_f42_str_contains_ci(path, "/trustd/")) return true;
	if (vayu_f42_str_contains_ci(path, "/Keychains/")) return true;
	if (vayu_f42_str_contains_ci(path, "ConfigurationProfiles")) return true;
	return false;
}

/*
 * Check whether an i27/i16 process name is allowed to receive libhakios.ruca.dylib via
 * kern.exec_inject. System security/signing/launchd/trustd daemons MUST NEVER be injected.
 */
static inline bool
vayu_f42_ruca_inject_target_allowed(const char *proc_name)
{
	static const char *const kAllowedProcs[] = {
		"MobileSafari",
		"SafariViewService",
		"com.apple.WebKit.Networking",
		"nsurlsessiond",
		"Sileo",
		"ruca_selftest",
	};
	if (proc_name == NULL || proc_name[0] == '\0') return false;
	size_t plen = vayu_ruca_cstr_len(proc_name);
	for (size_t i = 0; i < sizeof(kAllowedProcs) / sizeof(kAllowedProcs[0]); i++) {
		size_t alen = vayu_ruca_cstr_len(kAllowedProcs[i]);
		if (plen == alen && vayu_ruca_mem_eq(proc_name, kAllowedProcs[i], alen)) {
			return true;
		}
	}
	return false;
}

/* ============================================================================================
 * 2. Cross-OS iOS 27 AirDrop (awdl0 + vayu_bt_adv_bridge + launchd/calm27) Gating
 * ============================================================================================ */

struct vayu_f42_i27_airdrop_cfg {
	bool     vayu27_on;
	bool     wifi_en0_live;         /* vayu_wifi27=1 && (vayu_modem27_clients=1 || vayu_cell27=1) */
	bool     bt_hci_live;           /* vayu_bt27=1 && vayu_bt>=9 */
	bool     bt_ble_fix_on;         /* vayu_bt_ble_fix=1 */
	bool     bt_adv_bridge_on;      /* 0xfce9/0xfd54 -> legacy LE 0x2006/0x2008/0x200a */
	uint32_t bt_adv_bridge_mode;    /* 0, 1, or 2 */
	bool     bt_airpods_on;         /* vayu_bt_airpods=1 */
	struct vayu_f41_awdl_flags awdl;/* awdl_on, awdl_tx_on, awdl_ipv6_on */
	bool     launchd_merge_on;      /* nbdroot_launchd_merge=1 */
	bool     airdrop_stack_ready;   /* all prerequisites satisfied cleanly */
	uint32_t missing_mask;
};

enum vayu_f42_airdrop_missing_bits {
	VAYU_F42_AD_MISS_WIFI_EN0       = (1u << 0),
	VAYU_F42_AD_MISS_BT_HCI         = (1u << 1),
	VAYU_F42_AD_MISS_BT_BLE_FIX     = (1u << 2),
	VAYU_F42_AD_MISS_ADV_BRIDGE     = (1u << 3),
	VAYU_F42_AD_MISS_AWDL_IFACE     = (1u << 4),
	VAYU_F42_AD_MISS_AWDL_TX_IPV6   = (1u << 5),
	VAYU_F42_AD_MISS_LAUNCHD_MERGE  = (1u << 6),
};

/* Exact last-wins presence + value parser for uint32 boot-args. */
static inline bool
vayu_f42_find_bootarg_u32(const char *bootargs, const char *name, uint32_t *out)
{
	if (bootargs == NULL || name == NULL) return false;
	size_t nlen = vayu_ruca_cstr_len(name);
	if (nlen == 0U) return false;

	bool found = false;
	uint32_t result = 0U;
	const char *p = bootargs;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
		if (*p == '\0') break;
		const char *e = p;
		while (*e != '\0' && *e != ' ' && *e != '\t' && *e != '\n' && *e != '\r') e++;
		size_t tlen = (size_t)(e - p);
		if (tlen > nlen + 1U && vayu_ruca_mem_eq(p, name, nlen) && p[nlen] == '=') {
			const char *q = p + nlen + 1U;
			uint32_t v = 0U;
			bool any_digit = false;
			bool overflow = false;
			while (q < e && *q >= '0' && *q <= '9') {
				if (v > 429496729U) { overflow = true; break; }
				v = v * 10U + (uint32_t)(*q - '0');
				any_digit = true;
				q++;
			}
			if (any_digit && !overflow && q == e) {
				found = true;
				result = v;
			}
		}
		p = e;
	}
	if (found && out != NULL) {
		*out = result;
	}
	return found;
}

static inline void
vayu_f42_i27_airdrop_resolve(const char *bootargs, struct vayu_f42_i27_airdrop_cfg *out)
{
	if (out == NULL) return;
	out->vayu27_on = false;
	out->wifi_en0_live = false;
	out->bt_hci_live = false;
	out->bt_ble_fix_on = false;
	out->bt_adv_bridge_on = false;
	out->bt_adv_bridge_mode = 0U;
	out->bt_airpods_on = false;
	out->awdl.awdl_on = false;
	out->awdl.awdl_tx_on = false;
	out->awdl.awdl_ipv6_on = false;
	out->launchd_merge_on = false;
	out->airdrop_stack_ready = false;
	out->missing_mask = 0U;

	uint32_t v27 = 0, wifi27 = 0, wifi = 0, clients = 0, cell27 = 0;
	uint32_t bt27 = 0, bt = 0, ble_fix = 0, airpods = 0;
	uint32_t f38_ad = 0, f39_net = 0, f41_conn = 0;
	uint32_t wawdl = 0, atx = 0, adv_br = 0, lmerge = 0;

	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu27", &v27);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_wifi27", &wifi27);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_wifi", &wifi);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_modem27_clients", &clients);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_cell27", &cell27);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_bt27", &bt27);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_bt", &bt);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_bt_ble_fix", &ble_fix);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_bt_airpods", &airpods);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_airdrop_f38", &f38_ad);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_f39_net", &f39_net);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_f41_conn", &f41_conn);
	(void)vayu_f42_find_bootarg_u32(bootargs, "nbdroot_launchd_merge", &lmerge);

	bool has_wawdl = vayu_f42_find_bootarg_u32(bootargs, "vayu_wifi_awdl", &wawdl);
	bool has_atx = vayu_f42_find_bootarg_u32(bootargs, "vayu_awdl_tx", &atx);
	bool has_adv_br = vayu_f42_find_bootarg_u32(bootargs, "vayu_bt_adv_bridge", &adv_br);

	out->vayu27_on = (v27 != 0U);
	out->wifi_en0_live = out->vayu27_on && (wifi27 != 0U) && (wifi != 0U) &&
	    (clients != 0U || cell27 != 0U);
	out->bt_hci_live = out->vayu27_on && (bt27 != 0U) && (bt >= 9U);
	out->bt_ble_fix_on = (ble_fix != 0U);
	out->bt_airpods_on = (airpods != 0U);
	out->launchd_merge_on = (lmerge != 0U);

	/* Resolve adv_bridge mode with explicit vayu_bt_adv_bridge=0 override precedence */
	if (has_adv_br) {
		out->bt_adv_bridge_mode = adv_br > 2U ? 2U : adv_br;
	} else {
		out->bt_adv_bridge_mode = (out->bt_airpods_on || f38_ad != 0U || f41_conn != 0U) ? 1U : 0U;
	}
	out->bt_adv_bridge_on = (out->bt_adv_bridge_mode != 0U);

	vayu_f41_awdl_resolve_flags(f38_ad, f39_net, f41_conn,
	    has_wawdl, wawdl, has_atx, atx, &out->awdl);

	if (!out->wifi_en0_live)     out->missing_mask |= VAYU_F42_AD_MISS_WIFI_EN0;
	if (!out->bt_hci_live)       out->missing_mask |= VAYU_F42_AD_MISS_BT_HCI;
	if (!out->bt_ble_fix_on)     out->missing_mask |= VAYU_F42_AD_MISS_BT_BLE_FIX;
	if (!out->bt_adv_bridge_on)  out->missing_mask |= VAYU_F42_AD_MISS_ADV_BRIDGE;
	if (!out->awdl.awdl_on)      out->missing_mask |= VAYU_F42_AD_MISS_AWDL_IFACE;
	if (!out->awdl.awdl_tx_on || !out->awdl.awdl_ipv6_on) {
		out->missing_mask |= VAYU_F42_AD_MISS_AWDL_TX_IPV6;
	}
	if (!out->launchd_merge_on)  out->missing_mask |= VAYU_F42_AD_MISS_LAUNCHD_MERGE;

	out->airdrop_stack_ready = (out->missing_mask == 0U);
}

/* ============================================================================================
 * 3. iOS 16.5 Touch ID BFU Override Hygiene (`passcoded.m` + `MiniAppleKeyStore.cpp`)
 * ============================================================================================ */

/*
 * Exact word-boundary evaluator for `passcoded.m:bio_bfu_ok()`.
 *
 * Fixes F41-03 regression where `apply_f41_03_touchid.py` accidentally deleted the
 * `vayu_bio_bfu_ok=0` override guard!
 * Explicit `vayu_bio_bfu_ok=0` (or `vayu_bio_unlock=0` when `vayu_bio_bfu_ok` is absent)
 * MUST take precedence so strict post-reboot BFU testing actually requires the real passcode once.
 */
static inline bool
vayu_f42_passcoded_bio_bfu_ok(const char *bootargs)
{
	uint32_t bfu = 0U, f41 = 0U, f37 = 0U, f38 = 0U, f39 = 0U;
	if (vayu_f42_find_bootarg_u32(bootargs, "vayu_bio_bfu_ok", &bfu)) {
		return bfu != 0U;
	}
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_bio_unlock_f41", &f41);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_f37", &f37);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_f38", &f38);
	(void)vayu_f42_find_bootarg_u32(bootargs, "vayu_f39_hw", &f39);
	return (f41 != 0U || f37 != 0U || f38 != 0U || f39 != 0U);
}

enum vayu_f42_aks_bio_rc {
	VAYU_F42_AKS_OK          = 0,
	VAYU_F42_AKS_UNSUPPORTED = 1,
	VAYU_F42_AKS_BLOCKED     = 2,
};

/*
 * Models MiniAppleKeyStore kHKBioUnlock gate with F42-09 fix:
 *   - No-passcode mode (`!passcode_enabled`): accepts `bio_unlock_legacy || bio_unlock_f41`
 *     (previously F41-03 missed `bio_unlock_f41` here, returning kIOReturnUnsupported!).
 *   - Passcode mode (`passcode_enabled && has_passcode`):
 *     * always blocks if `seconds_blocked > 0`;
 *     * blocks before first unlock (`!unlocked_once`) unless legacy `vayu_bio_unlock=1` is set
 *       (preserving honest strict BFU when `vayu_bio_bfu_ok=0 vayu_bio_unlock=0 vayu_bio_unlock_f41=1`!).
 */
static inline enum vayu_f42_aks_bio_rc
vayu_f42_aks_eval_bio_unlock(bool passcode_enabled, bool has_passcode,
    bool unlocked_once, uint32_t seconds_blocked,
    bool bio_unlock_legacy, bool bio_unlock_f41)
{
	if (!passcode_enabled) {
		if ((bio_unlock_legacy || bio_unlock_f41) && !has_passcode) {
			return VAYU_F42_AKS_OK;
		}
		return VAYU_F42_AKS_UNSUPPORTED;
	}
	if (!has_passcode) {
		return VAYU_F42_AKS_OK;
	}
	if (seconds_blocked > 0U || (!unlocked_once && !bio_unlock_legacy)) {
		return VAYU_F42_AKS_BLOCKED;
	}
	return VAYU_F42_AKS_OK;
}

/* ============================================================================================
 * 4. iOS 27 `vayu_cam27` / `vayu_bio27` Safety & Cmdline Budget Guard
 * ============================================================================================ */

#define VAYU_F42_I27_CMDLINE_SUFFIX_B   355U
#define VAYU_F42_I27_CMDLINE_MAX_B      3950U

struct vayu_f42_i27_safety_verdict {
	bool cam27_live_risk;   /* true if live capture (TLMM/SMMU/<4G contig) requested */
	bool bio27_useless_risk;/* true if vayu_fp_real/vayu_bio27 enabled without i27 vayu_biod */
	bool cmdline_ok;        /* len + 355 <= 3950 */
	bool daily_safe;        /* safe for i27-f42 107 FPS daily slot */
};

static inline void
vayu_f42_i27_eval_safety(const char *cmdline, bool has_i27_biod_userland,
    bool has_i27_cam_userland, struct vayu_f42_i27_safety_verdict *out)
{
	if (out == NULL) return;
	size_t len = vayu_ruca_cstr_len(cmdline);
	uint32_t cam27 = 0, cam = 0, cam_tlmm = 0, fp_real = 0, bio27 = 0;

	(void)vayu_f42_find_bootarg_u32(cmdline, "vayu_cam27", &cam27);
	(void)vayu_f42_find_bootarg_u32(cmdline, "vayu_camera", &cam);
	(void)vayu_f42_find_bootarg_u32(cmdline, "vayu_camera_xnu_tlmm", &cam_tlmm);
	(void)vayu_f42_find_bootarg_u32(cmdline, "vayu_fp_real", &fp_real);
	(void)vayu_f42_find_bootarg_u32(cmdline, "vayu_bio27", &bio27);

	out->cmdline_ok = (len + VAYU_F42_I27_CMDLINE_SUFFIX_B <= VAYU_F42_I27_CMDLINE_MAX_B);
	out->cam27_live_risk = !has_i27_cam_userland &&
	    (((cam27 != 0U) && (cam_tlmm != 0U)) || (cam >= 2U));
	out->bio27_useless_risk = !has_i27_biod_userland && (fp_real != 0U || bio27 != 0U);
	out->daily_safe = out->cmdline_ok && !out->cam27_live_risk && !out->bio27_useless_risk;
}

#endif /* _VAYU_F42_09_POLICY_H_ */
