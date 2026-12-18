/*
 * vayu_prefs27_f33_logic.h -- pure C11 decisions for libhakios-prefs27 (f33).
 *
 * f33 keeps the f31b/f32 boot arguments (all default off) and answers the one question the f32f
 * run left open.  f32f stopped logging right after "mg27-key #4 TouchDelivery120Hz" and Settings
 * went back to the Home Screen; f32d (the same build with the gate off, so with no hooks at all)
 * logged 40 keys and worked.  The difference was the hook layer: f32's NSBundle swizzles called
 * install_about_hooks() from inside -[NSBundle load]/ -loadAndReturnError: (f32.m:816, 834) and
 * the viewDidLoad swizzle called it on every controller (f32.m:863), while the installer held
 * hook_lock across class_getInstanceMethod()/method_setImplementation() (f32.m:1495-1549) --
 * our lock around the objc runtime lock, taken from under CFBundle's bundle lock, with the lock
 * dropped and retaken around every say_always().  That is a lock-order inversion against the
 * first bundle load of the launch, and the launch watchdog ends it.
 *
 * So f33's rules, which this header encodes and test_f33_prefs27.c pins down:
 *   - the push only ever decides WATCH (vp33_push_decide): nothing mutates UIKit from inside a
 *     UIKit call, so a push cannot be re-entered (f32 called -view there, f32.m:998);
 *   - a hook body runs only when it is the outermost entry and touches none of the API it
 *     replaced (vp33_hook_body_allowed / vp33_reentry_enter);
 *   - the 600 ms recheck decides native-first (load AboutSettings.bundle, use its
 *     PSGAboutController) and only then the real-facts table (vp33_recheck_decide), and the table
 *     is drawn only when there are real rows and the pane drew none of its own
 *     (vp33_table_population_ok).
 *
 * Everything here is a pure function, so the host test can exercise every branch without a phone.
 *
 * Boot arguments (all default off):
 *
 *   vayu_prefs27=1                      the shim itself; without it nothing below runs
 *   vayu_about27_fix=1                  About panes diagnostics/hooks.  Needs the gate; absent
 *                                       (with the gate on) means on; =0 turns it off.
 *   vayu_about27_mg_patch=1             arm64e MGGetBoolAnswer prologue patch; independent of
 *                                       the gate, as in f31/f32.
 *   vayu_about27_native_push=1          About native PSGAboutController + table fallback.
 *                                       Needs the gate and the about fix (which defaults on).
 *   vayu_cell27=1                       pretend this phone has a cellular line
 *   vayu_prefs27_backoff=1              (parsed for the old command lines; f33 no longer
 *                                       interposes bootstrap_look_up, so nothing sleeps)
 *   vayu_bool_<MGGetBoolAnswer key>=0|1 answer one MobileGestalt boolean from the boot args
 *
 * Parsing note: the first occurrence of a key wins, so a later "vayu_prefs27=1" in the same
 * kern.bootargs string cannot turn a run on that asked for it off -- or off that asked for on.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_PREFS27_F33_LOGIC_H
#define VAYU_PREFS27_F33_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VP33_BOOTARGS_MAX	8192
#define VP33_KEY_MAX		128
#define VP33_DETAIL_MAX		640
#define VP33_LINE_MAX		512
#define VP33_SEEN_MAX		128
#define VP33_MG_KEYS_MAX	64
#define VP33_PREFIX		"vayu-prefs27"
#define VP33_RECHECK_MS		600
#define VP33_STACK_MIN		2u
/*
 * A view with more than this many direct subviews is not a "blank white page": a real pane's
 * host view (table + header + separators + a background view) always has more.  Used together
 * with vp33_has_content(), which is the rule that actually decides.
 */
#define VP33_SUBVIEW_MAX	6u
#define VP33_ROWS_MAX		16

#if defined(__GNUC__) || defined(__clang__)
#define VP33_MAYBE_UNUSED	__attribute__((unused))
#else
#define VP33_MAYBE_UNUSED
#endif

/* =========================================================================
 * boot arguments: whitespace-separated key=value, anywhere in char args[8192]
 * ========================================================================= */

static inline bool
vp33_token_is(const char *tok, size_t len, const char *key, size_t *value_at)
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

/*
 * Value of KEY in ARGS into OUT; true when present (OUT truncated safely, and "" when absent).
 * The first occurrence wins: a duplicate key later in kern.bootargs cannot change a decision.
 */
static inline bool
vp33_arg(const char *args, const char *key, char *out, size_t size)
{
	const char *p, *end;
	size_t at = 0;
	size_t vlen;

	if (out != NULL && size > 0) {
		out[0] = 0;
	}
	if (args == NULL || key == NULL || *key == 0) {
		return false;
	}
	for (p = args; *p != 0; p = end) {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
		}
		if (*p == 0) {
			break;
		}
		for (end = p; *end != 0 && *end != ' ' && *end != '\t' && *end != '\n' &&
		    *end != '\r'; end++) {
		}
		if (vp33_token_is(p, (size_t)(end - p), key, &at)) {
			if (out != NULL && size > 0) {
				vlen = (size_t)(end - p) - at;
				if (vlen >= size) {
					vlen = size - 1;
				}
				memcpy(out, p + at, vlen);
				out[vlen] = 0;
			}
			return true;
		}
	}
	return false;
}

/* the shim's own gate: vayu_prefs27=1 (absent, 0, or anything else: off) */
static inline int
vp33_gate(const char *args)
{
	char val[32];

	if (!vp33_arg(args, "vayu_prefs27", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

/*
 * About fix: needs the gate.  vayu_about27_fix=1 on, =0 off, absent (with the gate on) on.
 */
static inline int
vp33_about_fix_on(const char *args)
{
	char val[32];

	if (!vp33_gate(args)) {
		return 0;
	}
	if (!vp33_arg(args, "vayu_about27_fix", val, sizeof(val))) {
		return 1;
	}
	return atoi(val) != 0;
}

/*
 * The f33 native About replacement/fallback: default off, and only with the gate and the
 * about fix on.  vayu_prefs27=1 vayu_about27_native_push=1 is enough (fix defaults on).
 */
static inline int
vp33_native_push_on(const char *args)
{
	char val[32];

	if (!vp33_about_fix_on(args)) {
		return 0;
	}
	if (!vp33_arg(args, "vayu_about27_native_push", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

static inline int
vp33_cell27_on(const char *args)
{
	char val[32];

	if (!vp33_arg(args, "vayu_cell27", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

static inline int
vp33_backoff_on(const char *args)
{
	char val[32];

	if (!vp33_arg(args, "vayu_prefs27_backoff", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

/* independent of the shim gate, exactly like f31/f32's vayu_about27_mg_patch */
static inline int
vp33_mg_patch_on(const char *args)
{
	char val[32];

	if (!vp33_arg(args, "vayu_about27_mg_patch", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

/*
 * vayu_bool_<key>=0|1: one MobileGestalt boolean answer from the boot args.  WHY points into
 * thread-local storage holding "vayu_bool_<key>=<value> (boot argument)".
 */
static inline bool
vp33_bool_override(const char *args, const char *name, int *out, const char **why)
{
	static __thread char why_buf[VP33_KEY_MAX + 64];
	char key[VP33_KEY_MAX];
	char val[32];
	int n;

	if (args == NULL || name == NULL || *name == 0 || out == NULL) {
		return false;
	}
	n = snprintf(key, sizeof(key), "vayu_bool_%s", name);
	if (n < 0 || (size_t)n >= sizeof(key)) {
		return false;
	}
	if (!vp33_arg(args, key, val, sizeof(val))) {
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
 * safe MGGetBoolAnswer allow/override table
 * ========================================================================= */

enum vp33_mg_answer {
	VP33_MG_PASS = 0,	/* not ours: let MobileGestalt answer */
	VP33_MG_FALSE,
	VP33_MG_TRUE
};

struct vp33_mg_rule {
	const char		*key;
	enum vp33_mg_answer	answer;
	int			only_without_cell;	/* rule applies only when !has_cell */
};

/*
 * The only keys this shim is allowed to answer itself.  Everything else is passed through to
 * MobileGestalt (or its copy); a missing/NULL answer is safely treated as false by the caller.
 */
static const struct vp33_mg_rule vp33_mg_rules[] VP33_MAYBE_UNUSED = {
	{ "DeviceSupportsBatteryInformation", VP33_MG_TRUE, 0 },
	{ "cellular-data", VP33_MG_FALSE, 1 },
	{ "CellularData", VP33_MG_FALSE, 1 },
	{ "SecureElement", VP33_MG_FALSE, 1 }
};

static inline bool
vp33_mg_table_answer(const char *name, int has_cell, enum vp33_mg_answer *ans, const char **why)
{
	size_t i;
	size_t count = sizeof(vp33_mg_rules) / sizeof(vp33_mg_rules[0]);

	if (ans != NULL) {
		*ans = VP33_MG_PASS;
	}
	if (why != NULL) {
		*why = NULL;
	}
	if (name == NULL || *name == 0) {
		return false;
	}
	for (i = 0; i < count; i++) {
		const struct vp33_mg_rule *r = &vp33_mg_rules[i];

		if (strcmp(name, r->key) != 0) {
			continue;
		}
		if (r->only_without_cell && has_cell) {
			continue;	/* phone has a line: real MobileGestalt answers */
		}
		if (ans != NULL) {
			*ans = r->answer;
		}
		if (why != NULL) {
			if (r->answer == VP33_MG_TRUE) {
				*why = "the battery's information: yes";
			} else if (r->only_without_cell) {
				*why = strcmp(name, "SecureElement") == 0
				    ? "no line on this phone: no secure element"
				    : "no line on this phone: no cellular data";
			} else {
				*why = "safe answer";
			}
		}
		return true;
	}
	return false;
}

/*
 * Resolve a boolean answer for NAME: boot-argument override first, then the safe table, else
 * false (meaning PASS, call the real MobileGestalt).  ANSWER/WHY are reset on every call.
 */
static inline bool
vp33_mg_resolve(const char *args, const char *name, int has_cell, bool *answer, const char **why)
{
	int over = 0;
	enum vp33_mg_answer table_ans = VP33_MG_PASS;

	if (answer != NULL) {
		*answer = false;
	}
	if (why != NULL) {
		*why = NULL;
	}
	if (name == NULL || *name == 0) {
		return false;
	}
	if (args != NULL && vp33_bool_override(args, name, &over, why)) {
		if (answer != NULL) {
			*answer = over != 0;
		}
		return true;
	}
	if (vp33_mg_table_answer(name, has_cell, &table_ans, why)) {
		if (answer != NULL) {
			*answer = table_ans == VP33_MG_TRUE;
		}
		return true;
	}
	return false;
}

/* =========================================================================
 * UTF-8 title matching: English "About" + Russian "Об этом устройстве"/"Об устройстве"
 * ========================================================================= */

#define VP33_TITLE_MAX		160

/*
 * Trim ASCII whitespace and lowercase ASCII + Cyrillic (U+0410..U+042F, U+0401) into OUT.
 * Returns false if OUT is too small or inputs are invalid.
 */
static inline bool
vp33_normalize_title(const char *in, char *out, size_t size)
{
	const char *p, *end;
	size_t pos = 0;

	if (out == NULL || size == 0) {
		return false;
	}
	out[0] = 0;
	if (in == NULL) {
		return false;
	}
	p = in;
	end = in + strlen(in);
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
		p++;
	}
	while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' ||
	    end[-1] == '\n')) {
		end--;
	}
	while (p < end) {
		unsigned char b0 = (unsigned char)*p;
		uint32_t cp;

		if (b0 < 0x80) {
			if (pos + 1 >= size) {
				out[0] = 0;
				return false;
			}
			if (b0 >= 'A' && b0 <= 'Z') {
				b0 = (unsigned char)(b0 - 'A' + 'a');
			}
			out[pos++] = (char)b0;
			p++;
			continue;
		}
		if ((b0 == 0xD0 || b0 == 0xD1) && p + 1 < end) {
			unsigned char b1 = (unsigned char)p[1];

			if ((b1 & 0xC0) == 0x80) {
				cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(b1 & 0x3F);
				if (cp >= 0x0410 && cp <= 0x042F) {
					cp += 0x20;
				} else if (cp == 0x0401) {
					cp = 0x0451;
				}
				if (pos + 2 >= size) {
					out[0] = 0;
					return false;
				}
				if (cp < 0x800) {
					out[pos++] = (char)(0xC0 | (cp >> 6));
					out[pos++] = (char)(0x80 | (cp & 0x3F));
				} else {
					if (pos + 3 >= size) {
						out[0] = 0;
						return false;
					}
					out[pos++] = (char)(0xE0 | (cp >> 12));
					out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
					out[pos++] = (char)(0x80 | (cp & 0x3F));
				}
				p += 2;
				continue;
			}
		}
		if (pos + 1 >= size) {
			out[0] = 0;
			return false;
		}
		out[pos++] = *p++;
	}
	out[pos] = 0;
	return true;
}

static inline int
vp33_title_is_about(const char *title)
{
	char norm[VP33_TITLE_MAX];

	if (title == NULL || *title == 0) {
		return 0;
	}
	if (!vp33_normalize_title(title, norm, sizeof(norm))) {
		return 0;
	}
	return strcmp(norm, "about") == 0 ||
	    strcmp(norm, "\xD0\xBE\xD0\xB1 \xD1\x8D\xD1\x82\xD0\xBE\xD0\xBC \xD1\x83\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5") == 0 ||
	    strcmp(norm, "\xD0\xBE\xD0\xB1 \xD1\x83\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5") == 0;
}

/* =========================================================================
 * the log: one line per event, deduplicated by event + key
 * ========================================================================= */

struct vp33_seen {
	int	count;
	char	keys[VP33_SEEN_MAX][VP33_KEY_MAX];
};

static inline int
vp33_seen_take(struct vp33_seen *seen, const char *key)
{
	int i;

	if (seen == NULL || key == NULL || *key == 0) {
		return 0;
	}
	for (i = 0; i < seen->count; i++) {
		if (strcmp(seen->keys[i], key) == 0) {
			return 0;
		}
	}
	if (seen->count >= VP33_SEEN_MAX) {
		return 0;
	}
	snprintf(seen->keys[seen->count], VP33_KEY_MAX, "%s", key);
	seen->count++;
	return 1;
}

/* "vayu-prefs27: TAG: EVENT: KEY: DETAIL\n", truncated with newline kept */
static inline int
vp33_line(char *out, size_t size, const char *tag, const char *event, const char *key,
    const char *detail)
{
	int n;

	if (out == NULL || size == 0) {
		return 0;
	}
	n = snprintf(out, size, "%s: %s: %s: %s: %s\n", VP33_PREFIX,
	    tag != NULL ? tag : "?", event != NULL ? event : "?",
	    key != NULL ? key : "?", detail != NULL ? detail : "");
	if (n < 0) {
		out[0] = 0;
		return 0;
	}
	if ((size_t)n >= size) {
		if (size >= 2) {
			out[size - 2] = '\n';
			out[size - 1] = 0;
		} else {
			out[0] = 0;
		}
		return (int)(size - 1);
	}
	return n;
}

/* the first 64 unique MGGetBoolAnswer keys */
struct vp33_keystore {
	int	count;
	char	keys[VP33_MG_KEYS_MAX][VP33_KEY_MAX];
};

static inline int
vp33_keystore_note(struct vp33_keystore *store, const char *name)
{
	int i;

	if (store == NULL || name == NULL || *name == 0) {
		return 0;
	}
	for (i = 0; i < store->count; i++) {
		if (strcmp(store->keys[i], name) == 0) {
			return 0;
		}
	}
	if (store->count >= VP33_MG_KEYS_MAX) {
		return 0;
	}
	snprintf(store->keys[store->count], VP33_KEY_MAX, "%s", name);
	store->count++;
	return 1;
}

static inline int
vp33_keystore_count(const struct vp33_keystore *store)
{
	return store != NULL ? store->count : 0;
}

/* =========================================================================
 * bundle path helpers
 * ========================================================================= */

static inline int
vp33_bundle_basename(const char *path, char *out, size_t size)
{
	const char *p, *start, *end;
	size_t n;

	if (out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	if (path == NULL) {
		return 0;
	}
	p = path;
	if (strncmp(p, "file://", 7) == 0) {
		p += 7;
	}
	for (end = p + strlen(p); end > p && end[-1] == '/'; end--) {
	}
	for (start = end; start > p && start[-1] != '/'; start--) {
	}
	n = (size_t)(end - start);
	if (n >= size) {
		n = size - 1;
	}
	memcpy(out, start, n);
	out[n] = 0;
	return (int)n;
}

static inline int
vp33_bundle_basename_is_about(const char *path)
{
	char base[VP33_KEY_MAX];

	if (vp33_bundle_basename(path, base, sizeof(base)) <= 0) {
		return 0;
	}
	return strcmp(base, "AboutSettings.bundle") == 0 ||
	    strcmp(base, "AboutSettings") == 0 ||
	    strcmp(base, "About.bundle") == 0;
}

static inline int
vp33_bundle_path_is_about(const char *path)
{
	if (path == NULL || *path == 0) {
		return 0;
	}
	if (strstr(path, "AboutSettings") != NULL) {
		return 1;
	}
	return vp33_bundle_basename_is_about(path);
}

static inline int
vp33_bundle_url_interesting(const char *path)
{
	if (path == NULL || *path == 0) {
		return 0;
	}
	return strstr(path, "About") != NULL ||
	    strstr(path, "General") != NULL ||
	    strstr(path, "PreferenceBundles") != NULL ||
	    strstr(path, "PreferencesExtended") != NULL ||
	    strstr(path, "Settings") != NULL ||
	    strstr(path, "PlugIns") != NULL;
}

/* =========================================================================
 * View controller / class matching
 * ========================================================================= */

static inline int
vp33_class_is_psg_about(const char *cls)
{
	return cls != NULL && strstr(cls, "PSGAboutController") != NULL;
}

static inline int
vp33_class_is_about_like(const char *cls)
{
	if (cls == NULL || *cls == 0) {
		return 0;
	}
	if (strstr(cls, "PSGAboutController") != NULL ||
	    strstr(cls, "AboutSettings") != NULL) {
		return 1;
	}
	if (strstr(cls, "About") != NULL && strstr(cls, "Controller") != NULL) {
		return 1;
	}
	return 0;
}

static inline int
vp33_class_is_exhost(const char *cls)
{
	if (cls == NULL || *cls == 0) {
		return 0;
	}
	return strstr(cls, "EXHost") != NULL;
}

static inline int
vp33_class_is_swiftui_hosting(const char *cls)
{
	if (cls == NULL || *cls == 0) {
		return 0;
	}
	if (strstr(cls, "NavigationStackHostingController") != NULL) {
		return 0;
	}
	return strstr(cls, "HostingController") != NULL;
}

static inline int
vp33_class_is_swiftui_nav_hosting(const char *cls)
{
	if (cls == NULL || *cls == 0) {
		return 0;
	}
	return strstr(cls, "NavigationStackHostingController") != NULL ||
	    strstr(cls, "UIKitNavigationController") != NULL;
}

/*
 * Is this pushed VC an About destination?  Matches PSGAboutController, AboutSettings*,
 * *About*Controller, any VC whose title/navigationItem.title is English "About" or Russian
 * "Об этом устройстве"/"Об устройстве" (this covers empty EXHostViewController/SwiftUI hosts).
 */
static inline int
vp33_vc_matches_about(const char *cls, const char *title, const char *navigation_title)
{
	if (vp33_class_is_about_like(cls)) {
		return 1;
	}
	if (vp33_title_is_about(title) || vp33_title_is_about(navigation_title)) {
		return 1;
	}
	return 0;
}

static inline int
vp33_vc_matches_about_bundle(const char *cls, const char *title, const char *navigation_title,
    const char *bundle_path)
{
	if (vp33_vc_matches_about(cls, title, navigation_title)) {
		return 1;
	}
	return vp33_bundle_path_is_about(bundle_path);
}

/* =========================================================================
 * device-info formatting helpers (real values, safe on NULL/zero)
 * ========================================================================= */

static inline int
vp33_snprintf_finish(char *out, size_t size, int n)
{
	if (out == NULL || size == 0) {
		return 0;
	}
	if (n < 0) {
		out[0] = 0;
		return 0;
	}
	if ((size_t)n >= size) {
		out[size - 1] = 0;
		return (int)(size - 1);
	}
	return n;
}

static inline int
vp33_format_plain(const char *text, char *out, size_t size)
{
	int n;

	if (out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	if (text == NULL) {
		return 0;
	}
	n = snprintf(out, size, "%s", text);
	return vp33_snprintf_finish(out, size, n);
}

/* bytes -> decimal GB, rounded to nearest whole GB ("128 GB") */
static inline int
vp33_format_gb(uint64_t bytes, char *out, size_t size)
{
	uint64_t whole, rem;
	int n;

	if (out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	whole = bytes / 1000000000ULL;
	rem = bytes % 1000000000ULL;
	if (rem >= 500000000ULL) {
		whole++;
	}
	n = snprintf(out, size, "%llu GB", (unsigned long long)whole);
	return vp33_snprintf_finish(out, size, n);
}

/*
 * bytes -> binary GB, rounded to the nearest whole GiB ("8 GB").  Memory is reported this way;
 * storage is reported with vp33_format_gb(), the way Apple markets it (decimal GB).
 */
static inline int
vp33_format_gib(uint64_t bytes, char *out, size_t size)
{
	uint64_t whole, rem;
	int n;

	if (out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	whole = bytes / 1073741824ULL;
	rem = bytes % 1073741824ULL;
	if (rem >= 536870912ULL) {
		whole++;
	}
	n = snprintf(out, size, "%llu GB", (unsigned long long)whole);
	return vp33_snprintf_finish(out, size, n);
}

static inline int
vp33_format_capacity(uint64_t bytes, char *out, size_t size)
{
	return vp33_format_gb(bytes, out, size);
}

static inline int
vp33_format_available(uint64_t bytes, char *out, size_t size)
{
	return vp33_format_gb(bytes, out, size);
}

/* 6 bytes -> lower-case "aa:bb:cc:dd:ee:ff" (safe truncation when size < 18) */
static inline int
vp33_format_mac(const uint8_t mac[6], char *out, size_t size)
{
	static const char hex[] = "0123456789abcdef";
	char full[18];
	size_t i, n;

	if (out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	if (mac == NULL) {
		return 0;
	}
	for (i = 0; i < 6; i++) {
		full[i * 3] = hex[(mac[i] >> 4) & 0x0F];
		full[i * 3 + 1] = hex[mac[i] & 0x0F];
		full[i * 3 + 2] = (i == 5) ? 0 : ':';
	}
	full[17] = 0;
	n = 17;
	if (n >= size) {
		n = size - 1;
	}
	memcpy(out, full, n);
	out[n] = 0;
	return (int)n;
}

static inline int
vp33_mac_is_usable(const uint8_t mac[6])
{
	int i;
	int nonzero = 0;
	int all_ff = 1;

	if (mac == NULL) {
		return 0;
	}
	for (i = 0; i < 6; i++) {
		if (mac[i] != 0) {
			nonzero = 1;
		}
		if (mac[i] != 0xFF) {
			all_ff = 0;
		}
	}
	return nonzero && !all_ff;
}

static inline int
vp33_format_software_version(const char *product, const char *build, char *out, size_t size)
{
	int n;
	int have_product = product != NULL && *product != 0;
	int have_build = build != NULL && *build != 0;

	if (out == NULL || size == 0) {
		return 0;
	}
	out[0] = 0;
	if (!have_product && !have_build) {
		return vp33_format_plain("Unavailable", out, size);
	}
	if (have_product && have_build) {
		n = snprintf(out, size, "%s (%s)", product, build);
	} else if (have_product) {
		n = snprintf(out, size, "%s", product);
	} else {
		n = snprintf(out, size, "%s", build);
	}
	return vp33_snprintf_finish(out, size, n);
}

/* =========================================================================
 * re-entrancy guard + regression policy for the f32 NSBundle deadlock
 * ========================================================================= */

/*
 * One _Thread_local int per hook: returns 1 only to the outermost call; nested calls get 0
 * and must forward straight to the original IMP without logging/installing/NSBundle calls.
 */
static inline int
vp33_reentry_enter(int *guard)
{
	if (guard == NULL) {
		return 0;
	}
	if (*guard > 0) {
		if (*guard < 0x7fffffff) {
			(*guard)++;
		}
		return 0;
	}
	*guard = 1;
	return 1;
}

static inline void
vp33_reentry_leave(int *guard)
{
	if (guard != NULL && *guard > 0) {
		(*guard)--;
	}
}

static inline int
vp33_reentry_depth(const int *guard)
{
	return guard != NULL && *guard > 0 ? *guard : 0;
}

/*
 * Exact regression policy for f32's deadlock:
 *  - nested hook execution (guard already set) must NOT run the hook body; and
 *  - any hook body that calls NSBundle getters (bundlePath/isLoaded/...) on a bundle whose
 *    lock may be held is forbidden: forward only, defer logging to the main queue or never.
 * Allowed only when outer (guard == 0) and no NSBundle API is touched.
 */
static inline int
vp33_hook_body_allowed(int *in_hook, int calls_replaced_object_api)
{
	if (in_hook == NULL || *in_hook != 0 || calls_replaced_object_api) {
		return 0;
	}
	*in_hook = 1;
	return 1;
}

static inline void
vp33_hook_body_done(int *in_hook)
{
	if (in_hook != NULL && *in_hook > 0) {
		*in_hook = 0;
	}
}

/* =========================================================================
 * console rate limiter
 * ========================================================================= */

struct vp33_rate_limit {
	int64_t		window_start_ms;
	unsigned	count;
};

static inline void
vp33_rate_limit_init(struct vp33_rate_limit *rl)
{
	if (rl != NULL) {
		rl->window_start_ms = 0;
		rl->count = 0;
	}
}

/*
 * Allow at most MAX_COUNT events per WINDOW_MS.  now_ms is a monotonic millisecond stamp;
 * clock going backwards resets the window.  NULL/zero limits deny safely.
 */
static inline int
vp33_rate_limit_allow(struct vp33_rate_limit *rl, int64_t now_ms, unsigned max_count,
    int64_t window_ms)
{
	if (rl == NULL || max_count == 0 || window_ms <= 0) {
		return 0;
	}
	if (rl->count == 0 || now_ms < rl->window_start_ms ||
	    now_ms - rl->window_start_ms >= window_ms) {
		rl->window_start_ms = now_ms;
		rl->count = 1;
		return 1;
	}
	if (rl->count >= max_count) {
		return 0;
	}
	rl->count++;
	return 1;
}

/* =========================================================================
 * About push observation state machine (replaces f32's vp32_push_*)
 * ========================================================================= */

enum vp33_view_kind {
	VP33_VIEW_OTHER = 0,
	VP33_VIEW_LIST,
	VP33_VIEW_TEXT
};

static inline enum vp33_view_kind
vp33_view_kind_for_class(const char *cls)
{
	if (cls == NULL || *cls == 0) {
		return VP33_VIEW_OTHER;
	}
	if (strstr(cls, "Table") != NULL || strstr(cls, "Collection") != NULL ||
	    strstr(cls, "Scroll") != NULL || strstr(cls, "WebView") != NULL) {
		return VP33_VIEW_LIST;
	}
	if (strstr(cls, "Label") != NULL || strstr(cls, "Text") != NULL ||
	    strstr(cls, "Title") != NULL) {
		return VP33_VIEW_TEXT;
	}
	return VP33_VIEW_OTHER;
}

struct vp33_observation {
	int		native_push_on;
	int		is_hosting;	/* SwiftUI HostingController */
	int		is_nav_hosting;	/* SwiftUI NavigationStack host / UIKitNavigationController */
	int		is_about_class;	/* PSGAboutController / AboutSettings* / *About*Controller */
	int		is_exhost;	/* EXHostViewController and friends */
	int		title_is_about;	/* title or navigationItem.title matches About/русский */
	int		general_loaded;
	int		about_loaded;	/* AboutSettings loaded / PSGAboutController exists */
	unsigned	depth_after;
	unsigned	subviews;
	unsigned	list_like;
	unsigned	labels;
	unsigned	table_rows;	/* populated UITableView rows (0 = blank table) */
};

enum vp33_push_action {
	VP33_ACT_LEAVE = 0,	/* not ours / already populated */
	VP33_ACT_NATIVE_FIRST,	/* About candidate, PSGAboutController not loaded yet */
	VP33_ACT_WATCH,		/* About candidate: recheck after 600 ms */
	VP33_ACT_POPULATE	/* recheck still empty: build the native inset table */
};

static inline const char *
vp33_push_action_name(enum vp33_push_action action)
{
	switch (action) {
	case VP33_ACT_LEAVE:		return "leave";
	case VP33_ACT_NATIVE_FIRST:	return "native-first";
	case VP33_ACT_WATCH:		return "watch";
	case VP33_ACT_POPULATE:		return "populate";
	default:			return "?";
	}
}

static inline int
vp33_push_candidate(const struct vp33_observation *o)
{
	if (o == NULL || !o->native_push_on) {
		return 0;
	}
	if (o->depth_after < VP33_STACK_MIN) {
		return 0;
	}
	if (o->is_about_class) {
		return 1;
	}
	if (o->title_is_about) {
		return 1;
	}
	if ((o->is_hosting || o->is_exhost) && o->title_is_about) {
		return 1;
	}
	return 0;
}

/* populated rows or text means the real pane drew itself: never touch it */
static inline int
vp33_has_content(const struct vp33_observation *o)
{
	if (o == NULL) {
		return 0;
	}
	return o->table_rows > 0 || o->labels > 0;
}

static inline int
vp33_view_is_blank(const struct vp33_observation *o)
{
	if (o == NULL) {
		return 0;
	}
	if (vp33_has_content(o)) {
		return 0;
	}
	return o->subviews <= VP33_SUBVIEW_MAX;
}

/*
 * At the push: WATCH, never act.
 *
 * f32 replaced the stack from inside -pushViewController:animated: (and, before it, called
 * -view on the pushed controller from there, forcing loadView/viewDidLoad in the middle of a
 * navigation transaction).  f33 does nothing but log and arm the 600 ms recheck, so a push is
 * never re-entered, and everything that touches UIKit happens later, on the main queue, with
 * no framework call on the stack.
 */
static inline enum vp33_push_action
vp33_push_decide(const struct vp33_observation *o)
{
	if (!vp33_push_candidate(o) || !vp33_view_is_blank(o)) {
		return VP33_ACT_LEAVE;
	}
	return VP33_ACT_WATCH;
}

/*
 * At 600 ms on the main queue.  Still an About candidate and still blank:
 *  - PSGAboutController is not in the process yet -> native first (load AboutSettings.bundle);
 *  - it is (and the pane is still empty)          -> fill it with the real-facts table;
 * otherwise leave the pane exactly as Apple drew it.
 */
static inline enum vp33_push_action
vp33_recheck_decide(const struct vp33_observation *o)
{
	if (!vp33_push_candidate(o) || !vp33_view_is_blank(o)) {
		return VP33_ACT_LEAVE;
	}
	if (!o->about_loaded) {
		return VP33_ACT_NATIVE_FIRST;
	}
	return VP33_ACT_POPULATE;
}

/*
 * The last gate before anything is drawn: rows must be real (row_count > 0), the view must not
 * have been filled by us already, and the pane must not have drawn rows of its own.
 */
static inline int
vp33_table_population_ok(int row_count, int already_filled, unsigned long pane_rows)
{
	if (row_count <= 0 || row_count > VP33_ROWS_MAX) {
		return 0;
	}
	if (already_filled) {
		return 0;
	}
	return pane_rows == 0;
}

#endif /* VAYU_PREFS27_F33_LOGIC_H */
