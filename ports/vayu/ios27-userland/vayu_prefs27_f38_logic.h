/*
 * vayu_prefs27_f38_logic.h -- Pure C11 decisions for libhakios-prefs27.f38.dylib (Round f38).
 *
 * Root causes of the iOS 27 "Settings -> General -> About" ("Настройки -> Основные -> Об этом
 * устройстве") failure fixed in f38:
 *   1. f32's NSBundle swizzles called install_about_hooks() (taking hook_lock -> objc runtimeLock)
 *      from inside -[NSBundle load]/loadAndReturnError: (holding CFBundle lock): lock-order
 *      inversion deadlock on launch.  f38 NEVER swizzles NSBundle and NEVER holds locks across
 *      ObjC runtime calls.
 *   2. f32 called [vc view] and replaced the nav stack synchronously inside
 *      -pushViewController:animated:.  f38 only records metadata + arms a deferred main-queue
 *      recheck (600 ms / 1200 ms).
 *   3. On iOS 27, SwiftUI UIHostingController and ExtensionKit EXHostViewController pushed from
 *      "General" / "Основные" often have title == nil AND navigationItem.title == nil at push time
 *      (title arrives asynchronously or never if AboutSettings.appex fails to connect).  f33's
 *      vp33_push_candidate() required title_is_about==1 or is_about_class==1 AT PUSH TIME, so it
 *      returned LEAVE and NEVER armed the recheck!  f38 also accepts:
 *        (parent_is_general && (is_hosting || is_exhost) && !title_is_other_known_pane) -> WATCH.
 *   4. f32 passed literal @"PSDataSourceClassKey" instead of Apple's actual Preferences.framework
 *      key string @"dataSourceClass", so PSGAboutController always loaded 0 specifiers!
 *   5. f32's global native_push_attempts >= 1 blocked re-opening About after tapping Back.  f38
 *      tracks handled VCs per-controller instance (never mutates the same VC twice, works every
 *      time the user re-enters About).
 *
 * Boot-arg gating (strictly opt-in, default 0):
 *   vayu_i27_f38=1       umbrella gate
 *   vayu_prefs27_f38=1   enable f38 About/Settings shim (requires vayu_i27_f38=1)
 *   vayu_about27_mg_patch=1      arm64e PAC-safe MGGetBoolAnswer prologue patch
 *   vayu_about27_native_push=1   native PSGAboutController + real-facts UITableView fallback
 *                                (defaults to 1 when vayu_i27_f38=1 && vayu_prefs27_f38=1; =0 disables)
 *   vayu_cell27=1                phone has cellular line
 *   vayu_bool_<MGKey>=0|1        explicit MobileGestalt boolean override
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_PREFS27_F38_LOGIC_H
#define VAYU_PREFS27_F38_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VP38_BOOTARGS_MAX	8192
#define VP38_KEY_MAX		128
#define VP38_TITLE_MAX		160
#define VP38_LINE_MAX		512
#define VP38_SEEN_MAX		128
#define VP38_MG_KEYS_MAX	64
#define VP38_PREFIX		"vayu-prefs27-f38"
#define VP38_RECHECK_MS		600
#define VP38_RECHECK2_MS	1200
#define VP38_STACK_MIN		2u
#define VP38_SUBVIEW_MAX	6u
#define VP38_ROWS_MAX		16
#define VP38_HANDLED_VC_MAX	32

/* =========================================================================
 * Boot-argument parsing (first occurrence wins, exact token match, default 0)
 * ========================================================================= */

static inline bool
vp38_token_is(const char *tok, size_t len, const char *key, size_t *value_at)
{
	size_t klen;

	if (tok == NULL || key == NULL || value_at == NULL) {
		return false;
	}
	klen = strlen(key);
	if (klen == 0 || len < klen + 1) {
		return false;
	}
	if (memcmp(tok, key, klen) != 0 || tok[klen] != '=') {
		return false;
	}
	*value_at = klen + 1;
	return true;
}

static inline bool
vp38_arg(const char *args, const char *key, char *out, size_t size)
{
	const char *p, *end;
	size_t at = 0;

	if (out != NULL && size > 0) {
		out[0] = 0;
	}
	if (args == NULL || key == NULL || *key == 0) {
		return false;
	}
	for (p = args; *p != 0; p = end) {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
		if (*p == 0) break;
		for (end = p; *end != 0 && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r'; end++) {}
		if (vp38_token_is(p, (size_t)(end - p), key, &at)) {
			if (out != NULL && size > 0) {
				size_t vlen = (size_t)(end - p) - at;
				if (vlen >= size) vlen = size - 1;
				memcpy(out, p + at, vlen);
				out[vlen] = 0;
			}
			return true;
		}
	}
	return false;
}

static inline int
vp38_umbrella_on(const char *args)
{
	char val[32];
	return vp38_arg(args, "vayu_i27_f38", val, sizeof(val)) && atoi(val) != 0;
}

static inline int
vp38_gate(const char *args)
{
	char val[32];
	if (!vp38_umbrella_on(args)) {
		return 0;
	}
	return vp38_arg(args, "vayu_prefs27_f38", val, sizeof(val)) && atoi(val) != 0;
}

static inline int
vp38_about_fix_on(const char *args)
{
	char val[32];
	if (!vp38_gate(args)) {
		return 0;
	}
	if (!vp38_arg(args, "vayu_about27_fix", val, sizeof(val))) {
		return 1;
	}
	return atoi(val) != 0;
}

static inline int
vp38_native_push_on(const char *args)
{
	char val[32];
	if (!vp38_about_fix_on(args)) {
		return 0;
	}
	if (!vp38_arg(args, "vayu_about27_native_push", val, sizeof(val))) {
		return 1;	/* armed when vayu_i27_f38=1 vayu_prefs27_f38=1; =0 disables */
	}
	return atoi(val) != 0;
}

static inline int
vp38_mg_patch_on(const char *args)
{
	char val[32];
	if (!vp38_umbrella_on(args)) {
		return 0;
	}
	return vp38_arg(args, "vayu_about27_mg_patch", val, sizeof(val)) && atoi(val) != 0;
}

static inline int
vp38_cell27_on(const char *args)
{
	char val[32];
	return vp38_arg(args, "vayu_cell27", val, sizeof(val)) && atoi(val) != 0;
}

static inline bool
vp38_bool_override(const char *args, const char *name, int *out, const char **why)
{
	static __thread char why_buf[VP38_KEY_MAX + 64];
	char key[VP38_KEY_MAX];
	char val[32];
	int n;

	if (args == NULL || name == NULL || *name == 0 || out == NULL) {
		return false;
	}
	n = snprintf(key, sizeof(key), "vayu_bool_%s", name);
	if (n < 0 || (size_t)n >= sizeof(key)) {
		return false;
	}
	if (!vp38_arg(args, key, val, sizeof(val))) {
		return false;
	}
	*out = atoi(val) != 0 ? 1 : 0;
	if (why != NULL) {
		snprintf(why_buf, sizeof(why_buf), "%s=%s (boot argument)", key, val);
		*why = why_buf;
	}
	return true;
}

/* =========================================================================
 * MobileGestalt safe answer table
 * ========================================================================= */

enum vp38_mg_answer {
	VP38_MG_PASS = 0,
	VP38_MG_FALSE,
	VP38_MG_TRUE
};

static inline bool
vp38_mg_resolve(const char *args, const char *name, int has_cell, bool *answer, const char **why)
{
	int over = 0;

	if (answer != NULL) *answer = false;
	if (why != NULL) *why = NULL;
	if (name == NULL || *name == 0) {
		return false;
	}
	if (args != NULL && vp38_bool_override(args, name, &over, why)) {
		if (answer != NULL) *answer = over != 0;
		return true;
	}
	if (strcmp(name, "DeviceSupportsBatteryInformation") == 0) {
		if (answer != NULL) *answer = true;
		if (why != NULL) *why = "battery info supported";
		return true;
	}
	if (!has_cell) {
		if (strcmp(name, "cellular-data") == 0 || strcmp(name, "CellularData") == 0) {
			if (answer != NULL) *answer = false;
			if (why != NULL) *why = "no cellular line";
			return true;
		}
		if (strcmp(name, "SecureElement") == 0) {
			if (answer != NULL) *answer = false;
			if (why != NULL) *why = "no secure element";
			return true;
		}
	}
	return false;
}

/* =========================================================================
 * UTF-8 title normalization (ASCII + Cyrillic lowercase)
 * ========================================================================= */

static inline bool
vp38_normalize_title(const char *in, char *out, size_t size)
{
	const char *p, *end;
	size_t pos = 0;

	if (out == NULL || size == 0) return false;
	out[0] = 0;
	if (in == NULL) return false;
	p = in;
	end = in + strlen(in);
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
	while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) end--;
	while (p < end) {
		unsigned char b0 = (unsigned char)*p;
		if (b0 < 0x80) {
			if (pos + 1 >= size) { out[0] = 0; return false; }
			if (b0 >= 'A' && b0 <= 'Z') b0 = (unsigned char)(b0 - 'A' + 'a');
			out[pos++] = (char)b0;
			p++;
			continue;
		}
		if ((b0 == 0xD0 || b0 == 0xD1) && p + 1 < end && (((unsigned char)p[1]) & 0xC0) == 0x80) {
			uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)((unsigned char)p[1] & 0x3F);
			if (cp >= 0x0410 && cp <= 0x042F) cp += 0x20;
			else if (cp == 0x0401) cp = 0x0451;
			if (pos + 2 >= size) { out[0] = 0; return false; }
			out[pos++] = (char)(0xC0 | (cp >> 6));
			out[pos++] = (char)(0x80 | (cp & 0x3F));
			p += 2;
			continue;
		}
		if (pos + 1 >= size) { out[0] = 0; return false; }
		out[pos++] = *p++;
	}
	out[pos] = 0;
	return true;
}

static inline int
vp38_title_is_about(const char *title)
{
	char norm[VP38_TITLE_MAX];
	if (title == NULL || *title == 0 || !vp38_normalize_title(title, norm, sizeof(norm))) {
		return 0;
	}
	return strcmp(norm, "about") == 0 ||
	    /* "об этом устройстве" */
	    strcmp(norm, "\xD0\xBE\xD0\xB1 \xD1\x8D\xD1\x82\xD0\xBE\xD0\xBC "
	                 "\xD1\x83\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5") == 0 ||
	    /* "об устройстве" */
	    strcmp(norm, "\xD0\xBE\xD0\xB1 \xD1\x83\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5") == 0;
}

static inline int
vp38_title_is_general(const char *title)
{
	char norm[VP38_TITLE_MAX];
	if (title == NULL || *title == 0 || !vp38_normalize_title(title, norm, sizeof(norm))) {
		return 0;
	}
	return strcmp(norm, "general") == 0 ||
	    /* "основные" */
	    strcmp(norm, "\xD0\xBE\xD1\x81\xD0\xBD\xD0\xBE\xD0\xB2\xD0\xBD\xD1\x8B\xD0\xB5") == 0;
}

static inline int
vp38_class_is_about_like(const char *cls)
{
	if (cls == NULL || *cls == 0) return 0;
	if (strstr(cls, "PSGAboutController") != NULL ||
	    strstr(cls, "AboutSettings") != NULL ||
	    strstr(cls, "AboutView") != NULL) {
		return 1;
	}
	if (strstr(cls, "About") != NULL &&
	    (strstr(cls, "Controller") != NULL || strstr(cls, "Hosting") != NULL)) {
		return 1;
	}
	return 0;
}

static inline int
vp38_class_is_general_like(const char *cls)
{
	if (cls == NULL || *cls == 0) return 0;
	return strstr(cls, "GeneralSettings") != NULL ||
	    strstr(cls, "PSGGeneralController") != NULL ||
	    (strstr(cls, "General") != NULL && strstr(cls, "Controller") != NULL);
}

static inline int
vp38_class_is_exhost(const char *cls)
{
	return cls != NULL && strstr(cls, "EXHost") != NULL;
}

static inline int
vp38_class_is_swiftui_hosting(const char *cls)
{
	if (cls == NULL || *cls == 0) return 0;
	if (strstr(cls, "NavigationStackHostingController") != NULL) return 0;
	return strstr(cls, "HostingController") != NULL;
}

/* =========================================================================
 * Per-VC tracking ring (fixes f32's broken once-per-process limit)
 * ========================================================================= */

struct vp38_vc_ring {
	uintptr_t	ptrs[VP38_HANDLED_VC_MAX];
	uint8_t		stage[VP38_HANDLED_VC_MAX]; /* 1=native tried, 2=populated */
	size_t		next;
};

static inline uint8_t
vp38_vc_stage_get(const struct vp38_vc_ring *r, uintptr_t vc_ptr)
{
	if (r == NULL || vc_ptr == 0) return 0;
	for (size_t i = 0; i < VP38_HANDLED_VC_MAX; i++) {
		if (r->ptrs[i] == vc_ptr) return r->stage[i];
	}
	return 0;
}

static inline void
vp38_vc_stage_set(struct vp38_vc_ring *r, uintptr_t vc_ptr, uint8_t st)
{
	if (r == NULL || vc_ptr == 0) return;
	for (size_t i = 0; i < VP38_HANDLED_VC_MAX; i++) {
		if (r->ptrs[i] == vc_ptr) {
			r->stage[i] = st;
			return;
		}
	}
	r->ptrs[r->next] = vc_ptr;
	r->stage[r->next] = st;
	r->next = (r->next + 1u) % VP38_HANDLED_VC_MAX;
}

/* =========================================================================
 * Re-entrancy guard & deadlock prevention policy
 * ========================================================================= */

static inline int
vp38_reentry_enter(int *guard)
{
	if (guard == NULL) return 0;
	if (*guard > 0) {
		if (*guard < 0x7fffffff) (*guard)++;
		return 0;
	}
	*guard = 1;
	return 1;
}

static inline void
vp38_reentry_leave(int *guard)
{
	if (guard != NULL && *guard > 0) (*guard)--;
}

static inline int
vp38_hook_body_allowed(int *in_hook, int calls_replaced_api)
{
	if (in_hook == NULL || *in_hook != 0 || calls_replaced_api != 0) {
		return 0;
	}
	*in_hook = 1;
	return 1;
}

static inline void
vp38_hook_body_done(int *in_hook)
{
	if (in_hook != NULL && *in_hook > 0) *in_hook = 0;
}

/* =========================================================================
 * About Push & Recheck State Machine (f38)
 * ========================================================================= */

struct vp38_observation {
	int		native_push_on;
	int		is_hosting;		/* SwiftUI UIHostingController */
	int		is_exhost;		/* ExtensionKit _EXHostViewController */
	int		is_about_class;		/* PSGAboutController / AboutSettings* / *About* */
	int		title_is_about;		/* title or navTitle matches About / Об этом устройстве */
	int		title_is_other_nonempty;/* title/navTitle is non-empty AND NOT About (e.g. "Wi-Fi", "Software Update") */
	int		parent_is_general;	/* stack[depth-2] is General / Основные / GeneralSettings */
	int		general_loaded;		/* GeneralSettingsUI loaded */
	int		native_tried_for_vc;	/* stage >= 1 for this VC instance */
	int		populated_for_vc;	/* stage >= 2 for this VC instance */
	unsigned	depth_after;
	unsigned	subviews;
	unsigned	table_rows;
	unsigned	non_empty_labels;	/* labels with non-empty text */
};

enum vp38_push_action {
	VP38_ACT_LEAVE = 0,
	VP38_ACT_WATCH = 1,		/* push-time ONLY: arm deferred main-queue recheck */
	VP38_ACT_NATIVE_FIRST = 2,	/* 600ms recheck: load AboutSettings/PSGAboutController with @"dataSourceClass" */
	VP38_ACT_POPULATE = 3		/* 600ms/1200ms recheck: native PSGAboutController still 0 rows -> inset table */
};

static inline const char *
vp38_action_name(enum vp38_push_action a)
{
	switch (a) {
	case VP38_ACT_LEAVE:		return "leave";
	case VP38_ACT_WATCH:		return "watch";
	case VP38_ACT_NATIVE_FIRST:	return "native-first";
	case VP38_ACT_POPULATE:		return "populate";
	default:			return "?";
	}
}

static inline int
vp38_has_content(const struct vp38_observation *o)
{
	if (o == NULL) return 0;
	return o->table_rows > 0 || o->non_empty_labels > 0;
}

static inline int
vp38_view_is_blank(const struct vp38_observation *o)
{
	if (o == NULL) return 0;
	if (vp38_has_content(o)) return 0;
	return o->subviews <= VP38_SUBVIEW_MAX;
}

/*
 * At push time: NEVER mutate UIKit.  Decide whether to WATCH.
 * Key iOS 27 fix: a SwiftUI UIHostingController or EXHostViewController pushed directly from
 * General ("Основные") often has title==nil at push time; we WATCH it (unless it already has a
 * non-About title like "Software Update" / "VPN" / "AirDrop").
 */
static inline enum vp38_push_action
vp38_push_decide(const struct vp38_observation *o)
{
	if (o == NULL || !o->native_push_on || o->depth_after < VP38_STACK_MIN) {
		return VP38_ACT_LEAVE;
	}
	if (o->populated_for_vc) {
		return VP38_ACT_LEAVE;
	}
	if (o->is_about_class || o->title_is_about) {
		return VP38_ACT_WATCH;
	}
	if (!o->title_is_other_nonempty && (o->is_hosting || o->is_exhost) &&
	    (o->parent_is_general || o->general_loaded)) {
		return VP38_ACT_WATCH;
	}
	return VP38_ACT_LEAVE;
}

/*
 * At 600 ms / 1200 ms on the main queue:
 *   - If the pane now has content (rows or non-empty labels) -> LEAVE.
 *   - If its title settled to a different pane (e.g. "Software Update") -> LEAVE.
 *   - If it is still blank AND matches About (by class, title, OR untitled host under General):
 *       * if native PSGAboutController hasn't been tried yet for this VC -> NATIVE_FIRST;
 *       * else if not yet populated -> POPULATE.
 */
static inline enum vp38_push_action
vp38_recheck_decide(const struct vp38_observation *o)
{
	int is_candidate = 0;

	if (o == NULL || !o->native_push_on || o->depth_after < VP38_STACK_MIN) {
		return VP38_ACT_LEAVE;
	}
	if (o->populated_for_vc || !vp38_view_is_blank(o)) {
		return VP38_ACT_LEAVE;
	}
	if (o->is_about_class || o->title_is_about) {
		is_candidate = 1;
	} else if (!o->title_is_other_nonempty && (o->is_hosting || o->is_exhost) &&
	    o->parent_is_general) {
		/* Still untitled and blank 600ms after tapping under General (failed EXHost/SwiftUI About) */
		is_candidate = 1;
	}
	if (!is_candidate) {
		return VP38_ACT_LEAVE;
	}
	if (!o->native_tried_for_vc) {
		return VP38_ACT_NATIVE_FIRST;
	}
	return VP38_ACT_POPULATE;
}

static inline int
vp38_table_population_ok(int row_count, int already_filled, unsigned long pane_rows)
{
	if (row_count <= 0 || row_count > VP38_ROWS_MAX) return 0;
	if (already_filled) return 0;
	return pane_rows == 0;
}

/* =========================================================================
 * Device-fact formatters (decimal GB for storage, binary GiB for RAM)
 * ========================================================================= */

static inline int
vp38_format_gb(uint64_t bytes, char *out, size_t size)
{
	uint64_t whole, rem;
	int n;

	if (out == NULL || size == 0) return 0;
	out[0] = 0;
	whole = bytes / 1000000000ULL;
	rem = bytes % 1000000000ULL;
	if (rem >= 500000000ULL) whole++;
	n = snprintf(out, size, "%llu GB", (unsigned long long)whole);
	if (n < 0) { out[0] = 0; return 0; }
	if ((size_t)n >= size) { out[size - 1] = 0; return (int)(size - 1); }
	return n;
}

static inline int
vp38_format_gib(uint64_t bytes, char *out, size_t size)
{
	uint64_t whole, rem;
	int n;

	if (out == NULL || size == 0) return 0;
	out[0] = 0;
	whole = bytes / 1073741824ULL;
	rem = bytes % 1073741824ULL;
	if (rem >= 536870912ULL) whole++;
	n = snprintf(out, size, "%llu GB", (unsigned long long)whole);
	if (n < 0) { out[0] = 0; return 0; }
	if ((size_t)n >= size) { out[size - 1] = 0; return (int)(size - 1); }
	return n;
}

#endif /* VAYU_PREFS27_F38_LOGIC_H */
