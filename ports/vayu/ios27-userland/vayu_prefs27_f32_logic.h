/*
 * vayu_prefs27_f32_logic.h -- every decision libhakios-prefs27 (f32) makes, as pure C11.
 *
 * The dylib (vayu_libprefs27.f32.m) is nothing but plumbing around this header: it reads
 * kern.bootargs, swizzles methods and walks view trees, and each of those turns into a value
 * passed to a function here. That is on purpose -- an iOS 27 Settings shim can only be tested on
 * a phone, one boot at a time, so the parts that can be wrong (what a boot argument means, which
 * bundle path is interesting, whether a pushed view controller is a blank About page, how many
 * MobileGestalt keys have been seen) are decided here, where test_f32_prefs_bt.c exercises every
 * branch on the host in milliseconds.
 *
 * f32 keeps the f31/f30 API this file's predecessor had (vp27_*, unchanged names and meanings, so
 * the live-proven f31b behaviour cannot drift) and adds:
 *
 *   vp27_answer_for()       takes has_cell explicitly (f31b kept that state in a static in the
 *                           .m; here the caller passes vayu_cell27 so the two answers -- no
 *                           cellular data, no secure element -- are testable).
 *   vp32_native_push_on()   the new default-off gate.
 *   vp32_bundle_*()         what +bundleWithURL: is worth logging, and the short name to log it
 *                           under.
 *   vp32_keystore_*()       the first 64 unique MGGetBoolAnswer keys (f31b stopped at 32, which
 *                           is exactly where the keys asked after General -> About were cut off).
 *   vp32_push_*()           the UINavigationController observation and the blank-About state
 *                           machine: watch a push, then replace it 0.8 s later only if the top
 *                           view has no table/scroll/text and PSGAboutController never appeared.
 *
 * Boot arguments, all default-off:
 *
 *   vayu_prefs27=1                    the shim itself (nothing below happens without it)
 *   vayu_about27_fix=1                the About panes' exceptions and the f32 diagnostics; when
 *                                     vayu_prefs27=1 and this argument is absent it stays on,
 *                                     which is the f31b behaviour vayu ran
 *   vayu_about27_mg_patch=1           the MGGetBoolAnswer prologue patch (independent of the
 *                                     gate: it answers a different question)
 *   vayu_about27_native_push=1        replace a blank About host with PSGAboutController; needs
 *                                     the about fix on as well
 *   vayu_cell27=1                     pretend the phone has a line
 *   vayu_prefs27_backoff=1            sleep in the bootstrap_look_up hook on a repeated miss
 *   vayu_bool_<MGGetBoolAnswer key>=0|1   answer one key from the arguments
 *
 * Nothing here allocates, takes a lock, formats into anything larger than the caller's buffer, or
 * touches a symbol the host does not have: it is all arithmetic over strings, so the same text
 * compiles into the dylib and into the test.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_PREFS27_F32_LOGIC_H
#define VAYU_PREFS27_F32_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the boot arguments live in a char args[8192] (the dylib's, and the kernel's on this device) */
#define VP27_BOOTARGS_MAX	8192
#define VP27_KEY_MAX		128
#define VP27_DETAIL_MAX		640
#define VP27_LINE_MAX		512
#define VP27_SEEN_MAX		128
#define VP27_PREFIX		"vayu-prefs27"

/*
 * The first MG_KEYS_MAX unique MGGetBoolAnswer keys are logged. f31b had 32 and the run filled
 * them before General -> About was even tapped, so every key the About page asked went unseen.
 * 64 is one screen further; the array is 8 KiB of __DATA, which nothing minds.
 */
#define VP27_MG_KEYS_MAX	64

/* =========================================================================
 * boot arguments: whitespace-separated key=value, anywhere in char args[8192]
 * ========================================================================= */

/* whether TOK (LEN bytes) is "KEY=..." and where its value starts */
static inline bool
vp27_token_is(const char *tok, size_t len, const char *key, size_t *value_at)
{
	size_t klen;

	if (tok == NULL || key == NULL || value_at == NULL) {
		return false;
	}
	klen = strlen(key);
	if (klen == 0 || len < klen + 1) {
		return false;
	}
	if (memcmp(tok, key, klen) != 0) {
		return false;
	}
	if (tok[klen] != '=') {
		return false;
	}
	*value_at = klen + 1;
	return true;
}

/*
 * The value of KEY in ARGS, copied into OUT. True when the argument is there (OUT is then the
 * value, possibly empty); false when it is not (OUT is then the empty string). A token only
 * matches whole: vayu_cell270=1 is not vayu_cell27.
 */
static inline bool
vp27_arg(const char *args, const char *key, char *out, size_t size)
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
		if (vp27_token_is(p, (size_t)(end - p), key, &at)) {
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
vp27_gate(const char *args)
{
	char val[32];

	if (!vp27_arg(args, "vayu_prefs27", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

/*
 * The About fix. It needs the gate, and then: vayu_about27_fix=1 on, =0 off, and -- absent -- on,
 * which is what f31b did with the gate set and what the live run logged as about=1.
 */
static inline int
vp27_about_fix_on(const char *args)
{
	char val[32];

	if (!vp27_gate(args)) {
		return 0;
	}
	if (!vp27_arg(args, "vayu_about27_fix", val, sizeof(val))) {
		return 1;
	}
	return atoi(val) != 0;
}

/*
 * The f32 push fix: vayu_about27_native_push=1, default off, and only with the about fix on --
 * replacing a view controller is the one thing in this shim that changes what the user sees, so
 * it takes its own argument on top of the fix's.
 */
static inline int
vp32_native_push_on(const char *args)
{
	char val[32];

	if (!vp27_about_fix_on(args)) {
		return 0;
	}
	if (!vp27_arg(args, "vayu_about27_native_push", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

/* vayu_prefs27_backoff=1: the lookup hook may sleep (f30) */
static inline int
vp27_backoff_on(const char *args)
{
	char val[32];

	if (!vp27_arg(args, "vayu_prefs27_backoff", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

/* vayu_cell27=1: this phone pretends to have a line (so the two "no line" answers are off) */
static inline int
vp27_cell27_on(const char *args)
{
	char val[32];

	if (!vp27_arg(args, "vayu_cell27", val, sizeof(val))) {
		return 0;
	}
	return atoi(val) != 0;
}

/*
 * vayu_bool_<key>=0|1: the answer to one MGGetBoolAnswer key, from the arguments, so that a run
 * can put any key's answer in the boot arguments and watch what About does with it. WHY points
 * into thread-local storage that holds "vayu_bool_<key>=<value> (boot argument)".
 */
static inline bool
vp27_bool_override(const char *args, const char *name, int *out, const char **why)
{
	static __thread char why_buf[VP27_KEY_MAX + 64];
	char key[VP27_KEY_MAX];
	char val[32];
	int n;

	if (args == NULL || name == NULL || *name == 0 || out == NULL) {
		return false;
	}
	n = snprintf(key, sizeof(key), "vayu_bool_%s", name);
	if (n < 0 || (size_t)n >= sizeof(key)) {
		return false;
	}
	if (!vp27_arg(args, key, val, sizeof(val))) {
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
 * MobileGestalt answers this shim gives by name
 * ========================================================================= */

enum vp27_answer {
	VP27_ANSWER_NONE = 0,	/* (not one of ours: MobileGestalt answers it) */
	VP27_ANSWER_FALSE,
	VP27_ANSWER_TRUE
};

/*
 * The answers About needs. A battery's information: yes. On a phone with no line (HAS_CELL 0, the
 * default, vayu_cell27=1 turns it off) the two keys that would draw a cellular pane: no. Anything
 * else is NONE and the real lookup answers it.
 */
static inline enum vp27_answer
vp27_answer_for(const char *name, int has_cell, const char **why)
{
	if (why != NULL) {
		*why = NULL;
	}
	if (name == NULL || *name == 0) {
		return VP27_ANSWER_NONE;
	}
	if (strcmp(name, "DeviceSupportsBatteryInformation") == 0) {
		if (why != NULL) {
			*why = "the battery's information: yes";
		}
		return VP27_ANSWER_TRUE;
	}
	if (!has_cell) {
		if (strcmp(name, "cellular-data") == 0 || strcmp(name, "CellularData") == 0) {
			if (why != NULL) {
				*why = "no line on this phone: no cellular data";
			}
			return VP27_ANSWER_FALSE;
		}
		if (strcmp(name, "SecureElement") == 0) {
			if (why != NULL) {
				*why = "no line on this phone: no secure element";
			}
			return VP27_ANSWER_FALSE;
		}
	}
	return VP27_ANSWER_NONE;
}

/* =========================================================================
 * the log: one line per event, deduplicated by event + key
 * ========================================================================= */

struct vp27_seen {
	int	count;
	char	keys[VP27_SEEN_MAX][VP27_KEY_MAX];
};

/*
 * 1 when KEY is new (and now stored), 0 when it was already there or the table is full. The dylib
 * logs only on 1, so a caller that asks the same question every frame says it once.
 */
static inline int
vp27_seen_take(struct vp27_seen *seen, const char *key)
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
	if (seen->count >= VP27_SEEN_MAX) {
		return 0;
	}
	snprintf(seen->keys[seen->count], VP27_KEY_MAX, "%s", key);
	seen->count++;
	return 1;
}

/*
 * "vayu-prefs27: TAG: EVENT: KEY: DETAIL\n", as the f31b log reads, truncated to OUT rather than
 * past it. The return is what was written (without the NUL), which is what write(2) wants.
 */
static inline int
vp27_line(char *out, size_t size, const char *tag, const char *event, const char *key,
    const char *detail)
{
	int n;

	if (out == NULL || size == 0) {
		return 0;
	}
	n = snprintf(out, size, "%s: %s: %s: %s: %s\n", VP27_PREFIX,
	    tag != NULL ? tag : "?", event != NULL ? event : "?",
	    key != NULL ? key : "?", detail != NULL ? detail : "");
	if (n < 0) {
		out[0] = 0;
		return 0;
	}
	if ((size_t)n >= size) {
		/*
		 * The newline is what makes a log readable: when the line does not fit, the tail goes
		 * and the newline stays, so a truncated line is still one line.
		 */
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

/* =========================================================================
 * f32: the first 64 unique MGGetBoolAnswer keys
 * ========================================================================= */

struct vp32_keystore {
	int	count;
	char	keys[VP27_MG_KEYS_MAX][VP27_KEY_MAX];
};

/*
 * 1 when NAME is new and now stored (log it, "(count of 64)"), 0 when it was already asked or the
 * 64 are full. The dylib calls this under its state lock; nothing here locks.
 */
static inline int
vp32_keystore_note(struct vp32_keystore *store, const char *name)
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
	if (store->count >= VP27_MG_KEYS_MAX) {
		return 0;
	}
	snprintf(store->keys[store->count], VP27_KEY_MAX, "%s", name);
	store->count++;
	return 1;
}

static inline int
vp32_keystore_count(const struct vp32_keystore *store)
{
	return store != NULL ? store->count : 0;
}

/* =========================================================================
 * f32: +bundleWithURL: -- what Swift's Bundle(url:) actually calls
 * ========================================================================= */

/*
 * Whether URL or PATH is worth a log line: the four names the f31b run cared about, plus the
 * plugin locations GeneralSettingsUI resolves About through. Uninteresting paths cost one strstr
 * each and say nothing, which is the point -- Settings asks for hundreds.
 */
static inline int
vp32_bundle_url_interesting(const char *path)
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

/*
 * The last path component of a file URL or path ("file:///System/Library/PreferenceBundles/
 * AboutSettings.bundle/" -> "AboutSettings.bundle"), which is the short name a log line wants.
 * Returns the length written; OUT is empty when there is nothing to take.
 */
static inline int
vp32_bundle_basename(const char *path, char *out, size_t size)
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

/* =========================================================================
 * f32: is this push the blank General -> About destination?
 * ========================================================================= */

#define VP32_STACK_MIN		2u	/* General -> About: the General pane is still behind it */
#define VP32_SUBVIEW_MAX	2u	/* a blank SwiftUI host holds at most this many subviews */
#define VP32_RECHECK_MS		800	/* the deferred check, per the f32 design */

enum vp32_view_kind {
	VP32_VIEW_OTHER = 0,
	VP32_VIEW_LIST,		/* a table, a collection, a scroll view, a web view: content */
	VP32_VIEW_TEXT		/* a label, a text view, a text field: content too */
};

/*
 * What a view's class says about it. A blank SwiftUI destination is a hosting view and nothing
 * else, so anything that can scroll or that draws text means the page drew itself and must be
 * left alone. (UITableViewCell counts as LIST on purpose: a cell is content.)
 */
static inline enum vp32_view_kind
vp32_view_kind_for_class(const char *cls)
{
	if (cls == NULL || *cls == 0) {
		return VP32_VIEW_OTHER;
	}
	if (strstr(cls, "Table") != NULL || strstr(cls, "Collection") != NULL ||
	    strstr(cls, "Scroll") != NULL || strstr(cls, "WebView") != NULL) {
		return VP32_VIEW_LIST;
	}
	if (strstr(cls, "Label") != NULL || strstr(cls, "Text") != NULL ||
	    strstr(cls, "Title") != NULL) {
		return VP32_VIEW_TEXT;
	}
	return VP32_VIEW_OTHER;
}

/* a SwiftUI view's own view controller ("_TtGC7SwiftUI19UIHostingControllerG...") */
static inline int
vp32_class_is_swiftui_hosting(const char *cls)
{
	if (cls == NULL || *cls == 0) {
		return 0;
	}
	if (strstr(cls, "NavigationStackHostingController") != NULL) {
		return 0;	/* (the stack's own host, not a pane: see the live f31b log) */
	}
	return strstr(cls, "HostingController") != NULL;
}

/* the SwiftUI navigation stack's controller ("_TtGC7SwiftUI32NavigationStackHostingController...") */
static inline int
vp32_class_is_swiftui_nav_hosting(const char *cls)
{
	if (cls == NULL || *cls == 0) {
		return 0;
	}
	return strstr(cls, "NavigationStackHostingController") != NULL ||
	    strstr(cls, "UIKitNavigationController") != NULL;
}

/* case-insensitive, whitespace-trimmed "About" (and only that: "About This Device" is not it) */
static inline int
vp32_title_is_about(const char *title)
{
	const char *p, *end;
	static const char want[] = "about";
	size_t i;

	if (title == NULL) {
		return 0;
	}
	p = title;
	for (end = p + strlen(p); end > p && (end[-1] == ' ' || end[-1] == '\t'); end--) {
	}
	while (p < end && (*p == ' ' || *p == '\t')) {
		p++;
	}
	if ((size_t)(end - p) != sizeof(want) - 1) {
		return 0;
	}
	for (i = 0; i < sizeof(want) - 1; i++) {
		char c = p[i];

		if (c >= 'A' && c <= 'Z') {
			c = (char)(c - 'A' + 'a');
		}
		if (c != want[i]) {
			return 0;
		}
	}
	return 1;
}

enum vp32_push_action {
	VP32_PUSH_LEAVE = 0,	/* not ours: the push is what Settings meant to do */
	VP32_PUSH_WATCH,	/* could be the blank About: look again in 0.8 s */
	VP32_PUSH_REPLACE	/* blank About, conclusively: put PSGAboutController there */
};

/*
 * What the dylib measured before the push went through. Every field is a fact the .m can collect
 * without deciding anything, which is why this struct is the whole interface between the two.
 */
struct vp32_push_observation {
	int		native_push_on;	/* vayu_about27_native_push=1 and the about fix on */
	int		is_hosting;	/* the pushed controller is a SwiftUI hosting controller */
	int		is_nav_hosting;	/* ... the stack's own NavigationStack host */
	int		title_is_about;	/* its title or navigationItem.title says "About" */
	int		general_loaded;	/* GeneralSettingsUI.framework has loaded */
	int		about_loaded;	/* AboutSettings.bundle loaded / PSGAboutController exists */
	unsigned	depth_after;	/* the stack depth once this push is done */
	unsigned	subviews;	/* pushed.view.subviews.count */
	unsigned	list_like;	/* table/collection/scroll/web descendants (VP32_VIEW_LIST) */
	unsigned	labels;		/* label/text descendants (VP32_VIEW_TEXT) */
};

/* the shape both decisions share: is this push even a candidate? */
static inline int
vp32_push_candidate(const struct vp32_push_observation *o)
{
	if (o == NULL || !o->native_push_on) {
		return 0;
	}
	if (o->about_loaded) {
		return 0;	/* the real pane is there: PSGAboutController will draw itself */
	}
	if (!o->general_loaded) {
		return 0;	/* not the General -> About path at all */
	}
	if (o->depth_after < VP32_STACK_MIN) {
		return 0;
	}
	return o->title_is_about || o->is_hosting;
}

/*
 * At the push. REPLACE when the pushed controller already says it is About and its view holds
 * nothing; WATCH when it could be (a SwiftUI host that has not laid itself out yet, or an About
 * title over a table that may still be the real pane); LEAVE otherwise, which is every other push
 * in Settings.
 */
static inline enum vp32_push_action
vp32_push_decide(const struct vp32_push_observation *o)
{
	if (!vp32_push_candidate(o)) {
		return VP32_PUSH_LEAVE;
	}
	if (o->title_is_about && o->list_like == 0 && o->labels == 0 &&
	    o->subviews <= VP32_SUBVIEW_MAX) {
		return VP32_PUSH_REPLACE;
	}
	return VP32_PUSH_WATCH;
}

/*
 * At 0.8 s (or whenever the top view has laid out). REPLACE only when it is still a candidate and
 * the view still has nothing in it: a table, a scroll view, a label -- one of those and the pane
 * drew itself, so it is left alone. An AboutSettings.bundle that loaded in the meantime ends it
 * too, because then PSGAboutController exists and this shim has nothing to add.
 */
static inline enum vp32_push_action
vp32_recheck_decide(const struct vp32_push_observation *o)
{
	if (!vp32_push_candidate(o)) {
		return VP32_PUSH_LEAVE;
	}
	if (o->list_like > 0 || o->labels > 0) {
		return VP32_PUSH_LEAVE;
	}
	if (o->subviews > VP32_SUBVIEW_MAX) {
		return VP32_PUSH_LEAVE;
	}
	return VP32_PUSH_REPLACE;
}

static inline const char *
vp32_push_action_name(enum vp32_push_action action)
{
	switch (action) {
	case VP32_PUSH_LEAVE:
		return "leave";
	case VP32_PUSH_WATCH:
		return "watch";
	case VP32_PUSH_REPLACE:
		return "replace";
	default:
		return "?";
	}
}

#endif /* VAYU_PREFS27_F32_LOGIC_H */
