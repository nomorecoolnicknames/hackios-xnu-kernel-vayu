/*
 * test_f32_prefs_bt.c -- the host half of build f32, part A.
 *
 * vayu_prefs27_f32_logic.h is where every decision libhakios-prefs27 (f32) makes lives, and this
 * is where they are decided wrong or right without a phone:
 *
 *   $ gcc -Wall -Wextra -Werror -O2 -o /tmp/test_f32_prefs_bt out/test_f32_prefs_bt.c
 *   $ /tmp/test_f32_prefs_bt
 *
 * Each CHECK is one branch of one function. Nothing here links Foundation, UIKit, MobileGestalt
 * or launchd: the header is arithmetic over strings, which is the point of extracting it. The
 * iPhone-only half -- the prologue write, the swizzles, the plist launchd reads -- is in
 * vayu_libprefs27.f32.m and ios27_bluetoothd_f32.py (whose own --check verifies the bluetoothd
 * plist this build ships; see SUMMARY.md for why the launchd half is Python and not C).
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_prefs27_f32_logic.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond)                                                              \
	do {                                                                     \
		checks++;                                                        \
		if (!(cond)) {                                                   \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
			failures++;                                              \
		}                                                                \
	} while (0)

#define CHECK_STR(got, want)                                                     \
	do {                                                                     \
		checks++;                                                        \
		if (strcmp((got), (want)) != 0) {                                \
			printf("FAIL %s:%d: got \"%s\", want \"%s\"\n", __FILE__, \
			    __LINE__, (got), (want));                            \
			failures++;                                              \
		}                                                                \
	} while (0)

/* the boot arguments, in the buffer size every version of this shim has used */
static char args[VP27_BOOTARGS_MAX];

static void
set_args(const char *text)
{
	CHECK(strlen(text) < sizeof(args));
	snprintf(args, sizeof(args), "%s", text);
}

/* =========================================================================
 * the boot arguments
 * ========================================================================= */

static void
test_arg(void)
{
	char val[64];

	set_args("debug=0x144 vayu_prefs27=1 vayu_cell27=0 vayu_about27_native_push=1");

	CHECK(vp27_arg(args, "vayu_prefs27", val, sizeof(val)));
	CHECK_STR(val, "1");
	CHECK(vp27_arg(args, "debug", val, sizeof(val)));
	CHECK_STR(val, "0x144");
	CHECK(vp27_arg(args, "vayu_about27_native_push", val, sizeof(val)));
	CHECK_STR(val, "1");

	/* absent: false, and the caller's buffer emptied rather than left stale */
	snprintf(val, sizeof(val), "stale");
	CHECK(!vp27_arg(args, "vayu_about27_fix", val, sizeof(val)));
	CHECK_STR(val, "");

	/* whole tokens only: a longer name is a different argument */
	CHECK(!vp27_arg(args, "vayu_cell270", val, sizeof(val)));
	set_args("vayu_cell270=1");
	CHECK(!vp27_arg(args, "vayu_cell27", val, sizeof(val)));
	set_args("vayu_cell27=1");
	CHECK(vp27_arg(args, "vayu_cell27", val, sizeof(val)));
	/* ... and a longer argument does not satisfy the short one either */
	set_args("xvayu_cell27=1");
	CHECK(!vp27_arg(args, "vayu_cell27", val, sizeof(val)));

	/* tabs, newlines and repeated spaces separate as well as one space */
	set_args("a=1\tvayu_cell27=1\nb=2  c=3");
	CHECK(vp27_arg(args, "vayu_cell27", val, sizeof(val)));
	CHECK_STR(val, "1");
	CHECK(vp27_arg(args, "b", val, sizeof(val)));
	CHECK_STR(val, "2");

	/* an empty value is a value */
	set_args("vayu_prefs27=");
	CHECK(vp27_arg(args, "vayu_prefs27", val, sizeof(val)));
	CHECK_STR(val, "");
	CHECK(vp27_gate(args) == 0);

	/* truncation is bounded, never past the caller's buffer */
	set_args("k=0123456789");
	CHECK(vp27_arg(args, "k", val, 4));
	CHECK_STR(val, "012");

	/* nothing at all */
	CHECK(!vp27_arg(NULL, "vayu_prefs27", val, sizeof(val)));
	CHECK(!vp27_arg(args, NULL, val, sizeof(val)));
	CHECK(!vp27_arg(args, "", val, sizeof(val)));
	CHECK(!vp27_arg("", "vayu_prefs27", val, sizeof(val)));
}

static void
test_gates(void)
{
	/* the shim: off unless asked for, in so many words */
	set_args("");
	CHECK(vp27_gate(args) == 0);
	set_args("vayu_prefs27=0");
	CHECK(vp27_gate(args) == 0);
	set_args("vayu_prefs27=yes");
	CHECK(vp27_gate(args) == 0);
	set_args("vayu_prefs27=1");
	CHECK(vp27_gate(args) == 1);
	set_args("debug=0x144 vayu_prefs27=1");
	CHECK(vp27_gate(args) == 1);

	/* the about fix: the gate, then its own argument, absent meaning on (f31b) */
	set_args("");
	CHECK(vp27_about_fix_on(args) == 0);
	set_args("vayu_about27_fix=1");
	CHECK(vp27_about_fix_on(args) == 0);		/* no gate, no fix */
	set_args("vayu_prefs27=1");
	CHECK(vp27_about_fix_on(args) == 1);		/* f31b: on with the gate */
	set_args("vayu_prefs27=1 vayu_about27_fix=1");
	CHECK(vp27_about_fix_on(args) == 1);
	set_args("vayu_prefs27=1 vayu_about27_fix=0");
	CHECK(vp27_about_fix_on(args) == 0);
	set_args("vayu_prefs27=0 vayu_about27_fix=1");
	CHECK(vp27_about_fix_on(args) == 0);

	/* the push fix: its own argument on top of the about fix's */
	set_args("");
	CHECK(vp32_native_push_on(args) == 0);
	set_args("vayu_about27_native_push=1");
	CHECK(vp32_native_push_on(args) == 0);		/* no gate */
	set_args("vayu_prefs27=1");
	CHECK(vp32_native_push_on(args) == 0);		/* gate but no push argument */
	set_args("vayu_prefs27=1 vayu_about27_native_push=1");
	CHECK(vp32_native_push_on(args) == 1);		/* about fix defaults on with the gate */
	set_args("vayu_prefs27=1 vayu_about27_fix=1 vayu_about27_native_push=1");
	CHECK(vp32_native_push_on(args) == 1);
	set_args("vayu_prefs27=1 vayu_about27_fix=1 vayu_about27_native_push=0");
	CHECK(vp32_native_push_on(args) == 0);
	set_args("vayu_prefs27=1 vayu_about27_fix=0 vayu_about27_native_push=1");
	CHECK(vp32_native_push_on(args) == 0);		/* no about fix, no push fix */

	/* the two plain switches */
	set_args("vayu_prefs27_backoff=1 vayu_cell27=1");
	CHECK(vp27_backoff_on(args) == 1);
	CHECK(vp27_cell27_on(args) == 1);
	set_args("vayu_prefs27=1");
	CHECK(vp27_backoff_on(args) == 0);
	CHECK(vp27_cell27_on(args) == 0);
}

static void
test_bool_override(void)
{
	const char *why = NULL;
	int out = -1;

	set_args("vayu_bool_cellular-data=0");
	CHECK(vp27_bool_override(args, "cellular-data", &out, &why));
	CHECK(out == 0);
	CHECK(why != NULL);
	CHECK(strstr(why, "vayu_bool_cellular-data=0") != NULL);

	set_args("vayu_bool_cellular-data=1");
	out = -1;
	CHECK(vp27_bool_override(args, "cellular-data", &out, &why));
	CHECK(out == 1);

	/* the name has to be the whole name */
	set_args("vayu_bool_cellular-data27=1");
	out = -1;
	CHECK(!vp27_bool_override(args, "cellular-data", &out, &why));
	CHECK(out == -1);

	/* a key nobody overrode */
	set_args("vayu_bool_ipad=1");
	CHECK(!vp27_bool_override(args, "bluetooth", &out, &why));

	CHECK(!vp27_bool_override(args, NULL, &out, &why));
	CHECK(!vp27_bool_override(args, "", &out, &why));
	CHECK(!vp27_bool_override(NULL, "ipad", &out, &why));
	// cppcheck-suppress nullPointer
	CHECK(!vp27_bool_override(args, "ipad", NULL, &why));
}

/* =========================================================================
 * the answers
 * ========================================================================= */

static void
test_answers(void)
{
	const char *why = NULL;

	CHECK(vp27_answer_for("DeviceSupportsBatteryInformation", 0, &why) == VP27_ANSWER_TRUE);
	CHECK(why != NULL);

	/* no line: the two keys that would draw a cellular pane are answered no */
	CHECK(vp27_answer_for("cellular-data", 0, &why) == VP27_ANSWER_FALSE);
	CHECK(why != NULL);
	CHECK(vp27_answer_for("CellularData", 0, &why) == VP27_ANSWER_FALSE);
	CHECK(vp27_answer_for("SecureElement", 0, &why) == VP27_ANSWER_FALSE);

	/* a line (vayu_cell27=1): both are MobileGestalt's to answer again */
	CHECK(vp27_answer_for("cellular-data", 1, &why) == VP27_ANSWER_NONE);
	CHECK(why == NULL);
	CHECK(vp27_answer_for("SecureElement", 1, &why) == VP27_ANSWER_NONE);

	/* the battery is yes either way */
	CHECK(vp27_answer_for("DeviceSupportsBatteryInformation", 1, &why) == VP27_ANSWER_TRUE);

	/* everything else is nobody's business but MobileGestalt's */
	CHECK(vp27_answer_for("bluetooth", 0, &why) == VP27_ANSWER_NONE);
	CHECK(why == NULL);
	CHECK(vp27_answer_for("cellular-data-extra", 0, &why) == VP27_ANSWER_NONE);
	CHECK(vp27_answer_for("", 0, &why) == VP27_ANSWER_NONE);
	CHECK(vp27_answer_for(NULL, 0, &why) == VP27_ANSWER_NONE);

	/* a caller that wants no explanation */
	CHECK(vp27_answer_for("SecureElement", 0, NULL) == VP27_ANSWER_FALSE);
	CHECK(vp27_answer_for("bluetooth", 0, NULL) == VP27_ANSWER_NONE);
}

/* =========================================================================
 * the deduplicating log
 * ========================================================================= */

static void
test_seen(void)
{
	static struct vp27_seen seen;
	char name[32];
	int i;

	memset(&seen, 0, sizeof(seen));

	CHECK(vp27_seen_take(&seen, "PSSimStatusCache") == 1);
	CHECK(vp27_seen_take(&seen, "PSSimStatusCache") == 0);	/* said once */
	CHECK(seen.count == 1);
	CHECK(vp27_seen_take(&seen, "PSSimStatusCach") == 1);	/* not a prefix match */
	CHECK(seen.count == 2);

	CHECK(vp27_seen_take(NULL, "x") == 0);
	CHECK(vp27_seen_take(&seen, NULL) == 0);
	CHECK(vp27_seen_take(&seen, "") == 0);

	/* the table fills and then stops taking: no overrun, no silent wrap */
	memset(&seen, 0, sizeof(seen));
	for (i = 0; i < VP27_SEEN_MAX; i++) {
		snprintf(name, sizeof(name), "svc-%d", i);
		CHECK(vp27_seen_take(&seen, name) == 1);
	}
	CHECK(seen.count == VP27_SEEN_MAX);
	CHECK(vp27_seen_take(&seen, "one-too-many") == 0);
	CHECK(seen.count == VP27_SEEN_MAX);
	CHECK(vp27_seen_take(&seen, "svc-0") == 0);		/* still seen, still deduplicated */
}

static void
test_line(void)
{
	char line[VP27_LINE_MAX];
	int n;

	n = vp27_line(line, sizeof(line), "Preferences[337]", "mg27", "MGGetBoolAnswer",
	    "patched over pacibsp");
	CHECK(n == (int)strlen(line));
	CHECK_STR(line,
	    "vayu-prefs27: Preferences[337]: mg27: MGGetBoolAnswer: patched over pacibsp\n");

	n = vp27_line(line, sizeof(line), "Preferences[337]", "ctor", "prefs27", "on=1");
	CHECK_STR(line, "vayu-prefs27: Preferences[337]: ctor: prefs27: on=1\n");

	/* a missing piece is a "?", never a crash */
	n = vp27_line(line, sizeof(line), NULL, NULL, NULL, NULL);
	CHECK(n > 0);
	CHECK_STR(line, "vayu-prefs27: ?: ?: ?: \n");

	/* truncation: written bytes, NUL kept, and the newline survives it */
	memset(line, 'x', sizeof(line));
	n = vp27_line(line, 20, "t", "e", "k", "d");
	CHECK(n == 19);
	CHECK(line[19] == 0);
	CHECK(line[18] == '\n');
	CHECK(strncmp(line, "vayu-prefs27: t: e:", 18) == 0);

	/* nothing to write into */
	CHECK(vp27_line(NULL, 64, "t", "e", "k", "d") == 0);
	CHECK(vp27_line(line, 0, "t", "e", "k", "d") == 0);
}

/* =========================================================================
 * f32: the first 64 MobileGestalt keys
 * ========================================================================= */

static void
test_keystore(void)
{
	static struct vp32_keystore store;
	char name[32];
	int i;

	memset(&store, 0, sizeof(store));
	CHECK(vp32_keystore_count(&store) == 0);

	/* f31b stopped at 32; f32 must keep counting past it */
	for (i = 0; i < VP27_MG_KEYS_MAX; i++) {
		snprintf(name, sizeof(name), "mg-key-%d", i);
		CHECK(vp32_keystore_note(&store, name) == 1);
	}
	CHECK(vp32_keystore_count(&store) == VP27_MG_KEYS_MAX);
	CHECK(VP27_MG_KEYS_MAX == 64);			/* the number f31b's 32 became */
	CHECK(vp32_keystore_note(&store, "mg-key-63") == 0);	/* deduplicated */
	CHECK(vp32_keystore_note(&store, "mg-key-64") == 0);	/* full */
	CHECK(vp32_keystore_count(&store) == VP27_MG_KEYS_MAX);

	CHECK(vp32_keystore_note(NULL, "x") == 0);
	CHECK(vp32_keystore_note(&store, NULL) == 0);
	CHECK(vp32_keystore_note(&store, "") == 0);
	CHECK(vp32_keystore_count(NULL) == 0);

	/* the keys the f31b log ends on are the ones the next run has to name */
	memset(&store, 0, sizeof(store));
	CHECK(vp32_keystore_note(&store, "ContinuityCapability") == 1);
	CHECK(vp32_keystore_note(&store, "DeviceSupportsASTC") == 1);
	CHECK(vp32_keystore_note(&store, "ContinuityCapability") == 0);
	CHECK(vp32_keystore_count(&store) == 2);
}

/* =========================================================================
 * f32: +bundleWithURL: -- which URLs are worth a line
 * ========================================================================= */

static void
test_bundle_url(void)
{
	char name[VP27_KEY_MAX];

	CHECK(vp32_bundle_url_interesting(
	    "file:///System/Library/PreferenceBundles/AboutSettings.bundle/"));
	CHECK(vp32_bundle_url_interesting(
	    "file:///System/Library/PrivateFrameworks/Settings/GeneralSettingsUI.framework/"));
	CHECK(vp32_bundle_url_interesting(
	    "file:///System/Library/PrivateFrameworks/SettingsCellularUI.framework/"));
	CHECK(vp32_bundle_url_interesting(
	    "file:///System/Library/PreferenceBundles/PreferencesExtended.bundle/"));
	CHECK(vp32_bundle_url_interesting(
	    "file:///System/Library/PrivateFrameworks/Settings.framework/"));
	CHECK(vp32_bundle_url_interesting(
	    "file:///System/Library/PreferenceBundles/KeyboardSettings.bundle/PlugIns/x.bundle/"));

	/* not a Settings question: silent */
	CHECK(!vp32_bundle_url_interesting("file:///System/Library/Audio/MIDI Drivers/"));
	CHECK(!vp32_bundle_url_interesting(""));
	CHECK(!vp32_bundle_url_interesting(NULL));

	/* the short name a log line uses */
	CHECK(vp32_bundle_basename(
	    "file:///System/Library/PreferenceBundles/AboutSettings.bundle/",
	    name, sizeof(name)) > 0);
	CHECK_STR(name, "AboutSettings.bundle");
	CHECK(vp32_bundle_basename("/a/b.c", name, sizeof(name)) > 0);
	CHECK_STR(name, "b.c");
	CHECK(vp32_bundle_basename("no-slash", name, sizeof(name)) > 0);
	CHECK_STR(name, "no-slash");
	CHECK(vp32_bundle_basename("/trailing/", name, sizeof(name)) > 0);
	CHECK_STR(name, "trailing");
	CHECK(vp32_bundle_basename("/", name, sizeof(name)) == 0);
	CHECK_STR(name, "");
	CHECK(vp32_bundle_basename("", name, sizeof(name)) == 0);
	CHECK(vp32_bundle_basename(NULL, name, sizeof(name)) == 0);
	CHECK_STR(name, "");

	/* truncation stays inside the caller's buffer */
	CHECK(vp32_bundle_basename("/x/AboutSettings.bundle", name, 4) == 3);
	CHECK_STR(name, "Abo");

	/* the URL the About pane will come through, if f32 finds it */
	CHECK(vp32_bundle_url_interesting(
	    "file:///System/Library/PreferenceBundles/AboutSettings.bundle/") &&
	    vp32_bundle_basename(
	    "file:///System/Library/PreferenceBundles/AboutSettings.bundle/",
	    name, sizeof(name)) > 0 && strcmp(name, "AboutSettings.bundle") == 0);
}

/* =========================================================================
 * f32: is this the blank About push?
 * ========================================================================= */

static struct vp32_push_observation
blank_about(void)
{
	struct vp32_push_observation o;

	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_hosting = 1;
	o.title_is_about = 1;
	o.general_loaded = 1;
	o.about_loaded = 0;
	o.depth_after = 3;
	o.subviews = 1;
	o.list_like = 0;
	o.labels = 0;
	return o;
}

static void
test_classification(void)
{
	/* the two classes the live f31b log printed */
	CHECK(vp32_class_is_swiftui_hosting(
	    "_TtGC7SwiftUI19UIHostingControllerGVS_15ModifiedContentGVS_8LazyViewGVS_P10"
	    "$19f15e9c017SceneBridgeReaderGVS_16SubscriptionViewG"));
	CHECK(!vp32_class_is_swiftui_hosting(
	    "_TtGC7SwiftUI32NavigationStackHostingControllerVS_7AnyView_"));
	CHECK(vp32_class_is_swiftui_nav_hosting(
	    "_TtGC7SwiftUI32NavigationStackHostingControllerVS_7AnyView_"));
	CHECK(!vp32_class_is_swiftui_hosting("PSGAboutController"));
	CHECK(!vp32_class_is_swiftui_nav_hosting("PSGAboutController"));
	CHECK(!vp32_class_is_swiftui_hosting(NULL));
	CHECK(!vp32_class_is_swiftui_nav_hosting(""));

	/* what a view's class says about the content it holds */
	CHECK(vp32_view_kind_for_class("UITableView") == VP32_VIEW_LIST);
	CHECK(vp32_view_kind_for_class("UITableViewCell") == VP32_VIEW_LIST);
	CHECK(vp32_view_kind_for_class("UICollectionView") == VP32_VIEW_LIST);
	CHECK(vp32_view_kind_for_class("UIScrollView") == VP32_VIEW_LIST);
	CHECK(vp32_view_kind_for_class("WKWebView") == VP32_VIEW_LIST);
	CHECK(vp32_view_kind_for_class("UILabel") == VP32_VIEW_TEXT);
	CHECK(vp32_view_kind_for_class("UITextView") == VP32_VIEW_TEXT);
	CHECK(vp32_view_kind_for_class("UITextField") == VP32_VIEW_TEXT);
	CHECK(vp32_view_kind_for_class("UIView") == VP32_VIEW_OTHER);
	CHECK(vp32_view_kind_for_class("_UIHostingView") == VP32_VIEW_OTHER);
	CHECK(vp32_view_kind_for_class(NULL) == VP32_VIEW_OTHER);
	CHECK(vp32_view_kind_for_class("") == VP32_VIEW_OTHER);

	/* the titles Settings puts on that pane */
	CHECK(vp32_title_is_about("About"));
	CHECK(vp32_title_is_about("about"));
	CHECK(vp32_title_is_about("ABOUT"));
	CHECK(vp32_title_is_about("  About\t"));
	CHECK(!vp32_title_is_about("About This Device"));	/* not the pane */
	CHECK(!vp32_title_is_about("General"));
	CHECK(!vp32_title_is_about(""));
	CHECK(!vp32_title_is_about(NULL));
}

static void
test_push_decide(void)
{
	struct vp32_push_observation o;

	/* the blank About, at the push: conclusive, replace it now */
	o = blank_about();
	CHECK(vp32_push_decide(&o) == VP32_PUSH_REPLACE);
	/* ... and at 0.8 s it is still blank, so still replace */
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_REPLACE);

	/* a phone where the fix was not asked for: nothing is touched */
	o = blank_about();
	o.native_push_on = 0;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_LEAVE);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_LEAVE);

	/* AboutSettings.bundle loaded: PSGAboutController draws itself, hands off */
	o = blank_about();
	o.about_loaded = 1;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_LEAVE);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_LEAVE);

	/* GeneralSettingsUI never loaded: not the path we know, hands off */
	o = blank_about();
	o.general_loaded = 0;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_LEAVE);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_LEAVE);

	/* the first push of the app (Settings' own root): hands off */
	o = blank_about();
	o.depth_after = 1;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_LEAVE);
	/* ... and a stack of exactly General -> About is enough */
	o.depth_after = VP32_STACK_MIN;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_REPLACE);

	/* a title that says nothing and a class that is not SwiftUI: hands off */
	o = blank_about();
	o.title_is_about = 0;
	o.is_hosting = 0;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_LEAVE);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_LEAVE);

	/* a SwiftUI host with no About title: watch, because the view may still be empty */
	o = blank_about();
	o.title_is_about = 0;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_WATCH);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_REPLACE);	/* (still blank at 0.8 s) */

	/* an About title over a table: watch at the push, leave at 0.8 s */
	o = blank_about();
	o.list_like = 1;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_WATCH);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_LEAVE);

	/* the pane drew text: it is not blank, hands off */
	o = blank_about();
	o.labels = 1;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_WATCH);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_LEAVE);

	/* too much structure to be the white page */
	o = blank_about();
	o.subviews = VP32_SUBVIEW_MAX + 1;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_WATCH);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_LEAVE);

	/* the boundary: exactly the maximum is blank enough */
	o = blank_about();
	o.subviews = VP32_SUBVIEW_MAX;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_REPLACE);
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_REPLACE);

	/* a scroll view arrives a moment after the push: leave it alone at 0.8 s */
	o = blank_about();
	o.subviews = VP32_SUBVIEW_MAX;
	o.list_like = 2;
	CHECK(vp32_recheck_decide(&o) == VP32_PUSH_LEAVE);

	/* the navigation stack's own host is not a pane */
	o = blank_about();
	o.is_hosting = 0;
	o.is_nav_hosting = 1;
	o.title_is_about = 0;
	CHECK(vp32_push_decide(&o) == VP32_PUSH_LEAVE);

	/* nothing to look at */
	CHECK(vp32_push_decide(NULL) == VP32_PUSH_LEAVE);
	CHECK(vp32_recheck_decide(NULL) == VP32_PUSH_LEAVE);

	/* the names that go in the log */
	CHECK_STR(vp32_push_action_name(VP32_PUSH_LEAVE), "leave");
	CHECK_STR(vp32_push_action_name(VP32_PUSH_WATCH), "watch");
	CHECK_STR(vp32_push_action_name(VP32_PUSH_REPLACE), "replace");
	CHECK_STR(vp32_push_action_name((enum vp32_push_action)99), "?");
}

/* =========================================================================
 * the run
 * ========================================================================= */

int
main(void)
{
	test_arg();
	test_gates();
	test_bool_override();
	test_answers();
	test_seen();
	test_line();
	test_keystore();
	test_bundle_url();
	test_classification();
	test_push_decide();

	printf("%s: %d checks, %d failed\n", failures == 0 ? "PASS" : "FAIL", checks, failures);
	return failures == 0 ? 0 : 1;
}
