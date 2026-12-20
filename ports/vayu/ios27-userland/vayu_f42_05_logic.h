/*
 * vayu_f42_05_logic.h -- Pure C11 zero-ObjC logic for Round f42-05:
 *   iOS 27 Settings -> General -> About 100% Bulletproof Push Fix (vayu_libprefs27.f42.m)
 *
 * Fixes all 6 R42-04 verified edge cases over f41:
 *   1. Multi-string cell subtree scanning (never stops early on SF Symbol "Info" / chevron).
 *   2. UIWindow.sendEvent drag rejection (>12.0 pt Euclidean from UITouchPhaseBegan),
 *      strict context guard (top_is_general && !top_is_about), accessibilityIdentifier check,
 *      and 24-hop superview walk (up from 12).
 *   3. Pure SwiftUI row container detection (28..120 pt height x >=180 pt width) for
 *      _UIHostingView / SwiftUI.ListCoreCellHost views not inheriting from UI*Cell, with
 *      anti-section-bleed stop containers and height-delta guard.
 *   4. Owning UINavigationController discovery verifying row_view is a descendant of nav.view
 *      in UISplitViewController window fallback.
 *   5. Dual async PSGAboutController recheck (450 ms first check + 900 ms second check)
 *      before replacing an empty controller with 3-section VayuAboutViewController.
 *   6. vayu_about27_mg_patch=0 by default (unsafe without trampoline) + real statfs/sysctl
 *      formatting with ZERO hardcoded storage lies.
 *
 * Zero Apple / ObjC / libm dependencies; 100% host-testable under C11 ASan + UBSan.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_F42_05_LOGIC_H
#define VAYU_F42_05_LOGIC_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Constants & thresholds
 * ========================================================================= */

#define VF42_BOOTARGS_MAX           8192u
#define VF42_KEY_MAX                128u
#define VF42_TITLE_MAX              160u
#define VF42_LINE_MAX               512u
#define VF42_PREFS_PREFIX           "vayu_prefs27"

#define VP42_TAP_VERIFY_MS          160
#define VP42_RECHECK1_MS            450
#define VP42_RECHECK2_MS            900
#define VP42_RECHECK2_DELTA_MS      (VP42_RECHECK2_MS - VP42_RECHECK1_MS)
#define VP42_STACK_MIN              2u
#define VP42_MIN_ABOUT_ROWS         5u   /* real About screen always has >= 5 rows */
#define VP42_MIN_ABOUT_LABELS       10u  /* >= 5 key/value label pairs */
#define VP42_HANDLED_VC_MAX         32u
#define VP42_TAP_WINDOW_MS          1800u
#define VP42_TAP_MAX_HOLD_MS        2500u
#define VP42_TOUCH_SLOTS_MAX        16u

/* Edge case 1 & 2 & 3 limits */
#define VP42_CELL_WALK_DEPTH        14u
#define VP42_CELL_WALK_NODES        256u
#define VP42_SUPERVIEW_MAX_HOPS     24
#define VP42_RESPONDER_MAX_HOPS     48
#define VP42_DRAG_MAX_PT            12.0
#define VP42_ROW_MIN_H              28.0
#define VP42_ROW_MAX_H              120.0
#define VP42_ROW_MIN_W              180.0
#define VP42_ROW_STEP_UP_DELTA_H    24.0
#define VP42_ROW_STEP_UP_WIDER_W    16.0

/* Device defaults (used ONLY when live sysctl/MG/plist cannot supply real values) */
#define VP42_DEFAULT_DEVICE_NAME    "POCO X3 Pro (vayu)"
#define VP42_DEFAULT_IOS_VERSION    "27.0.1"
#define VP42_DEFAULT_MODEL_NAME     "POCO X3 Pro (vayu)"
#define VP42_DEFAULT_MODEL_NUMBER   "iPhone10,3"
#define VP42_DEFAULT_SERIAL         "vayu"
#define VP42_DEFAULT_SOC            "SM8150 / Adreno 640"
#define VP42_DEFAULT_MODEM_FW_EN    "Not Available"
#define VP42_DEFAULT_MODEM_FW_RU    "\xD0\x9D\xD0\xB5\xD1\x82 \xD0\xB4\xD0\xB0\xD0\xBD\xD0\xBD\xD1\x8B\xD1\x85"
#define VP42_DEFAULT_MODEM_QMI      "QMI / SM8150"
#define VP42_UNAVAILABLE_EN         "Unavailable"
#define VP42_UNAVAILABLE_RU         "\xD0\x9D\xD0\xB5\xD0\xB4\xD0\xBE\xD1\x81\xD1\x82\xD1\x83\xD0\xBF\xD0\xBD\xD0\xBE"

/* =========================================================================
 * Boot-argument parsing (8192 B kern.bootargs, exact token match)
 * ========================================================================= */

static inline bool
vf42_token_is(const char *tok, size_t len, const char *key, size_t *value_at)
{
	size_t klen;

	if (tok == NULL || key == NULL || value_at == NULL) {
		return false;
	}
	klen = strlen(key);
	if (klen == 0 || len < klen + 1u) {
		return false;
	}
	if (memcmp(tok, key, klen) != 0 || tok[klen] != '=') {
		return false;
	}
	*value_at = klen + 1u;
	return true;
}

static inline bool
vf42_arg(const char *args, const char *key, char *out, size_t size)
{
	const char *p, *end;
	size_t at = 0;

	if (out != NULL && size > 0u) {
		out[0] = '\0';
	}
	if (args == NULL || key == NULL || *key == '\0') {
		return false;
	}
	for (p = args; *p != '\0'; p = end) {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		for (end = p; *end != '\0' && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r'; end++) {
		}
		if (vf42_token_is(p, (size_t)(end - p), key, &at)) {
			if (out != NULL && size > 0u) {
				size_t vlen = (size_t)(end - p) - at;
				if (vlen >= size) {
					vlen = size - 1u;
				}
				memcpy(out, p + at, vlen);
				out[vlen] = '\0';
			}
			return true;
		}
	}
	return false;
}

/* =========================================================================
 * Opt-in gate & MobileGestalt policy (vayu_about27_mg_patch=0 by default!)
 * ========================================================================= */

struct vp42_gate_state {
	int on;
	int about_fix;
	int native_push;
	int mg_patch;
	int cell27;
	int failed_open;
};

static inline int
vp42_cell27_on(const char *args)
{
	char val[32];
	return vf42_arg(args, "vayu_cell27", val, sizeof(val)) && atoi(val) != 0 ? 1 : 0;
}

static inline int
vp42_gate_readable(const char *args)
{
	char val[32];

	if (vf42_arg(args, "vayu_prefs27_f42", val, sizeof(val))) {
		return atoi(val) != 0 ? 1 : 0;
	}
	if (vf42_arg(args, "vayu_prefs27_f41", val, sizeof(val))) {
		return atoi(val) != 0 ? 1 : 0;
	}
	if (vf42_arg(args, "vayu_prefs27_f40", val, sizeof(val))) {
		return atoi(val) != 0 ? 1 : 0;
	}
	if (vf42_arg(args, "vayu_prefs27_f39", val, sizeof(val))) {
		return atoi(val) != 0 ? 1 : 0;
	}
	if (vf42_arg(args, "vayu_prefs27", val, sizeof(val))) {
		return atoi(val) != 0 ? 1 : 0;
	}
	if (vf42_arg(args, "nbdroot_launchd_merge", val, sizeof(val))) {
		return atoi(val) != 0 ? 1 : 0;
	}
	return 0;
}

static inline struct vp42_gate_state
vp42_resolve_gate(int sysctl_rc, const char *bootargs)
{
	struct vp42_gate_state s;
	char val[32];

	memset(&s, 0, sizeof(s));
	if (sysctl_rc != 0) {
		/* Fail-open inside Preferences sandbox when sysctlbyname returns EPERM/ENOMEM.
		 * mg_patch remains strictly 0 (unsafe without trampoline). */
		s.on = 1;
		s.about_fix = 1;
		s.native_push = 1;
		s.mg_patch = 0;
		s.cell27 = 0;
		s.failed_open = 1;
		return s;
	}

	s.on = vp42_gate_readable(bootargs);
	s.cell27 = vp42_cell27_on(bootargs);
	if (!s.on) {
		return s;
	}

	if (vf42_arg(bootargs, "vayu_about27_fix", val, sizeof(val))) {
		s.about_fix = atoi(val) != 0 ? 1 : 0;
	} else {
		s.about_fix = 1;
	}

	if (!s.about_fix) {
		s.native_push = 0;
	} else if (vf42_arg(bootargs, "vayu_about27_native_push", val, sizeof(val))) {
		s.native_push = atoi(val) != 0 ? 1 : 0;
	} else {
		s.native_push = 1;
	}

	/* Strictly 0 by default; only explicit vayu_about27_mg_patch=1 arms MG prologue patch */
	s.mg_patch = (vf42_arg(bootargs, "vayu_about27_mg_patch", val, sizeof(val)) && atoi(val) != 0) ? 1 : 0;
	return s;
}

static inline bool
vp42_bool_override(const char *args, const char *name, int *out, const char **why)
{
	static _Thread_local char why_buf[VF42_KEY_MAX + 64];
	char key[VF42_KEY_MAX];
	char val[32];
	int n;

	if (args == NULL || name == NULL || *name == '\0' || out == NULL) {
		return false;
	}
	n = snprintf(key, sizeof(key), "vayu_bool_%s", name);
	if (n < 0 || (size_t)n >= sizeof(key)) {
		return false;
	}
	if (!vf42_arg(args, key, val, sizeof(val))) {
		return false;
	}
	*out = atoi(val) != 0 ? 1 : 0;
	if (why != NULL) {
		snprintf(why_buf, sizeof(why_buf), "%s=%s (boot argument)", key, val);
		*why = why_buf;
	}
	return true;
}

static inline bool
vp42_mg_resolve(const char *args, const char *name, int has_cell, bool *answer, const char **why)
{
	int over = 0;

	if (answer != NULL) *answer = false;
	if (why != NULL) *why = NULL;
	if (name == NULL || *name == '\0') {
		return false;
	}
	if (args != NULL && vp42_bool_override(args, name, &over, why)) {
		if (answer != NULL) *answer = over != 0;
		return true;
	}
	if (strcmp(name, "DeviceSupportsBatteryInformation") == 0) {
		if (answer != NULL) *answer = true;
		if (why != NULL) *why = "battery info supported";
		return true;
	}
	if (strcmp(name, "wapi") == 0) {
		if (answer != NULL) *answer = false;
		if (why != NULL) *why = "no WAPI regulatory build";
		return true;
	}
	if (strcmp(name, "MedusaPIPCapability") == 0) {
		if (answer != NULL) *answer = false;
		if (why != NULL) *why = "phone form factor";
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
 * Edge Case 1: UTF-8 normalization & multi-string row matching
 * ========================================================================= */

/* UTF-8 ASCII + Cyrillic lowercase normalization (trims leading/trailing whitespace) */
static inline bool
vp42_normalize_title(const char *in, char *out, size_t size)
{
	const char *p, *end;
	size_t pos = 0;

	if (out == NULL || size == 0u) return false;
	out[0] = '\0';
	if (in == NULL) return false;
	p = in;
	end = in + strlen(in);
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
	while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) end--;
	while (p < end) {
		unsigned char b0 = (unsigned char)*p;
		if (b0 < 0x80u) {
			if (pos + 1u >= size) { out[0] = '\0'; return false; }
			if (b0 >= 'A' && b0 <= 'Z') b0 = (unsigned char)(b0 - 'A' + 'a');
			out[pos++] = (char)b0;
			p++;
			continue;
		}
		if ((b0 == 0xD0u || b0 == 0xD1u) && p + 1 < end && (((unsigned char)p[1]) & 0xC0u) == 0x80u) {
			uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)((unsigned char)p[1] & 0x3Fu);
			if (cp >= 0x0410u && cp <= 0x042Fu) cp += 0x20u;
			else if (cp == 0x0401u) cp = 0x0451u;
			if (pos + 2u >= size) { out[0] = '\0'; return false; }
			out[pos++] = (char)(0xC0u | (cp >> 6));
			out[pos++] = (char)(0x80u | (cp & 0x3Fu));
			p += 2;
			continue;
		}
		if (pos + 1u >= size) { out[0] = '\0'; return false; }
		out[pos++] = *p++;
	}
	out[pos] = '\0';
	return true;
}

static inline int
vp42_title_is_about(const char *title)
{
	char norm[VF42_TITLE_MAX];

	if (title == NULL || *title == '\0' || !vp42_normalize_title(title, norm, sizeof(norm))) {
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
vp42_title_is_general(const char *title)
{
	char norm[VF42_TITLE_MAX];

	if (title == NULL || *title == '\0' || !vp42_normalize_title(title, norm, sizeof(norm))) {
		return 0;
	}
	return strcmp(norm, "general") == 0 ||
	    /* "основные" */
	    strcmp(norm, "\xD0\xBE\xD1\x81\xD0\xBD\xD0\xBE\xD0\xB2\xD0\xBD\xD1\x8B\xD0\xB5") == 0;
}

static inline int
vp42_specifier_is_about(const char *spec_id, const char *spec_name,
    const char *bundle_prop, const char *detail_cls)
{
	char norm[VF42_TITLE_MAX];

	if (spec_id != NULL && spec_id[0] != '\0' &&
	    vp42_normalize_title(spec_id, norm, sizeof(norm))) {
		if (strcmp(norm, "about") == 0 ||
		    strcmp(norm, "com.apple.settings.about") == 0 ||
		    strcmp(norm, "com.apple.settings.general.about") == 0 ||
		    strcmp(norm, "general/about") == 0 ||
		    strcmp(norm, "aboutsettings") == 0) {
			return 1;
		}
	}
	if (vp42_title_is_about(spec_name)) {
		return 1;
	}
	if (bundle_prop != NULL && bundle_prop[0] != '\0' &&
	    vp42_normalize_title(bundle_prop, norm, sizeof(norm))) {
		if (strstr(norm, "aboutsettings") != NULL) {
			return 1;
		}
	}
	if (detail_cls != NULL && detail_cls[0] != '\0') {
		if (strstr(detail_cls, "PSGAboutController") != NULL ||
		    strstr(detail_cls, "AboutController") != NULL ||
		    strstr(detail_cls, "AboutSettings") != NULL) {
			return 1;
		}
	}
	return 0;
}

static inline int
vp42_string_is_about_candidate(const char *s)
{
	if (s == NULL || s[0] == '\0') return 0;
	if (vp42_title_is_about(s)) return 1;
	if (vp42_specifier_is_about(s, s, NULL, NULL)) return 1;
	return 0;
}

/*
 * Streaming multi-string accumulator for view subtree scanning.
 * Replaces f41's first-string-only vp41_extract_view_text() so leading SF Symbol
 * accessibilityLabels ("Info", "chevron.forward") never shadow "About".
 */
struct vp42_text_scan {
	size_t total_strings;
	int    matched_about;
	char   first_nonempty[VF42_TITLE_MAX];
	char   matched_text[VF42_TITLE_MAX];
};

static inline void
vp42_text_scan_init(struct vp42_text_scan *sc)
{
	if (sc == NULL) return;
	memset(sc, 0, sizeof(*sc));
}

static inline int
vp42_text_scan_feed(struct vp42_text_scan *sc, const char *s)
{
	if (sc == NULL || s == NULL || s[0] == '\0') return 0;

	/* Ignore pure whitespace strings so they don't count as meaningful text */
	const char *p = s;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (*p == '\0') return 0;

	sc->total_strings++;
	if (sc->first_nonempty[0] == '\0') {
		snprintf(sc->first_nonempty, sizeof(sc->first_nonempty), "%s", p);
	}
	if (!sc->matched_about && vp42_string_is_about_candidate(s)) {
		sc->matched_about = 1;
		snprintf(sc->matched_text, sizeof(sc->matched_text), "%s", p);
		return 1;
	}
	return sc->matched_about;
}

static inline int
vp42_candidates_contain_about(const char *const *candidates, size_t count)
{
	struct vp42_text_scan sc;

	if (candidates == NULL) return 0;
	vp42_text_scan_init(&sc);
	for (size_t i = 0; i < count; i++) {
		if (vp42_text_scan_feed(&sc, candidates[i])) {
			return 1;
		}
	}
	return 0;
}

static inline int
vp42_url_is_about(const char *url)
{
	char norm[VF42_TITLE_MAX * 2u];

	if (url == NULL || url[0] == '\0' || !vp42_normalize_title(url, norm, sizeof(norm))) {
		return 0;
	}
	return (strstr(norm, "com.apple.settings.about") != NULL ||
	        strstr(norm, "com.apple.settings.general/about") != NULL ||
	        strstr(norm, "root=general&path=about") != NULL ||
	        strstr(norm, "aboutsettings") != NULL) ? 1 : 0;
}

static inline int
vp42_class_is_about_like(const char *cls)
{
	if (cls == NULL || *cls == '\0') return 0;
	if (strstr(cls, "VayuAboutViewController") != NULL ||
	    strstr(cls, "PSGAboutController") != NULL ||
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
vp42_class_is_general_like(const char *cls)
{
	if (cls == NULL || *cls == '\0') return 0;
	return strstr(cls, "GeneralSettings") != NULL ||
	    strstr(cls, "PSGGeneralController") != NULL ||
	    (strstr(cls, "General") != NULL && strstr(cls, "Controller") != NULL);
}

static inline int
vp42_class_is_exhost(const char *cls)
{
	return (cls != NULL && strstr(cls, "EXHost") != NULL) ? 1 : 0;
}

static inline int
vp42_class_is_swiftui_hosting(const char *cls)
{
	if (cls == NULL || *cls == '\0') return 0;
	return strstr(cls, "HostingController") != NULL ? 1 : 0;
}

static inline int
vp42_selection_is_about(int top_is_general, const struct vp42_text_scan *scan,
    const char *a11y_label, const char *a11y_id,
    long section, long row, long section_count)
{
	if (scan != NULL && scan->matched_about) {
		return 1;
	}
	if (vp42_string_is_about_candidate(a11y_label) ||
	    vp42_string_is_about_candidate(a11y_id)) {
		return 1;
	}
	if (top_is_general) {
		int no_text = (scan == NULL || scan->total_strings == 0u) &&
		              (a11y_label == NULL || a11y_label[0] == '\0') &&
		              (a11y_id == NULL || a11y_id[0] == '\0');
		if (no_text && row == 0) {
			if (section == 1 && section_count >= 2) {
				return 1;
			}
			if (section == 0 && section_count == 1) {
				return 1;
			}
		}
	}
	return 0;
}

/* =========================================================================
 * Edge Case 2: Touch tap vs scroll-drag (>12.0 pt) & context guard
 * ========================================================================= */

static inline int
vp42_is_drag(double x0, double y0, double x1, double y1)
{
	if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1)) {
		return 1;
	}
	double dx = x1 - x0;
	double dy = y1 - y0;
	/* Equivalent to hypot(dx, dy) > 12.0 without libm link dependency */
	return (dx * dx + dy * dy) > (VP42_DRAG_MAX_PT * VP42_DRAG_MAX_PT) ? 1 : 0;
}

static inline int
vp42_context_allows_about_tap(int top_is_general, int top_is_about)
{
	return (top_is_general && !top_is_about) ? 1 : 0;
}

struct vp42_touch_slot {
	uintptr_t touch_ptr;
	double    start_x;
	double    start_y;
	uint64_t  began_ms;
	int       moved_too_far;
	int       in_use;
};

struct vp42_touch_tracker {
	struct vp42_touch_slot slots[VP42_TOUCH_SLOTS_MAX];
	size_t next_evict;
};

static inline void
vp42_touch_began(struct vp42_touch_tracker *tr, uintptr_t touch_ptr,
    double x, double y, uint64_t now_ms)
{
	if (tr == NULL || touch_ptr == 0u) return;
	size_t idx = VP42_TOUCH_SLOTS_MAX;
	for (size_t i = 0; i < VP42_TOUCH_SLOTS_MAX; i++) {
		if (tr->slots[i].in_use && tr->slots[i].touch_ptr == touch_ptr) {
			idx = i;
			break;
		}
		if (!tr->slots[i].in_use && idx == VP42_TOUCH_SLOTS_MAX) {
			idx = i;
		}
	}
	if (idx == VP42_TOUCH_SLOTS_MAX) {
		idx = tr->next_evict;
		tr->next_evict = (tr->next_evict + 1u) % VP42_TOUCH_SLOTS_MAX;
	}
	tr->slots[idx].touch_ptr = touch_ptr;
	tr->slots[idx].start_x = x;
	tr->slots[idx].start_y = y;
	tr->slots[idx].began_ms = now_ms;
	tr->slots[idx].moved_too_far = (!isfinite(x) || !isfinite(y)) ? 1 : 0;
	tr->slots[idx].in_use = 1;
}

static inline void
vp42_touch_moved(struct vp42_touch_tracker *tr, uintptr_t touch_ptr, double x, double y)
{
	if (tr == NULL || touch_ptr == 0u) return;
	for (size_t i = 0; i < VP42_TOUCH_SLOTS_MAX; i++) {
		if (tr->slots[i].in_use && tr->slots[i].touch_ptr == touch_ptr) {
			if (!tr->slots[i].moved_too_far &&
			    vp42_is_drag(tr->slots[i].start_x, tr->slots[i].start_y, x, y)) {
				tr->slots[i].moved_too_far = 1;
			}
			return;
		}
	}
}

static inline void
vp42_touch_cancelled(struct vp42_touch_tracker *tr, uintptr_t touch_ptr)
{
	if (tr == NULL || touch_ptr == 0u) return;
	for (size_t i = 0; i < VP42_TOUCH_SLOTS_MAX; i++) {
		if (tr->slots[i].in_use && tr->slots[i].touch_ptr == touch_ptr) {
			tr->slots[i].in_use = 0;
			tr->slots[i].touch_ptr = 0u;
			return;
		}
	}
}

static inline int
vp42_touch_ended_is_tap(struct vp42_touch_tracker *tr, uintptr_t touch_ptr,
    double end_x, double end_y, uint64_t now_ms)
{
	if (tr == NULL || touch_ptr == 0u) return 0;
	for (size_t i = 0; i < VP42_TOUCH_SLOTS_MAX; i++) {
		if (tr->slots[i].in_use && tr->slots[i].touch_ptr == touch_ptr) {
			struct vp42_touch_slot s = tr->slots[i];
			tr->slots[i].in_use = 0;
			tr->slots[i].touch_ptr = 0u;
			if (s.moved_too_far) return 0;
			if (vp42_is_drag(s.start_x, s.start_y, end_x, end_y)) return 0;
			if (now_ms < s.began_ms || (now_ms - s.began_ms) > VP42_TAP_MAX_HOLD_MS) return 0;
			return 1;
		}
	}
	return 0; /* No matching UITouchPhaseBegan recorded -> reject */
}

/* =========================================================================
 * Edge Case 3: Pure SwiftUI row container detection (28..120 pt x >=180 pt)
 * ========================================================================= */

static inline int
vp42_class_is_cell_like(const char *cls)
{
	if (cls == NULL || cls[0] == '\0') return 0;
	return (strstr(cls, "CollectionViewCell") != NULL ||
	        strstr(cls, "TableViewCell") != NULL ||
	        strstr(cls, "ListCell") != NULL ||
	        strstr(cls, "ListCoreCell") != NULL ||
	        strstr(cls, "CellHost") != NULL ||
	        strstr(cls, "SettingsCell") != NULL ||
	        strstr(cls, "PreferenceCell") != NULL) ? 1 : 0;
}

static inline int
vp42_class_is_row_stop_container(const char *cls)
{
	if (cls == NULL || cls[0] == '\0') return 0;
	/* Never climb past the scrolling list / window / VC wrapper */
	if (vp42_class_is_cell_like(cls)) return 0;
	return (strstr(cls, "UIScrollView") != NULL ||
	        strstr(cls, "UITableView") != NULL ||
	        strstr(cls, "UICollectionView") != NULL ||
	        strstr(cls, "CollectionView") != NULL ||
	        strstr(cls, "UIWindow") != NULL ||
	        strstr(cls, "UILayoutContainerView") != NULL ||
	        strstr(cls, "UINavigationTransitionView") != NULL ||
	        strstr(cls, "UIViewControllerWrapperView") != NULL) ? 1 : 0;
}

static inline int
vp42_bounds_is_settings_row(double width, double height)
{
	if (!isfinite(width) || !isfinite(height)) return 0;
	return (width >= VP42_ROW_MIN_W &&
	        height >= VP42_ROW_MIN_H &&
	        height <= VP42_ROW_MAX_H) ? 1 : 0;
}

/*
 * Allow stepping up from an inner row-sized view (e.g. 200x32 sub-stack or 360x44
 * empty highlight overlay) to a wrapping single-row host (e.g. 360x48) ONLY if:
 *   - parent is still row-sized (28..120 x >=180), AND
 *   - parent_h <= inner_h + 24.0 (prevents jumping into a 2-row 88+ pt section wrapper!), AND
 *   - EITHER inner had 0 strings (empty overlay) OR parent is strictly wider (+16 pt,
 *     meaning inner was only a horizontal slice of the same single row).
 */
static inline int
vp42_row_step_up_allowed(size_t inner_total_strings, double inner_w, double inner_h,
    double parent_w, double parent_h)
{
	if (!vp42_bounds_is_settings_row(parent_w, parent_h)) return 0;
	if (!isfinite(inner_w) || !isfinite(inner_h)) return 0;
	if (parent_h > inner_h + VP42_ROW_STEP_UP_DELTA_H) return 0;
	if (inner_total_strings == 0u) return 1;
	if (parent_w >= inner_w + VP42_ROW_STEP_UP_WIDER_W) return 1;
	return 0;
}

/* =========================================================================
 * Edge Case 4: Owning UINavigationController scoring (UISplitViewController safe)
 * ========================================================================= */

/*
 * Returns 0 if ineligible, >0 score if eligible.
 * When has_hint_view == 1, strictly REQUIRES contains_hint_view == 1 so we NEVER
 * pick the wrong column of a UISplitViewController.
 */
static inline unsigned
vp42_score_nav_candidate(int has_hint_view, int contains_hint_view,
    int top_is_general, int top_is_about, unsigned stack_depth, int is_key_window)
{
	if (has_hint_view && !contains_hint_view) {
		return 0u;
	}
	unsigned score = 1u + (stack_depth < 32u ? stack_depth : 32u);
	if (contains_hint_view) score += 1000u;
	if (is_key_window) score += 20u;
	if (top_is_general && !top_is_about) score += 200u;
	if (top_is_about && score > 50u) score -= 50u;
	return score;
}

/* =========================================================================
 * Edge Case 5: Dual-pass async PSGAboutController recheck (450 ms + 900 ms)
 * ========================================================================= */

enum vp42_vc_stage {
	VP42_STAGE_NONE         = 0,
	VP42_STAGE_NATIVE_WAIT1 = 1, /* native tried / pushed; 450 ms recheck #1 pending */
	VP42_STAGE_NATIVE_WAIT2 = 2, /* 450 ms saw empty; 900 ms recheck #2 pending */
	VP42_STAGE_POPULATED    = 3  /* VayuAboutViewController or populated table visible */
};

struct vp42_vc_ring {
	uintptr_t ptrs[VP42_HANDLED_VC_MAX];
	uint8_t   stage[VP42_HANDLED_VC_MAX];
	size_t    next;
};

static inline uint8_t
vp42_vc_stage_get(const struct vp42_vc_ring *r, uintptr_t vc_ptr)
{
	if (r == NULL || vc_ptr == 0u) return VP42_STAGE_NONE;
	for (size_t i = 0; i < VP42_HANDLED_VC_MAX; i++) {
		if (r->ptrs[i] == vc_ptr) return r->stage[i];
	}
	return VP42_STAGE_NONE;
}

static inline void
vp42_vc_stage_set(struct vp42_vc_ring *r, uintptr_t vc_ptr, uint8_t st)
{
	if (r == NULL || vc_ptr == 0u) return;
	for (size_t i = 0; i < VP42_HANDLED_VC_MAX; i++) {
		if (r->ptrs[i] == vc_ptr) {
			r->stage[i] = st;
			return;
		}
	}
	r->ptrs[r->next] = vc_ptr;
	r->stage[r->next] = st;
	r->next = (r->next + 1u) % VP42_HANDLED_VC_MAX;
}

static inline int
vp42_reentry_enter(int *guard)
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
vp42_reentry_leave(int *guard)
{
	if (guard != NULL && *guard > 0) (*guard)--;
}

struct vp42_tap_state {
	uint64_t  seq;
	uint64_t  tap_ms;
	uintptr_t nav_ptr;
	uintptr_t parent_ptr;
	unsigned  depth_before;
	int       push_seen;
	int       is_ru;
};

static inline void
vp42_tap_arm(struct vp42_tap_state *t, uint64_t now_ms, uintptr_t nav_ptr,
    uintptr_t parent_ptr, unsigned depth_before, int is_ru)
{
	if (t == NULL) return;
	t->seq++;
	t->tap_ms = now_ms;
	t->nav_ptr = nav_ptr;
	t->parent_ptr = parent_ptr;
	t->depth_before = depth_before;
	t->push_seen = 0;
	t->is_ru = is_ru ? 1 : 0;
}

static inline void
vp42_tap_note_push(struct vp42_tap_state *t, uintptr_t nav_ptr)
{
	if (t == NULL || t->nav_ptr == 0u) return;
	if (nav_ptr == 0u || nav_ptr == t->nav_ptr) {
		t->push_seen = 1;
	}
}

static inline int
vp42_tap_is_active(const struct vp42_tap_state *t, uint64_t now_ms, uintptr_t nav_ptr)
{
	if (t == NULL || t->seq == 0u || t->nav_ptr == 0u) return 0;
	if (nav_ptr != 0u && nav_ptr != t->nav_ptr) return 0;
	if (now_ms < t->tap_ms || (now_ms - t->tap_ms) > VP42_TAP_WINDOW_MS) return 0;
	return 1;
}

static inline int
vp42_tap_needs_fallback_push(const struct vp42_tap_state *t, uint64_t expected_seq,
    int native_push_on, uintptr_t cur_top_ptr, unsigned cur_depth, int cur_top_is_about)
{
	if (t == NULL || !native_push_on || expected_seq == 0u || t->seq != expected_seq) {
		return 0;
	}
	if (cur_top_is_about) {
		return 0;
	}
	if (cur_top_ptr == t->parent_ptr && cur_depth <= t->depth_before) {
		return 1;
	}
	return 0;
}

static inline int
vp42_show_nil_needs_substitute(const struct vp42_tap_state *t, uint64_t now_ms,
    int native_push_on, uintptr_t nav_ptr, uintptr_t vc_ptr)
{
	if (!native_push_on || vc_ptr != 0u) return 0;
	return vp42_tap_is_active(t, now_ms, nav_ptr);
}

struct vp42_observation {
	int      native_push_on;
	int      is_hosting;
	int      is_exhost;
	int      is_about_class;
	int      title_is_about;
	int      title_is_other_nonempty;
	int      parent_is_general;
	int      general_loaded;
	int      active_about_tap;
	uint8_t  vc_stage;
	unsigned depth_after;
	unsigned subviews;
	unsigned table_rows;
	unsigned non_empty_labels;
};

enum vp42_push_action {
	VP42_ACT_LEAVE               = 0,
	VP42_ACT_WATCH               = 1,
	VP42_ACT_NATIVE_FIRST        = 2,
	VP42_ACT_WAIT_SECOND_RECHECK = 3, /* 450 ms -> wait until 900 ms total before replacing */
	VP42_ACT_POPULATE            = 4  /* 900 ms still empty -> swap to 3-section VayuAboutViewController */
};

static inline int
vp42_has_sufficient_about_content(const struct vp42_observation *o)
{
	if (o == NULL) return 0;
	if (o->table_rows >= VP42_MIN_ABOUT_ROWS) return 1;
	if (o->non_empty_labels >= VP42_MIN_ABOUT_LABELS) return 1;
	return 0;
}

static inline enum vp42_push_action
vp42_push_decide(const struct vp42_observation *o)
{
	if (o == NULL || !o->native_push_on || o->depth_after < VP42_STACK_MIN) {
		return VP42_ACT_LEAVE;
	}
	if (o->vc_stage >= VP42_STAGE_POPULATED) {
		return VP42_ACT_LEAVE;
	}
	if (o->is_about_class || o->title_is_about) {
		return VP42_ACT_WATCH;
	}
	if (!o->title_is_other_nonempty && (o->is_hosting || o->is_exhost)) {
		if (o->active_about_tap) {
			return VP42_ACT_WATCH;
		}
		if (o->parent_is_general && o->depth_after >= 3u) {
			return VP42_ACT_WATCH;
		}
	}
	return VP42_ACT_LEAVE;
}

static inline enum vp42_push_action
vp42_recheck_decide(const struct vp42_observation *o)
{
	int is_candidate = 0;

	if (o == NULL || !o->native_push_on || o->depth_after < VP42_STACK_MIN) {
		return VP42_ACT_LEAVE;
	}
	if (o->vc_stage >= VP42_STAGE_POPULATED || vp42_has_sufficient_about_content(o)) {
		return VP42_ACT_LEAVE;
	}
	if (o->is_about_class || o->title_is_about) {
		is_candidate = 1;
	} else if (!o->title_is_other_nonempty && (o->is_hosting || o->is_exhost) &&
	           (o->active_about_tap || (o->parent_is_general && o->depth_after >= 3u))) {
		is_candidate = 1;
	}
	if (!is_candidate) {
		return VP42_ACT_LEAVE;
	}
	/* Step 1: Non-PSGAboutController empty host -> try native PSGAboutController first */
	if (!o->is_about_class && o->vc_stage == VP42_STAGE_NONE) {
		return VP42_ACT_NATIVE_FIRST;
	}
	/* Step 2: Async PSGAboutController still loading at 450 ms -> give second chance at 900 ms */
	if (o->is_about_class && o->vc_stage < VP42_STAGE_NATIVE_WAIT2) {
		return VP42_ACT_WAIT_SECOND_RECHECK;
	}
	/* Step 3: Still empty at 900 ms (or native already failed) -> populate 3-section VayuAboutViewController */
	return VP42_ACT_POPULATE;
}

/* =========================================================================
 * Real statfs / sysctl About formatters (ZERO hardcoded storage lies!)
 * ========================================================================= */

static inline const char *
vp42_device_name_fallback(const char *ui_name, const char *hostname)
{
	if (ui_name != NULL && ui_name[0] != '\0' &&
	    strcmp(ui_name, "localhost") != 0 && strcmp(ui_name, "iPhone") != 0) {
		return ui_name;
	}
	if (hostname != NULL && hostname[0] != '\0' &&
	    strcmp(hostname, "localhost") != 0 && strcmp(hostname, "iPhone") != 0) {
		return hostname;
	}
	return VP42_DEFAULT_DEVICE_NAME;
}

static inline int
vp42_format_ios_version(const char *prod_ver, const char *build_ver, char *out, size_t size)
{
	const char *pv = (prod_ver != NULL && prod_ver[0] != '\0') ? prod_ver : VP42_DEFAULT_IOS_VERSION;
	int n;

	if (out == NULL || size == 0u) return 0;
	if (build_ver != NULL && build_ver[0] != '\0') {
		n = snprintf(out, size, "%s (%s)", pv, build_ver);
	} else {
		n = snprintf(out, size, "%s", pv);
	}
	if (n < 0) { out[0] = '\0'; return 0; }
	if ((size_t)n >= size) { out[size - 1u] = '\0'; return (int)(size - 1u); }
	return n;
}

static inline const char *
vp42_model_name_fallback(const char *mg_marketing_name)
{
	if (mg_marketing_name != NULL && mg_marketing_name[0] != '\0') {
		return mg_marketing_name;
	}
	return VP42_DEFAULT_MODEL_NAME;
}

static inline const char *
vp42_model_number_fallback(const char *mg_model_num, const char *hw_machine, const char *hw_model)
{
	if (mg_model_num != NULL && mg_model_num[0] != '\0') return mg_model_num;
	if (hw_machine != NULL && hw_machine[0] != '\0') return hw_machine;
	if (hw_model != NULL && hw_model[0] != '\0') return hw_model;
	return VP42_DEFAULT_MODEL_NUMBER;
}

static inline const char *
vp42_serial_fallback(const char *mg_serial, const char *sysctl_serial, const char *mg_udid)
{
	if (mg_serial != NULL && mg_serial[0] != '\0') return mg_serial;
	if (sysctl_serial != NULL && sysctl_serial[0] != '\0') return sysctl_serial;
	if (mg_udid != NULL && mg_udid[0] != '\0') return mg_udid;
	return VP42_DEFAULT_SERIAL;
}

static inline const char *
vp42_wifi_addr_fallback(const char *en0_mac, const char *mg_wifi, int is_ru)
{
	if (en0_mac != NULL && en0_mac[0] != '\0') return en0_mac;
	if (mg_wifi != NULL && mg_wifi[0] != '\0') return mg_wifi;
	return is_ru ? VP42_UNAVAILABLE_RU : VP42_UNAVAILABLE_EN;
}

static inline const char *
vp42_modem_fw_fallback(const char *mg_bb_ver, const char *ct_fw_ver, int qmi_present, int is_ru)
{
	if (mg_bb_ver != NULL && mg_bb_ver[0] != '\0') return mg_bb_ver;
	if (ct_fw_ver != NULL && ct_fw_ver[0] != '\0') return ct_fw_ver;
	if (qmi_present) return VP42_DEFAULT_MODEM_QMI;
	return is_ru ? VP42_DEFAULT_MODEM_FW_RU : VP42_DEFAULT_MODEM_FW_EN;
}

/*
 * Real statfs() byte formatter (base-10 SI like Apple iOS Settings):
 *   - statfs_ok == 0 -> "Unavailable" / "Недоступно" (ZERO hardcoded "128 GB" lies!)
 *   - >= 1 GB: shows 1 decimal if fractional (e.g. "119.4 GB", "52.8 GB"),
 *              or whole GB when exact tenth is .0 (e.g. "128 GB", "256 GB").
 *   - < 1 GB: shows MB (e.g. "840 MB").
 */
static inline int
vp42_format_statfs_bytes(int statfs_ok, uint64_t bytes, int is_ru, char *out, size_t size)
{
	int n;

	if (out == NULL || size == 0u) return 0;
	out[0] = '\0';
	if (!statfs_ok) {
		n = snprintf(out, size, "%s", is_ru ? VP42_UNAVAILABLE_RU : VP42_UNAVAILABLE_EN);
	} else if (bytes >= 1000000000ULL) {
		/* Round to nearest 0.1 GB (100,000,000 bytes) */
		uint64_t tenths = (bytes + 50000000ULL) / 100000000ULL;
		uint64_t whole = tenths / 10ULL;
		uint64_t frac = tenths % 10ULL;
		if (frac == 0ULL) {
			n = snprintf(out, size, "%llu GB", (unsigned long long)whole);
		} else {
			n = snprintf(out, size, "%llu.%llu GB",
			    (unsigned long long)whole, (unsigned long long)frac);
		}
	} else {
		uint64_t mb = (bytes + 500000ULL) / 1000000ULL;
		n = snprintf(out, size, "%llu MB", (unsigned long long)mb);
	}
	if (n < 0) { out[0] = '\0'; return 0; }
	if ((size_t)n >= size) { out[size - 1u] = '\0'; return (int)(size - 1u); }
	return n;
}

static inline int
vp42_format_gib(uint64_t bytes, char *out, size_t size)
{
	uint64_t whole, rem;
	int n;

	if (out == NULL || size == 0u) return 0;
	out[0] = '\0';
	whole = bytes / 1073741824ULL;
	rem = bytes % 1073741824ULL;
	if (rem >= 536870912ULL) whole++;
	n = snprintf(out, size, "%llu GB", (unsigned long long)whole);
	if (n < 0) { out[0] = '\0'; return 0; }
	if ((size_t)n >= size) { out[size - 1u] = '\0'; return (int)(size - 1u); }
	return n;
}

static inline int
vp42_format_kernel(const char *osrelease, const char *osversion, const char *kern_version,
    char *out, size_t size)
{
	const char *xnu = NULL;
	char xnu_num[32] = "";
	int n;

	if (out == NULL || size == 0u) return 0;
	out[0] = '\0';
	if (kern_version != NULL) {
		xnu = strstr(kern_version, "xnu-");
		if (xnu != NULL) {
			xnu += 4;
			size_t i = 0;
			while (xnu[i] >= '0' && xnu[i] <= '9' && i + 1u < sizeof(xnu_num)) {
				xnu_num[i] = xnu[i];
				i++;
			}
			xnu_num[i] = '\0';
		}
	}
	if (xnu_num[0] != '\0') {
		if (osrelease != NULL && osrelease[0] != '\0' && osversion != NULL && osversion[0] != '\0') {
			n = snprintf(out, size, "XNU %s (Darwin %s / %s)", xnu_num, osrelease, osversion);
		} else if (osrelease != NULL && osrelease[0] != '\0') {
			n = snprintf(out, size, "XNU %s (Darwin %s)", xnu_num, osrelease);
		} else if (osversion != NULL && osversion[0] != '\0') {
			n = snprintf(out, size, "XNU %s (%s)", xnu_num, osversion);
		} else {
			n = snprintf(out, size, "XNU %s", xnu_num);
		}
	} else if (osrelease != NULL && osrelease[0] != '\0' && osversion != NULL && osversion[0] != '\0') {
		n = snprintf(out, size, "Darwin %s (%s)", osrelease, osversion);
	} else if (osrelease != NULL && osrelease[0] != '\0') {
		n = snprintf(out, size, "Darwin %s", osrelease);
	} else {
		return 0;
	}
	if (n < 0) { out[0] = '\0'; return 0; }
	if ((size_t)n >= size) { out[size - 1u] = '\0'; return (int)(size - 1u); }
	return n;
}

static inline int
vp42_format_bt_status(const char *bt_addr, int uart_ready, int daemon_ready,
    int is_ru, char *out, size_t size)
{
	int n;

	if (out == NULL || size == 0u) return 0;
	out[0] = '\0';
	if (bt_addr != NULL && bt_addr[0] != '\0') {
		if (daemon_ready) {
			n = snprintf(out, size, "%s (%s)", bt_addr,
			    is_ru ? "\xD0\xB0\xD0\xBA\xD1\x82\xD0\xB8\xD0\xB2\xD0\xB5\xD0\xBD" : "Active");
		} else if (uart_ready) {
			n = snprintf(out, size, "%s (HCI Ready)", bt_addr);
		} else {
			n = snprintf(out, size, "%s", bt_addr);
		}
	} else if (daemon_ready) {
		n = snprintf(out, size, "%s",
		    is_ru ? "\xD0\x92\xD0\xBA\xD0\xBB. (HCI Ready)" : "On (HCI Ready)");
	} else if (uart_ready) {
		n = snprintf(out, size, "%s",
		    is_ru ? "UART \xD0\xB3\xD0\xBE\xD1\x82\xD0\xBE\xD0\xB2" : "HCI UART Ready");
	} else {
		n = snprintf(out, size, "%s",
		    is_ru ? VP42_UNAVAILABLE_RU : VP42_UNAVAILABLE_EN);
	}
	if (n < 0) { out[0] = '\0'; return 0; }
	if ((size_t)n >= size) { out[size - 1u] = '\0'; return (int)(size - 1u); }
	return n;
}

#endif /* VAYU_F42_05_LOGIC_H */
