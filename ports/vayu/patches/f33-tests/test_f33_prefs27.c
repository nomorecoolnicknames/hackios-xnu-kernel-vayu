/*
 * test_f33_prefs27.c -- host test suite for vayu_prefs27_f33_logic.h (libhakios-prefs27, f33).
 *
 * Build and run:
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 test_f33_prefs27.c -o test_f33_prefs27
 *   ./test_f33_prefs27
 *
 * What it covers:
 *   1. the exact f32 failure modes, as regressions:
 *      - a hook that re-enters itself or its installer (f32.m:816/834/863 -> 1495-1549);
 *      - a hook that calls the API it replaced from inside itself (the NSBundle swizzles);
 *      - a push that mutates the navigation stack while the push is on the stack (f32.m:998/1044);
 *   2. boot-argument gating (default off, and the two-gate rules);
 *   3. About matching: English, Russian, PSGAboutController, AboutSettings*, SwiftUI hosting,
 *      EXHostViewController -- and the panes that must never match (General, Wi-Fi, ...);
 *   4. the device-fact formatters (decimal capacity, binary memory, MAC, software version),
 *      including zero/NULL safety;
 *   5. the re-entrancy guards, the rate limiter, the dedup tables and the log line builder.
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_prefs27_f33_logic.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int checks_run;
static int checks_failed;
static const char *current_case = "?";

static void
begin(const char *name)
{
	current_case = name;
}

#define CHECK(cond)                                                                     \
	do {                                                                            \
		checks_run++;                                                           \
		if (!(cond)) {                                                          \
			checks_failed++;                                                \
			printf("FAIL  %-52s  %s:%d  %s\n", current_case, __FILE__,        \
			    __LINE__, #cond);                                           \
		}                                                                       \
	} while (0)

#define CHECK_STR(got, want)                                                            \
	do {                                                                            \
		const char *got_ = (got);                                               \
		const char *want_ = (want);                                             \
		checks_run++;                                                           \
		if (got_ == NULL || want_ == NULL || strcmp(got_, want_) != 0) {         \
			checks_failed++;                                                \
			printf("FAIL  %-52s  %s:%d  got \"%s\" want \"%s\"\n",            \
			    current_case, __FILE__, __LINE__, got_ != NULL ? got_ : "(null)", \
			    want_ != NULL ? want_ : "(null)");                          \
		}                                                                       \
	} while (0)

/* =========================================================================
 * 1. The f32 failure modes, as regressions
 * ========================================================================= */

/*
 * f32's installer ran from inside the hooks (f32.m:816, 834, 863) behind a single flag, so a
 * nested hook entry re-entered it while it held hook_lock.  The f33 rule is one _Thread_local
 * counter per hook: only the outermost entry may do anything, and the guard is always balanced.
 */
static void
test_reentry_guard(void)
{
	int guard = 0;

	begin("reentry: only the outermost entry runs");
	CHECK(vp33_reentry_enter(&guard) == 1);
	CHECK(vp33_reentry_depth(&guard) == 1);
	CHECK(vp33_reentry_enter(&guard) == 0);		/* nested: must not run the body */
	CHECK(vp33_reentry_depth(&guard) == 2);
	CHECK(vp33_reentry_enter(&guard) == 0);
	CHECK(vp33_reentry_depth(&guard) == 3);
	vp33_reentry_leave(&guard);
	vp33_reentry_leave(&guard);
	CHECK(vp33_reentry_depth(&guard) == 1);
	vp33_reentry_leave(&guard);
	CHECK(vp33_reentry_depth(&guard) == 0);
	CHECK(vp33_reentry_enter(&guard) == 1);		/* usable again after unwinding */
	vp33_reentry_leave(&guard);

	begin("reentry: NULL and unbalanced leaves are safe");
	CHECK(vp33_reentry_enter(NULL) == 0);
	vp33_reentry_leave(NULL);			/* must not crash */
	CHECK(vp33_reentry_depth(NULL) == 0);
	{
		int zero = 0;

		vp33_reentry_leave(&zero);		/* must not go negative */
		CHECK(vp33_reentry_depth(&zero) == 0);
	}
}

/*
 * The f32 hook bodies called the framework they replaced (bundlePath, isLoaded, NSBundle
 * lookups) and installed from there.  vp33_hook_body_allowed() is the rule that says a body may
 * run only when it is the outermost call AND it touches none of the replaced API.
 */
static void
simulated_f32_hook(int *guard, int calls_replaced_api, int *body_runs, int *installs)
{
	if (!vp33_hook_body_allowed(guard, calls_replaced_api)) {
		return;
	}
	(*body_runs)++;
	(*installs)++;			/* (f32 installed from here: the deadlock) */
	vp33_hook_body_done(guard);
}

static void
test_hook_body_policy(void)
{
	int guard = 0;
	int body_runs = 0;
	int installs = 0;

	begin("hook body: an NSBundle-style hook is refused");
	simulated_f32_hook(&guard, 1, &body_runs, &installs);
	CHECK(body_runs == 0);
	CHECK(installs == 0);
	CHECK(vp33_reentry_depth(&guard) == 0);

	begin("hook body: a clean outermost hook runs once");
	simulated_f32_hook(&guard, 0, &body_runs, &installs);
	CHECK(body_runs == 1);
	CHECK(installs == 1);

	begin("hook body: nested entry is refused even when clean");
	guard = 1;			/* (outermost call still on the stack) */
	simulated_f32_hook(&guard, 0, &body_runs, &installs);
	CHECK(body_runs == 1);
	CHECK(installs == 1);
	guard = 0;

	begin("hook body: NULL guard is refused, never written through");
	CHECK(vp33_hook_body_allowed(NULL, 0) == 0);
	vp33_hook_body_done(NULL);
}

/*
 * f32 replaced the About controller from inside -pushViewController:animated: (and called -view
 * there, f32.m:998).  At push time f33 must only ever say "watch": every action that changes
 * UIKit must come from the 600 ms recheck.
 */
static void
test_push_never_mutates(void)
{
	struct vp33_observation o;
	enum vp33_push_action action;

	begin("push: a blank About host only arms the recheck");
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_about_class = 1;
	o.title_is_about = 1;
	o.depth_after = 2;
	o.subviews = 1;
	action = vp33_push_decide(&o);
	CHECK(action == VP33_ACT_WATCH);
	CHECK(action != VP33_ACT_NATIVE_FIRST);
	CHECK(action != VP33_ACT_POPULATE);

	begin("push: never acts, whatever the observation says");
	o.about_loaded = 1;			/* PSGAboutController already in the process */
	CHECK(vp33_push_decide(&o) == VP33_ACT_WATCH);
	o.table_rows = 0;
	o.labels = 0;
	o.subviews = 0;
	CHECK(vp33_push_decide(&o) == VP33_ACT_WATCH);
	o.native_push_on = 0;
	CHECK(vp33_push_decide(&o) == VP33_ACT_LEAVE);
}

/*
 * The recheck is where the work is allowed: native first when the pane's class is not loaded yet,
 * the real-facts table when it is and the pane is still empty, and nothing at all when the pane
 * drew itself.
 */
static void
test_recheck_decisions(void)
{
	struct vp33_observation o;

	begin("recheck: blank About + no PSGAboutController -> native first");
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.title_is_about = 1;
	o.depth_after = 2;
	o.subviews = 2;
	o.about_loaded = 0;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_NATIVE_FIRST);

	begin("recheck: blank About + PSGAboutController -> populate");
	o.about_loaded = 1;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_POPULATE);

	begin("recheck: a pane with rows is left alone");
	o.table_rows = 4;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_LEAVE);
	o.table_rows = 0;
	o.labels = 2;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_LEAVE);

	begin("recheck: a non-About pane is left alone");
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.depth_after = 2;
	o.about_loaded = 1;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_LEAVE);

	begin("recheck: a shallow stack (root pane) is left alone");
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_about_class = 1;
	o.about_loaded = 1;
	o.depth_after = 1;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_LEAVE);

	begin("recheck: native_push off -> leave");
	memset(&o, 0, sizeof(o));
	o.is_about_class = 1;
	o.about_loaded = 1;
	o.depth_after = 3;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_LEAVE);
}

static void
test_blank_rules(void)
{
	struct vp33_observation o;

	begin("blank: an empty host is blank");
	memset(&o, 0, sizeof(o));
	o.subviews = 1;
	CHECK(vp33_view_is_blank(&o) == 1);
	CHECK(vp33_has_content(&o) == 0);

	begin("blank: one label is content");
	o.labels = 1;
	CHECK(vp33_view_is_blank(&o) == 0);
	CHECK(vp33_has_content(&o) == 1);

	begin("blank: one table row is content");
	memset(&o, 0, sizeof(o));
	o.subviews = 2;
	o.table_rows = 1;
	CHECK(vp33_has_content(&o) == 1);
	CHECK(vp33_view_is_blank(&o) == 0);

	begin("blank: a busy view is not blank even with no rows");
	memset(&o, 0, sizeof(o));
	o.subviews = VP33_SUBVIEW_MAX + 1u;
	CHECK(vp33_view_is_blank(&o) == 0);

	begin("blank: NULL observation is never blank");
	CHECK(vp33_view_is_blank(NULL) == 0);
	CHECK(vp33_has_content(NULL) == 0);
}

/* =========================================================================
 * 2. Boot arguments
 * ========================================================================= */

static void
test_bootargs(void)
{
	begin("args: present key -> value");
	{
		char val[32];

		CHECK(vp33_arg("a=1 vayu_prefs27=1 b=2", "vayu_prefs27", val, sizeof(val)));
		CHECK_STR(val, "1");
	}
	begin("args: absent key");
	{
		char val[32];

		CHECK(!vp33_arg("a=1 b=2", "vayu_prefs27", val, sizeof(val)));
		CHECK_STR(val, "");
	}
	begin("args: a key that is a prefix of another is not a match");
	{
		char val[32];

		CHECK(!vp33_arg("vayu_prefs270=1", "vayu_prefs27", val, sizeof(val)));
		CHECK(!vp33_arg("xvayu_prefs27=1", "vayu_prefs27", val, sizeof(val)));
	}
	begin("args: tabs and newlines separate keys, the first occurrence wins");
	{
		char val[32];

		/* (a later duplicate cannot silently turn the shim on: first match wins) */
		CHECK(vp33_arg("vayu_prefs27=0\n\tvayu_prefs27=1 ", "vayu_prefs27", val,
		    sizeof(val)));
		CHECK_STR(val, "0");
		CHECK(vp33_arg("\tvayu_cell27=1\n", "vayu_cell27", val, sizeof(val)));
		CHECK_STR(val, "1");
	}
	begin("args: NULL and empty inputs");
	{
		char val[32];

		CHECK(!vp33_arg(NULL, "vayu_prefs27", val, sizeof(val)));
		CHECK(!vp33_arg("vayu_prefs27=1", NULL, val, sizeof(val)));
		CHECK(!vp33_arg("", "vayu_prefs27", val, sizeof(val)));
		CHECK(!vp33_arg("vayu_prefs27", "vayu_prefs27", val, sizeof(val)));
	}
	begin("args: a value longer than the buffer is truncated, not overrun");
	{
		char val[4];

		CHECK(vp33_arg("vayu_prefs27=123456789", "vayu_prefs27", val, sizeof(val)));
		CHECK_STR(val, "123");
	}
}

static void
test_gates(void)
{
	begin("gate: absent -> everything off");
	CHECK(vp33_gate("") == 0);
	CHECK(vp33_about_fix_on("") == 0);
	CHECK(vp33_native_push_on("") == 0);
	CHECK(vp33_cell27_on("") == 0);

	begin("gate: vayu_prefs27=0 -> off");
	CHECK(vp33_gate("vayu_prefs27=0") == 0);
	CHECK(vp33_about_fix_on("vayu_prefs27=0") == 0);
	CHECK(vp33_native_push_on("vayu_prefs27=0 vayu_about27_native_push=1") == 0);

	begin("gate: vayu_prefs27=1 -> on, and the about fix defaults on");
	CHECK(vp33_gate("vayu_prefs27=1") == 1);
	CHECK(vp33_about_fix_on("vayu_prefs27=1") == 1);

	begin("gate: vayu_about27_fix=0 turns the fix off");
	CHECK(vp33_about_fix_on("vayu_prefs27=1 vayu_about27_fix=0") == 0);
	CHECK(vp33_native_push_on("vayu_prefs27=1 vayu_about27_fix=0 "
	    "vayu_about27_native_push=1") == 0);

	begin("gate: the native fill needs both gates");
	CHECK(vp33_native_push_on("vayu_about27_native_push=1") == 0);
	CHECK(vp33_native_push_on("vayu_prefs27=1 vayu_about27_native_push=1") == 1);
	CHECK(vp33_native_push_on("vayu_prefs27=1 vayu_about27_fix=1 "
	    "vayu_about27_native_push=1") == 1);

	begin("gate: the MG patch is independent of the shim gate");
	CHECK(vp33_mg_patch_on("vayu_about27_mg_patch=1") == 1);
	CHECK(vp33_mg_patch_on("vayu_about27_mg_patch=0") == 0);
	CHECK(vp33_mg_patch_on("vayu_prefs27=1") == 0);

	begin("gate: the f32f command line, parsed exactly");
	{
		const char *f32f = "vayu_prefs27=1 vayu_about27_fix=1 vayu_about27_mg_patch=1 "
		    "vayu_about27_native_push=1";

		CHECK(vp33_gate(f32f) == 1);
		CHECK(vp33_about_fix_on(f32f) == 1);
		CHECK(vp33_native_push_on(f32f) == 1);
		CHECK(vp33_cell27_on(f32f) == 0);
	}

	begin("gate: the f32d command line, parsed exactly");
	{
		const char *f32d = "vayu_prefs27=0 vayu_about27_fix=0 vayu_about27_mg_patch=1";

		CHECK(vp33_gate(f32d) == 0);
		CHECK(vp33_about_fix_on(f32d) == 0);
		CHECK(vp33_native_push_on(f32d) == 0);
	}
}

static void
test_bool_overrides(void)
{
	int answer = 0;
	const char *why = NULL;

	begin("bool override: present");
	CHECK(vp33_bool_override("vayu_bool_TouchDelivery120Hz=1", "TouchDelivery120Hz",
	    &answer, &why));
	CHECK(answer == 1);
	CHECK(why != NULL && strstr(why, "boot argument") != NULL);

	begin("bool override: zero");
	CHECK(vp33_bool_override("vayu_bool_InternalBuild=0", "InternalBuild", &answer, &why));
	CHECK(answer == 0);

	begin("bool override: absent, NULL and empty inputs");
	CHECK(!vp33_bool_override("vayu_bool_X=1", "Y", &answer, &why));
	CHECK(!vp33_bool_override(NULL, "Y", &answer, &why));
	CHECK(!vp33_bool_override("vayu_bool_X=1", NULL, &answer, &why));
	CHECK(!vp33_bool_override("vayu_bool_X=1", "", &answer, &why));
	CHECK(!vp33_bool_override("vayu_bool_X=1", "X", NULL, &why));
}

static void
test_mg_table(void)
{
	enum vp33_mg_answer ans = VP33_MG_PASS;
	const char *why = NULL;
	bool answer = false;

	begin("mg table: the battery answer is yes");
	CHECK(vp33_mg_table_answer("DeviceSupportsBatteryInformation", 0, &ans, &why));
	CHECK(ans == VP33_MG_TRUE);

	begin("mg table: cellular-data is no only without a line");
	CHECK(vp33_mg_table_answer("cellular-data", 0, &ans, &why));
	CHECK(ans == VP33_MG_FALSE);
	CHECK(vp33_mg_table_answer("CellularData", 1, &ans, &why) == 0);
	CHECK(ans == VP33_MG_PASS);

	begin("mg table: an unknown key is passed through");
	CHECK(vp33_mg_table_answer("TouchDelivery120Hz", 0, &ans, &why) == 0);
	CHECK(ans == VP33_MG_PASS);
	CHECK(!vp33_mg_table_answer(NULL, 0, &ans, &why));
	CHECK(!vp33_mg_table_answer("", 0, &ans, &why));

	begin("mg resolve: a boot argument beats the table");
	CHECK(vp33_mg_resolve("vayu_bool_cellular-data=1", "cellular-data", 0, &answer, &why));
	CHECK(answer == true);

	begin("mg resolve: the table answers when there is no argument");
	CHECK(vp33_mg_resolve("", "cellular-data", 0, &answer, &why));
	CHECK(answer == false);
	CHECK(why != NULL && strstr(why, "cellular") != NULL);

	begin("mg resolve: unknown key -> pass through");
	answer = true;
	CHECK(!vp33_mg_resolve("", "SomeKey", 0, &answer, &why));
	CHECK(answer == false);
	CHECK(why == NULL);
}

/* =========================================================================
 * 3. About matching
 * ========================================================================= */

static void
test_titles(void)
{
	begin("title: English About");
	CHECK(vp33_title_is_about("About") == 1);
	CHECK(vp33_title_is_about("about") == 1);
	CHECK(vp33_title_is_about("  ABOUT  ") == 1);
	CHECK(vp33_title_is_about("\tAbout\r\n") == 1);

	begin("title: Russian \"Об этом устройстве\" and \"Об устройстве\"");
	CHECK(vp33_title_is_about("\xD0\x9E\xD0\xB1 \xD1\x8D\xD1\x82\xD0\xBE\xD0\xBC "
	    "\xD1\x83\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2"
	    "\xD0\xB5") == 1);
	CHECK(vp33_title_is_about("\xD0\xBE\xD0\xB1 \xD1\x83\xD1\x81\xD1\x82\xD1\x80"
	    "\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5") == 1);

	begin("title: the panes that must never match");
	CHECK(vp33_title_is_about("General") == 0);
	CHECK(vp33_title_is_about("Wi-Fi") == 0);
	CHECK(vp33_title_is_about("About & Legal") == 0);	/* (not the About pane) */
	CHECK(vp33_title_is_about("") == 0);
	CHECK(vp33_title_is_about(NULL) == 0);

	begin("title: normalize trims and folds case");
	{
		char out[VP33_TITLE_MAX];

		CHECK(vp33_normalize_title("  AbOuT  ", out, sizeof(out)));
		CHECK_STR(out, "about");
		CHECK(vp33_normalize_title(NULL, out, sizeof(out)) == false);
		CHECK_STR(out, "");
		CHECK(vp33_normalize_title("About", out, 1) == false);
	}
}

static void
test_classes_and_bundles(void)
{
	begin("class: PSGAboutController and friends");
	CHECK(vp33_class_is_psg_about("PSGAboutController") == 1);
	CHECK(vp33_class_is_about_like("PSGAboutController") == 1);
	/* (the data source is not a view controller: nothing to match on a push) */
	CHECK(vp33_class_is_about_like("PSGAboutDataSource") == 0);
	CHECK(vp33_class_is_about_like("_TtC13AboutSettings25AboutSettingsPluginLoader") == 1);
	CHECK(vp33_class_is_about_like("AboutSettingsViewController") == 1);

	begin("class: SwiftUI hosts and EXHostViewController");
	CHECK(vp33_class_is_swiftui_hosting(
	    "_TtGC7SwiftUI19UIHostingControllerV13AboutSettings") == 1);
	CHECK(vp33_class_is_swiftui_nav_hosting(
	    "_TtGC7SwiftUI32NavigationStackHostingControllerV...") == 1);
	CHECK(vp33_class_is_swiftui_hosting(
	    "_TtGC7SwiftUI32NavigationStackHostingControllerV...") == 0);
	CHECK(vp33_class_is_exhost("EXHostViewController") == 1);
	CHECK(vp33_class_is_exhost("EXHostViewServiceContext") == 1);

	begin("class: the panes that must never match");
	CHECK(vp33_class_is_about_like("GeneralSettingsController") == 0);
	CHECK(vp33_class_is_about_like("PSWiFiSettingsController") == 0);
	CHECK(vp33_class_is_about_like("") == 0);
	CHECK(vp33_class_is_about_like(NULL) == 0);

	begin("vc: an EXHostViewController titled About is an About pane");
	CHECK(vp33_vc_matches_about("EXHostViewController", "About", NULL) == 1);
	CHECK(vp33_vc_matches_about("_TtGC7SwiftUI19UIHostingController", NULL, "About") == 1);
	CHECK(vp33_vc_matches_about("UIViewController", "General", "General") == 0);
	CHECK(vp33_vc_matches_about(NULL, NULL, NULL) == 0);

	begin("bundle: AboutSettings.bundle by path and by URL");
	CHECK(vp33_bundle_basename_is_about(
	    "/System/Library/PreferenceBundles/AboutSettings.bundle") == 1);
	CHECK(vp33_bundle_basename_is_about(
	    "/System/Library/PreferenceBundles/AboutSettings.bundle/") == 1);
	CHECK(vp33_bundle_basename_is_about(
	    "file:///System/Library/PreferenceBundles/AboutSettings.bundle/") == 1);
	CHECK(vp33_bundle_path_is_about(
	    "/System/Library/PreferenceBundles/AboutSettings.bundle") == 1);
	CHECK(vp33_bundle_basename_is_about(
	    "/System/Library/PreferenceBundles/GeneralSettings.bundle") == 0);
	CHECK(vp33_bundle_basename_is_about(NULL) == 0);
	CHECK(vp33_bundle_path_is_about("") == 0);

	begin("bundle: basename extraction");
	{
		char base[VP33_KEY_MAX];

		CHECK(vp33_bundle_basename("/a/b/c/AboutSettings.bundle", base, sizeof(base)) > 0);
		CHECK_STR(base, "AboutSettings.bundle");
		CHECK(vp33_bundle_basename("AboutSettings.bundle", base, sizeof(base)) > 0);
		CHECK_STR(base, "AboutSettings.bundle");
		CHECK(vp33_bundle_basename("", base, sizeof(base)) == 0);
		CHECK(vp33_bundle_basename(NULL, base, sizeof(base)) == 0);
		CHECK(vp33_bundle_basename("/", base, sizeof(base)) == 0);
	}
}

/* =========================================================================
 * 4. Device-fact formatters
 * ========================================================================= */

static void
test_formatters(void)
{
	char out[64];

	begin("format: capacity is decimal GB, rounded");
	CHECK(vp33_format_capacity(128000000000ULL, out, sizeof(out)) > 0);
	CHECK_STR(out, "128 GB");
	CHECK(vp33_format_capacity(127500000000ULL, out, sizeof(out)) > 0);
	CHECK_STR(out, "128 GB");			/* (rounded up from 127.5) */
	CHECK(vp33_format_capacity(118274295808ULL, out, sizeof(out)) > 0);
	CHECK_STR(out, "118 GB");

	begin("format: available is decimal GB too");
	CHECK(vp33_format_available(42949672960ULL, out, sizeof(out)) > 0);
	CHECK_STR(out, "43 GB");

	begin("format: zero and NULL safety");
	CHECK(vp33_format_capacity(0, out, sizeof(out)) >= 0);
	CHECK_STR(out, "0 GB");
	CHECK(vp33_format_capacity(1, NULL, 0) == 0);
	CHECK(vp33_format_capacity(1, out, 0) == 0);
	CHECK(vp33_format_capacity(1, out, 1) == 0);

	begin("format: memory is binary GB");
	CHECK(vp33_format_gib(8589934592ULL, out, sizeof(out)) > 0);
	CHECK_STR(out, "8 GB");
	CHECK(vp33_format_gib(6442450944ULL, out, sizeof(out)) > 0);
	CHECK_STR(out, "6 GB");
	CHECK(vp33_format_gib(0, out, sizeof(out)) >= 0);
	CHECK_STR(out, "0 GB");

	begin("format: MAC address");
	{
		const uint8_t mac[6] = { 0xAA, 0xBB, 0xCC, 0x0D, 0xEE, 0xFF };

		CHECK(vp33_format_mac(mac, out, sizeof(out)) == 17);
		CHECK_STR(out, "aa:bb:cc:0d:ee:ff");
	}
	begin("format: MAC zero/NULL/short buffers");
	{
		const uint8_t zero[6] = { 0, 0, 0, 0, 0, 0 };
		const uint8_t full[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
		char small[8];

		CHECK(vp33_format_mac(zero, out, sizeof(out)) == 17);
		CHECK_STR(out, "00:00:00:00:00:00");
		CHECK(vp33_mac_is_usable(zero) == 0);
		CHECK(vp33_mac_is_usable(full) == 0);
		CHECK(vp33_mac_is_usable(NULL) == 0);
		CHECK(vp33_format_mac(NULL, out, sizeof(out)) == 0);
		CHECK_STR(out, "");
		CHECK(vp33_format_mac(zero, small, sizeof(small)) == (int)sizeof(small) - 1);
		CHECK_STR(small, "00:00:0");
	}
	begin("format: MAC usability");
	{
		const uint8_t real[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };

		CHECK(vp33_mac_is_usable(real) == 1);
	}

	begin("format: software version");
	CHECK(vp33_format_software_version("27.0", "24A123", out, sizeof(out)) > 0);
	CHECK_STR(out, "27.0 (24A123)");
	CHECK(vp33_format_software_version("27.0", NULL, out, sizeof(out)) > 0);
	CHECK_STR(out, "27.0");
	CHECK(vp33_format_software_version(NULL, "24A123", out, sizeof(out)) > 0);
	CHECK_STR(out, "24A123");
	CHECK(vp33_format_software_version(NULL, NULL, out, sizeof(out)) > 0);
	CHECK_STR(out, "Unavailable");
	CHECK(vp33_format_software_version(NULL, NULL, NULL, 0) == 0);

	begin("format: plain, and the snprintf finisher");
	CHECK(vp33_format_plain("hello", out, sizeof(out)) > 0);
	CHECK_STR(out, "hello");
	CHECK(vp33_format_plain(NULL, out, sizeof(out)) == 0);
	CHECK_STR(out, "");
	CHECK(vp33_snprintf_finish(out, 4, 10) == 3);
	CHECK(vp33_snprintf_finish(NULL, 0, 1) == 0);
	CHECK(vp33_snprintf_finish(out, sizeof(out), -1) == 0);
}

/* =========================================================================
 * 5. The log, the dedup tables and the rate limiter
 * ========================================================================= */

static void
test_log_line(void)
{
	char line[VP33_LINE_MAX];
	int n;

	begin("log: one line, prefix, tag and newline");
	n = vp33_line(line, sizeof(line), "Preferences[431]", "mg27-key", "multitasking",
	    "asked, answered by MobileGestalt (5 of 64)");
	CHECK(n > 0);
	CHECK(strncmp(line, "vayu-prefs27: Preferences[431]: mg27-key: multitasking: asked",
	    60) == 0);
	CHECK(line[n - 1] == '\n');

	begin("log: NULL fields do not crash and do not print NULL");
	n = vp33_line(line, sizeof(line), NULL, NULL, NULL, NULL);
	CHECK(n > 0);
	CHECK(strstr(line, "(null)") == NULL);
	CHECK(strstr(line, "?") != NULL);

	begin("log: truncation keeps a newline and stays inside the buffer");
	n = vp33_line(line, 24, "tag", "event", "key", "0123456789012345678901234567890");
	CHECK(n == 23);
	CHECK(line[22] == '\n');
	CHECK(line[23] == 0);
	CHECK(vp33_line(NULL, 10, "t", "e", "k", "d") == 0);
	CHECK(vp33_line(line, 0, "t", "e", "k", "d") == 0);
}

static void
test_dedup_tables(void)
{
	struct vp33_seen seen;
	struct vp33_keystore keys;
	int i;

	begin("dedup: first take wins, repeats do not");
	memset(&seen, 0, sizeof(seen));
	CHECK(vp33_seen_take(&seen, "a") == 1);
	CHECK(vp33_seen_take(&seen, "a") == 0);
	CHECK(vp33_seen_take(&seen, "b") == 1);
	CHECK(seen.count == 2);

	begin("dedup: NULL, empty and a full table");
	CHECK(vp33_seen_take(NULL, "a") == 0);
	CHECK(vp33_seen_take(&seen, NULL) == 0);
	CHECK(vp33_seen_take(&seen, "") == 0);
	memset(&seen, 0, sizeof(seen));
	for (i = 0; i < VP33_SEEN_MAX; i++) {
		char key[16];

		snprintf(key, sizeof(key), "k%d", i);
		CHECK(vp33_seen_take(&seen, key) == 1);
	}
	CHECK(vp33_seen_take(&seen, "one-too-many") == 0);

	begin("keystore: 64 unique keys, then no more");
	memset(&keys, 0, sizeof(keys));
	for (i = 0; i < VP33_MG_KEYS_MAX; i++) {
		char key[32];

		snprintf(key, sizeof(key), "TouchDelivery%03d", i);
		CHECK(vp33_keystore_note(&keys, key) == 1);
	}
	CHECK(vp33_keystore_count(&keys) == VP33_MG_KEYS_MAX);
	CHECK(vp33_keystore_note(&keys, "one-too-many") == 0);
	CHECK(vp33_keystore_note(&keys, "TouchDelivery000") == 0);	/* (already there) */
	CHECK(vp33_keystore_count(NULL) == 0);
}

static void
test_rate_limiter(void)
{
	struct vp33_rate_limit rl;
	unsigned i;
	unsigned allowed;

	begin("rate: at most 30 lines per second");
	vp33_rate_limit_init(&rl);
	allowed = 0;
	for (i = 0; i < 100; i++) {
		if (vp33_rate_limit_allow(&rl, 1000 + (int64_t)i, 30, 1000)) {
			allowed++;
		}
	}
	CHECK(allowed == 30);

	begin("rate: the window reopens");
	CHECK(vp33_rate_limit_allow(&rl, 2500, 30, 1000) == 1);

	begin("rate: a clock that goes backwards resets rather than blocks");
	vp33_rate_limit_init(&rl);
	CHECK(vp33_rate_limit_allow(&rl, 5000, 5, 1000) == 1);
	CHECK(vp33_rate_limit_allow(&rl, 5001, 5, 1000) == 1);
	CHECK(vp33_rate_limit_allow(&rl, 10, 5, 1000) == 1);

	begin("rate: NULL and zero limits deny, never crash");
	CHECK(vp33_rate_limit_allow(NULL, 1, 1, 1000) == 0);
	vp33_rate_limit_init(NULL);
	vp33_rate_limit_init(&rl);
	CHECK(vp33_rate_limit_allow(&rl, 1, 0, 1000) == 0);
	CHECK(vp33_rate_limit_allow(&rl, 1, 1, 0) == 0);
	CHECK(vp33_rate_limit_allow(&rl, 1, 1, -1) == 0);
}

static void
test_views_and_population(void)
{
	begin("view kind: lists and text");
	CHECK(vp33_view_kind_for_class("UITableView") == VP33_VIEW_LIST);
	CHECK(vp33_view_kind_for_class("UICollectionView") == VP33_VIEW_LIST);
	CHECK(vp33_view_kind_for_class("UIScrollView") == VP33_VIEW_LIST);
	CHECK(vp33_view_kind_for_class("UILabel") == VP33_VIEW_TEXT);
	CHECK(vp33_view_kind_for_class("UITextView") == VP33_VIEW_TEXT);
	CHECK(vp33_view_kind_for_class("UIView") == VP33_VIEW_OTHER);
	CHECK(vp33_view_kind_for_class(NULL) == VP33_VIEW_OTHER);

	begin("population: rows must be real and the pane must be empty");
	CHECK(vp33_table_population_ok(9, 0, 0) == 1);
	CHECK(vp33_table_population_ok(1, 0, 0) == 1);
	CHECK(vp33_table_population_ok(0, 0, 0) == 0);		/* nothing real to show */
	CHECK(vp33_table_population_ok(-1, 0, 0) == 0);
	CHECK(vp33_table_population_ok(9, 1, 0) == 0);		/* already filled */
	CHECK(vp33_table_population_ok(9, 0, 3) == 0);		/* the pane drew rows */
	CHECK(vp33_table_population_ok(VP33_ROWS_MAX + 1, 0, 0) == 0);

	begin("action names are all distinct and never NULL");
	CHECK(vp33_push_action_name(VP33_ACT_LEAVE) != NULL);
	CHECK(vp33_push_action_name(VP33_ACT_NATIVE_FIRST) != NULL);
	CHECK(vp33_push_action_name(VP33_ACT_WATCH) != NULL);
	CHECK(vp33_push_action_name(VP33_ACT_POPULATE) != NULL);
	CHECK(strcmp(vp33_push_action_name(VP33_ACT_LEAVE),
	    vp33_push_action_name(VP33_ACT_WATCH)) != 0);
	CHECK(vp33_push_action_name((enum vp33_push_action)99) != NULL);
}

/* =========================================================================
 * 6. A whole f32f scenario, end to end through the decisions
 * ========================================================================= */

static void
test_f32f_scenario(void)
{
	const char *args = "vayu_prefs27=1 vayu_about27_fix=1 vayu_about27_mg_patch=1 "
	    "vayu_about27_native_push=1";
	struct vp33_observation o;
	int guard = 0;

	begin("scenario: f32f boots with all four gates, native fill on");
	CHECK(vp33_gate(args) == 1);
	CHECK(vp33_about_fix_on(args) == 1);
	CHECK(vp33_mg_patch_on(args) == 1);
	CHECK(vp33_native_push_on(args) == 1);

	begin("scenario: an MG key answered by the table logs exactly once");
	{
		struct vp33_keystore keys;

		memset(&keys, 0, sizeof(keys));
		CHECK(vp33_keystore_note(&keys, "TouchDelivery120Hz") == 1);
		CHECK(vp33_keystore_note(&keys, "TouchDelivery120Hz") == 0);
	}

	begin("scenario: General is pushed and is not an About pane");
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.depth_after = 2;
	o.subviews = 1;
	CHECK(vp33_push_decide(&o) == VP33_ACT_LEAVE);
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_LEAVE);

	begin("scenario: About is pushed blank -> watch, then native first");
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_hosting = 1;
	o.title_is_about = 1;
	o.depth_after = 3;
	o.subviews = 1;
	CHECK(vp33_push_decide(&o) == VP33_ACT_WATCH);
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_NATIVE_FIRST);

	begin("scenario: the hook ran once and is out of its guard before the recheck");
	CHECK(vp33_reentry_enter(&guard) == 1);
	CHECK(vp33_push_decide(&o) == VP33_ACT_WATCH);
	vp33_reentry_leave(&guard);
	CHECK(vp33_reentry_depth(&guard) == 0);

	begin("scenario: PSGAboutController placed but empty -> populate");
	o.about_loaded = 1;
	o.subviews = 3;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_POPULATE);

	begin("scenario: the table is only drawn when real rows exist");
	CHECK(vp33_table_population_ok(0, 0, 0) == 0);
	CHECK(vp33_table_population_ok(9, 0, 0) == 1);

	begin("scenario: native first worked -> the pane has rows -> leave");
	o.table_rows = 9;
	CHECK(vp33_recheck_decide(&o) == VP33_ACT_LEAVE);
}

int
main(void)
{
	printf("test_f33_prefs27: vayu_prefs27_f33_logic.h (libhakios-prefs27 f33)\n");
	printf("--------------------------------------------------------------------\n");

	test_reentry_guard();
	test_hook_body_policy();
	test_push_never_mutates();
	test_recheck_decisions();
	test_blank_rules();
	test_bootargs();
	test_gates();
	test_bool_overrides();
	test_mg_table();
	test_titles();
	test_classes_and_bundles();
	test_formatters();
	test_log_line();
	test_dedup_tables();
	test_rate_limiter();
	test_views_and_population();
	test_f32f_scenario();

	printf("--------------------------------------------------------------------\n");
	printf("%d checks, %d failed\n", checks_run, checks_failed);
	if (checks_failed != 0) {
		printf("RESULT: FAILED\n");
		return 1;
	}
	printf("RESULT: 100%% PASS (%d/%d)\n", checks_run, checks_run);
	return 0;
}
