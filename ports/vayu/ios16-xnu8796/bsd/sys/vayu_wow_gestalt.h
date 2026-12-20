/*
 * vayu_wow_gestalt.h -- Reversible MobileGestalt WOW Unlocks + Safe IPS LCD AOD Backlight Floor.
 *
 * Pure C11 freestanding header: compiles cleanly in XNU kernel (bsd/dev/vayu_wled.c),
 * libmini freestanding userland (userland/src/init.c), and C11 host unit tests.
 * Zero libc <string.h> dependency. Zero secrets.
 *
 * All features strictly opt-in (default 0):
 *   vayu_wow_gestalt=0|1       Enables Dynamic Island (subtype 2556) + Stage Manager ONLY.
 *                              NEVER auto-enables Always-On Display!
 *   vayu_wow_island=0|1        Explicit override for Dynamic Island.
 *   vayu_wow_stage=0|1         Explicit override for Stage Manager (Enhanced Multitasking).
 *   vayu_wow_aod=0|1           Explicit opt-in for Always-On Display + Safe IPS LCD AOD floor.
 *   vayu_wow_subtype=2556|2796 Dynamic Island ArtworkDeviceSubType (default 2556; only 2556|2796).
 *   vayu_wow_reset=0|1         Restore clean MobileGestalt cache from CACHE.sweet-orig backup.
 *   vayu_aod_permille=5..50    Safe IPS LCD AOD backlight floor in permille (default 15 -> ~61/4095).
 *
 * SAFETY GUARD:
 *   NEVER emits RingerButtonCapability (cT44WE1EohiwRzhsZ8xEsw) -- known to break StandBy mode!
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYS_VAYU_WOW_GESTALT_H_
#define _SYS_VAYU_WOW_GESTALT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* MobileGestalt cache paths (matching userland/jb/mgtool.c) */
#define VAYU_WOW_MG_CACHE_PATH          "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
#define VAYU_WOW_MG_CACHE_BACKUP        VAYU_WOW_MG_CACHE_PATH ".sweet-orig"
#define VAYU_WOW_MGTOOL_PATH            "/redwood/bin/mgtool"

/* Verified MobileGestalt keys & base64(MD5("MGCopyAnswer"+name))[:22] hashes */
#define VAYU_WOW_KEY_DYNAMIC_ISLAND     "DeviceSupportsDynamicIsland"
#define VAYU_WOW_HASH_DYNAMIC_ISLAND    "YlEtTtHlNesRBMal1CqRaA"

#define VAYU_WOW_KEY_ARTWORK_SUBTYPE    "ArtworkDeviceSubType"
#define VAYU_WOW_HASH_ARTWORK_SUBTYPE   "ANzN7NmUJK/pJ4axM2TJqg"
#define VAYU_WOW_KEY_ARTWORK_TRAITS_SUB "ArtworkTraits/ArtworkDeviceSubType"

#define VAYU_WOW_KEY_STAGE_MANAGER      "DeviceSupportsEnhancedMultitasking"
#define VAYU_WOW_HASH_STAGE_MANAGER     "qeaj75wk3HF4DwQ8qbIi7g"

#define VAYU_WOW_KEY_AOD                "DeviceSupportsAlwaysOnDisplay"
#define VAYU_WOW_HASH_AOD               "2OOJf1VhaM7NxfRok3HbWQ"

#define VAYU_WOW_KEY_AOD_TIME           "DeviceSupportsAlwaysOnTime"
#define VAYU_WOW_HASH_AOD_TIME          "j8/Omm6s1lsmTDFsXjsBfA"

/* Explicitly forbidden key (breaks StandBy mode -- compile-time + runtime guarded) */
#define VAYU_WOW_FORBIDDEN_KEY_NAME     "RingerButtonCapability"
#define VAYU_WOW_FORBIDDEN_KEY_HASH     "cT44WE1EohiwRzhsZ8xEsw"

/* Allowed Dynamic Island ArtworkDeviceSubType values */
#define VAYU_WOW_SUBTYPE_PRO            2556    /* iPhone 14 Pro (default) */
#define VAYU_WOW_SUBTYPE_PRO_MAX        2796    /* iPhone 14 Pro Max */

/* Safe IPS LCD AOD backlight floor constants (12-bit WLED5: hardware min 2, max 4095) */
#define VAYU_WLED_AOD_PERMILLE_DEFAULT  15U     /* ~61/4095 on 12-bit WLED5 */
#define VAYU_WLED_AOD_PERMILLE_MIN      5U      /* ~20/4095 */
#define VAYU_WLED_AOD_PERMILLE_MAX      50U     /* ~204/4095 */
#define VAYU_WLED_HW_MIN_LEVEL          2U      /* dsi-panel-j20s-42-02-0b-lcd-dsc-vid.dtsi */
#define VAYU_WLED_HW_MAX_12BIT          4095U

#define VAYU_WOW_MAX_ACTIONS            8U

/* Parsed boot-args passed by init.c (or unit tests) */
struct vayu_wow_bootargs {
	int  wow_gestalt;      /* vayu_wow_gestalt=0|1 (default 0) */
	bool has_island;       /* true if vayu_wow_island= was explicitly passed */
	int  wow_island;       /* vayu_wow_island=0|1 */
	bool has_stage;        /* true if vayu_wow_stage= was explicitly passed */
	int  wow_stage;        /* vayu_wow_stage=0|1 */
	int  wow_aod;          /* vayu_wow_aod=0|1 (default 0; NEVER auto-enabled by wow_gestalt!) */
	int  wow_subtype;      /* vayu_wow_subtype=2556|2796 (0 or invalid -> 2556) */
	int  wow_reset;        /* vayu_wow_reset=0|1 (default 0; restores .sweet-orig) */
};

/* Single reversible mgtool action */
struct vayu_wow_action {
	const char *op;        /* "setbool" or "setint" */
	const char *key;       /* MobileGestalt answer name */
	const char *hash;      /* Verified 22-char obfuscated hash */
	const char *value;     /* "true", "2556", or "2796" */
	bool        optional;  /* true for ArtworkTraits/ArtworkDeviceSubType dict entry */
};

/* Planned MobileGestalt execution list (invoked via /redwood/bin/mgtool before launchd) */
struct vayu_wow_plan {
	bool                   restore_backup;
	bool                   island_enabled;
	bool                   stage_enabled;
	bool                   aod_enabled;
	int                    subtype;
	size_t                 action_count;
	struct vayu_wow_action actions[VAYU_WOW_MAX_ACTIONS];
};

/* Output of vayu_wled_aod_clamp() */
struct vayu_wled_aod_result {
	uint32_t clamped_permille; /* effective permille in [1, 1000] */
	uint32_t hw_value;         /* WLED5 register value strictly in [2, max_level] */
	bool     aod_clamped;      /* true iff AOD cap lowered the requested brightness */
};

/* Freestanding string helpers (zero libc dependency) */
static inline bool
vayu_wow_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *b != '\0') {
		if (*a != *b) {
			return false;
		}
		a++;
		b++;
	}
	return *a == *b;
}

static inline bool
vayu_wow_contains(const char *haystack, const char *needle)
{
	if (haystack == NULL || needle == NULL || *needle == '\0') {
		return false;
	}
	for (const char *h = haystack; *h != '\0'; h++) {
		const char *p = h;
		const char *q = needle;
		while (*p != '\0' && *q != '\0' && *p == *q) {
			p++;
			q++;
		}
		if (*q == '\0') {
			return true;
		}
	}
	return false;
}

/* Runtime safety guard: NEVER allow RingerButtonCapability / cT44WE1EohiwRzhsZ8xEsw */
static inline bool
vayu_wow_key_is_forbidden(const char *key, const char *hash)
{
	if (key != NULL && (vayu_wow_streq(key, VAYU_WOW_FORBIDDEN_KEY_NAME) ||
	    vayu_wow_contains(key, VAYU_WOW_FORBIDDEN_KEY_NAME) ||
	    vayu_wow_contains(key, VAYU_WOW_FORBIDDEN_KEY_HASH))) {
		return true;
	}
	if (hash != NULL && (vayu_wow_streq(hash, VAYU_WOW_FORBIDDEN_KEY_HASH) ||
	    vayu_wow_contains(hash, VAYU_WOW_FORBIDDEN_KEY_HASH))) {
		return true;
	}
	return false;
}

/* Sanitize Dynamic Island subtype: strictly 2556 (default) or 2796 */
static inline int
vayu_wow_sanitize_subtype(int subtype)
{
	return subtype == VAYU_WOW_SUBTYPE_PRO_MAX ? VAYU_WOW_SUBTYPE_PRO_MAX : VAYU_WOW_SUBTYPE_PRO;
}

static inline bool
vayu_wow_plan_push(struct vayu_wow_plan *plan, const char *op, const char *key,
    const char *hash, const char *value, bool optional)
{
	if (plan == NULL || op == NULL || key == NULL || hash == NULL || value == NULL) {
		return false;
	}
	if (vayu_wow_key_is_forbidden(key, hash)) {
		return false;
	}
	if (plan->action_count >= VAYU_WOW_MAX_ACTIONS) {
		return false;
	}
	plan->actions[plan->action_count].op = op;
	plan->actions[plan->action_count].key = key;
	plan->actions[plan->action_count].hash = hash;
	plan->actions[plan->action_count].value = value;
	plan->actions[plan->action_count].optional = optional;
	plan->action_count++;
	return true;
}

/*
 * Build a deterministic, reversible MobileGestalt WOW action plan from boot-args.
 * - Default (all 0): zero actions, restore_backup=false.
 * - vayu_wow_reset=1: restore_backup=true, zero write actions.
 * - vayu_wow_gestalt=1: enables Island (2556 unless vayu_wow_subtype=2796) + Stage Manager ONLY;
 *   NEVER auto-enables AOD!
 * - vayu_wow_island=0|1 and vayu_wow_stage=0|1 override their respective toggles.
 * - vayu_wow_aod=1: explicitly enables DeviceSupportsAlwaysOnDisplay + DeviceSupportsAlwaysOnTime.
 */
static inline void
vayu_wow_plan_build(const struct vayu_wow_bootargs *args, struct vayu_wow_plan *plan)
{
	if (plan == NULL) {
		return;
	}
	plan->restore_backup = false;
	plan->island_enabled = false;
	plan->stage_enabled = false;
	plan->aod_enabled = false;
	plan->subtype = VAYU_WOW_SUBTYPE_PRO;
	plan->action_count = 0U;

	if (args == NULL) {
		return;
	}

	/* Clean restore from CACHE.sweet-orig takes strict precedence */
	if (args->wow_reset != 0) {
		plan->restore_backup = true;
		return;
	}

	plan->island_enabled = args->has_island ? (args->wow_island != 0) : (args->wow_gestalt != 0);
	plan->stage_enabled = args->has_stage ? (args->wow_stage != 0) : (args->wow_gestalt != 0);
	/* CRITICAL: AOD is NEVER auto-enabled by vayu_wow_gestalt=1 */
	plan->aod_enabled = (args->wow_aod != 0);
	plan->subtype = vayu_wow_sanitize_subtype(args->wow_subtype);

	if (plan->island_enabled) {
		const char *sub_str = (plan->subtype == VAYU_WOW_SUBTYPE_PRO_MAX) ? "2796" : "2556";
		(void)vayu_wow_plan_push(plan, "setbool",
		    VAYU_WOW_KEY_DYNAMIC_ISLAND, VAYU_WOW_HASH_DYNAMIC_ISLAND, "true", false);
		(void)vayu_wow_plan_push(plan, "setint",
		    VAYU_WOW_KEY_ARTWORK_SUBTYPE, VAYU_WOW_HASH_ARTWORK_SUBTYPE, sub_str, false);
		/* Also update ArtworkTraits/ArtworkDeviceSubType if ArtworkTraits dict exists */
		(void)vayu_wow_plan_push(plan, "setint",
		    VAYU_WOW_KEY_ARTWORK_TRAITS_SUB, VAYU_WOW_HASH_ARTWORK_SUBTYPE, sub_str, true);
	}

	if (plan->stage_enabled) {
		(void)vayu_wow_plan_push(plan, "setbool",
		    VAYU_WOW_KEY_STAGE_MANAGER, VAYU_WOW_HASH_STAGE_MANAGER, "true", false);
	}

	if (plan->aod_enabled) {
		(void)vayu_wow_plan_push(plan, "setbool",
		    VAYU_WOW_KEY_AOD, VAYU_WOW_HASH_AOD, "true", false);
		(void)vayu_wow_plan_push(plan, "setbool",
		    VAYU_WOW_KEY_AOD_TIME, VAYU_WOW_HASH_AOD_TIME, "true", false);
	}
}

/* Verify plan integrity & guarantee RingerButtonCapability is NEVER emitted */
static inline bool
vayu_wow_plan_verify(const struct vayu_wow_plan *plan)
{
	if (plan == NULL || plan->action_count > VAYU_WOW_MAX_ACTIONS) {
		return false;
	}
	if (plan->restore_backup && plan->action_count != 0U) {
		return false;
	}
	for (size_t i = 0U; i < plan->action_count; i++) {
		const struct vayu_wow_action *a = &plan->actions[i];
		if (a->op == NULL || a->key == NULL || a->hash == NULL || a->value == NULL) {
			return false;
		}
		if (!vayu_wow_streq(a->op, "setbool") && !vayu_wow_streq(a->op, "setint")) {
			return false;
		}
		if (vayu_wow_key_is_forbidden(a->key, a->hash)) {
			return false;
		}
	}
	return true;
}

/*
 * Safe IPS LCD AOD Backlight Floor Helpers (for bsd/dev/vayu_wled.c).
 *
 * Bounds `vayu_aod_permille` to [5, 50] (default 15 when 0/unset).
 * Maps clamped permille onto 12-bit WLED5 hardware range strictly within [2, max_level]
 * (~61/4095 at 15 permille for 12-bit max_level=4095).
 * When wow_aod_enabled == false, performs zero AOD clamping (standard [1, 1000] permille,
 * and vayu_wled_power(false) turns WLED completely OFF on sleep).
 */
static inline uint32_t
vayu_wled_aod_sanitize_permille(uint32_t aod_permille)
{
	if (aod_permille == 0U) {
		return VAYU_WLED_AOD_PERMILLE_DEFAULT;
	}
	if (aod_permille < VAYU_WLED_AOD_PERMILLE_MIN) {
		return VAYU_WLED_AOD_PERMILLE_MIN;
	}
	if (aod_permille > VAYU_WLED_AOD_PERMILLE_MAX) {
		return VAYU_WLED_AOD_PERMILLE_MAX;
	}
	return aod_permille;
}

static inline struct vayu_wled_aod_result
vayu_wled_aod_clamp(uint32_t permille, bool wow_aod_enabled, bool aod_active,
    uint32_t aod_permille, uint32_t max_level)
{
	struct vayu_wled_aod_result res;
	uint32_t eff = permille < 1U ? 1U : (permille > 1000U ? 1000U : permille);
	uint32_t ml = max_level < VAYU_WLED_HW_MIN_LEVEL ? VAYU_WLED_HW_MAX_12BIT : max_level;
	bool clamped = false;

	if (wow_aod_enabled && aod_active) {
		uint32_t cap = vayu_wled_aod_sanitize_permille(aod_permille);
		if (eff > cap) {
			eff = cap;
			clamped = true;
		}
	}

	uint32_t hw_val = (uint32_t)(((uint64_t)ml * (uint64_t)eff) / 1000ULL);
	if (hw_val < VAYU_WLED_HW_MIN_LEVEL) {
		hw_val = VAYU_WLED_HW_MIN_LEVEL;
	}
	if (hw_val > ml) {
		hw_val = ml;
	}

	res.clamped_permille = eff;
	res.hw_value = hw_val;
	res.aod_clamped = clamped;
	return res;
}

#endif /* _SYS_VAYU_WOW_GESTALT_H_ */
