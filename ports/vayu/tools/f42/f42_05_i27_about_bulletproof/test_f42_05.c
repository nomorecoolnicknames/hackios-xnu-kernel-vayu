/*
 * test_f42_05.c -- Exhaustive C11 ASan + UBSan host test suite for Round f42-05:
 *   Settings -> General -> About 100% Bulletproof Push Fix (vayu_libprefs27.f42.m)
 *
 * Verifies all 6 R42-04 edge cases:
 *   1. Multi-string cell scanning: SF Symbol "Info" / chevron before "About" or
 *      Russian "Об этом устройстве" / "Об устройстве" or accessibilityIdentifier.
 *   2. UIWindow.sendEvent touch tracking: tap <= 12.0 pt accepted, drag > 12.0 pt
 *      rejected (both mid-drag via Moved and at Ended), cancelled/unmatched rejected,
 *      strict context guard (top_is_general && !top_is_about).
 *   3. Deep 20-hop SwiftUI row matching (24-hop cap) for BOTH cell classes
 *      (ListCoreCellHost / UICollectionViewListCell) AND pure SwiftUI non-cell rows
 *      (28..120 pt x >= 180 pt), plus 2-row section bleed prevention (44 -> 88 pt).
 *   4. Owning UINavigationController scoring verifying row_view descendant in
 *      UISplitViewController window fallback.
 *   5. Dual async PSGAboutController recheck state machine (450 ms -> WAIT_SECOND_RECHECK
 *      -> 900 ms -> POPULATE 3-section VayuAboutViewController; or LEAVE if populated).
 *   6. vayu_about27_mg_patch=0 by default + real statfs() byte formatting with ZERO
 *      hardcoded storage lies + ARM64e PAC-safe prologue validation.
 *
 * Build & run:
 *   python-zig cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I . test_f42_05.c -o test_f42_05 && ./test_f42_05
 *
 * SPDX-License-Identifier: MIT
 */
#include "vayu_f42_05_logic.h"
#include "vayu_mg27_prologue.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond) do { \
	if (cond) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	} \
} while (0)

#define CHECK_STR(a, b) do { \
	const char *_a = (a); \
	const char *_b = (b); \
	if (_a != NULL && _b != NULL && strcmp(_a, _b) == 0) { \
		g_pass++; \
	} else { \
		g_fail++; \
		fprintf(stderr, "FAIL %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, \
		    _a ? _a : "(null)", _b ? _b : "(null)"); \
	} \
} while (0)

/* =========================================================================
 * Edge Case 1: Multi-string scanning (SF Symbol "Info" before "About" / RU)
 * ========================================================================= */

static void
test_edge1_multi_string_scan(void)
{
	/* Classic R42-04 failure: SF Symbol icon a11y "Info" + chevron BEFORE "About" */
	const char *swiftui_cell_en[] = {
		"Info",
		"chevron.forward",
		"Disclosure",
		"About"
	};
	CHECK(vp42_candidates_contain_about(swiftui_cell_en, 4) == 1);

	/* Russian "Об этом устройстве" after leading icon/badge strings */
	const char *swiftui_cell_ru1[] = {
		"Info",
		"   ",
		"\xD0\x9E\xD0\xB1 \xD1\x8D\xD1\x82\xD0\xBE\xD0\xBC \xD1\x83\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5"
	};
	CHECK(vp42_candidates_contain_about(swiftui_cell_ru1, 3) == 1);

	/* Russian short form "Об устройстве" (mixed case + whitespace) */
	const char *swiftui_cell_ru2[] = {
		"icon.gear",
		"  \xD0\x9E\xD0\x91 \xD0\xA3\xD0\xA1\xD0\xA2\xD0\xA0\xD0\x9E\xD0\x99\xD0\xA1\xD0\xA2\xD0\x92\xD0\x95  "
	};
	CHECK(vp42_candidates_contain_about(swiftui_cell_ru2, 2) == 1);

	/* accessibilityIdentifier match even when visible labels are custom/empty */
	const char *swiftui_a11y_id[] = {
		"Info",
		"com.apple.settings.general.about"
	};
	CHECK(vp42_candidates_contain_about(swiftui_a11y_id, 2) == 1);

	const char *swiftui_a11y_id2[] = {
		"Info",
		"General/About"
	};
	CHECK(vp42_candidates_contain_about(swiftui_a11y_id2, 2) == 1);

	/* Streaming scanner tracks first_nonempty vs matched_text and total_strings */
	struct vp42_text_scan sc;
	vp42_text_scan_init(&sc);
	CHECK(vp42_text_scan_feed(&sc, "   ") == 0);
	CHECK(sc.total_strings == 0u);
	CHECK(vp42_text_scan_feed(&sc, "Info") == 0);
	CHECK(sc.total_strings == 1u);
	CHECK(sc.matched_about == 0);
	CHECK_STR(sc.first_nonempty, "Info");
	CHECK(vp42_text_scan_feed(&sc, "chevron.forward") == 0);
	CHECK(vp42_text_scan_feed(&sc, "About") == 1);
	CHECK(sc.matched_about == 1);
	CHECK(sc.total_strings == 3u);
	CHECK_STR(sc.first_nonempty, "Info");
	CHECK_STR(sc.matched_text, "About");

	/* Non-About rows MUST NOT false-positive (even with "About ..." prefix!) */
	const char *other_rows[] = {
		"Info",
		"Software Update",
		"About Privacy",
		"About Advertising & Privacy",
		"AirDrop",
		"General"
	};
	CHECK(vp42_candidates_contain_about(other_rows, 6) == 0);

	/* Selection matcher uses scan result + safe empty-cell positional fallback */
	struct vp42_text_scan empty_scan;
	vp42_text_scan_init(&empty_scan);
	CHECK(vp42_selection_is_about(1, &sc, NULL, NULL, 1, 2, 4) == 1);
	CHECK(vp42_selection_is_about(1, &empty_scan, NULL, NULL, 1, 0, 4) == 1);
	CHECK(vp42_selection_is_about(1, &empty_scan, NULL, NULL, 1, 1, 4) == 0);
	CHECK(vp42_selection_is_about(0, &empty_scan, NULL, NULL, 1, 0, 4) == 0);

	struct vp42_text_scan sw_scan;
	vp42_text_scan_init(&sw_scan);
	vp42_text_scan_feed(&sw_scan, "Software Update");
	CHECK(vp42_selection_is_about(1, &sw_scan, NULL, NULL, 1, 0, 4) == 0);
}

/* =========================================================================
 * Edge Case 2: Drag rejection (>12.0 pt) & strict context guard
 * ========================================================================= */

static void
test_edge2_drag_and_context_guards(void)
{
	/* Euclidean 12.0 pt boundary */
	CHECK(vp42_is_drag(100.0, 200.0, 100.0, 200.0) == 0);
	CHECK(vp42_is_drag(100.0, 200.0, 112.0, 200.0) == 0); /* exact 12.0 pt -> tap */
	CHECK(vp42_is_drag(100.0, 200.0, 100.0, 212.01) == 1); /* 12.01 pt -> drag */
	CHECK(vp42_is_drag(100.0, 200.0, 109.0, 209.0) == 1); /* hypot(9,9)=12.73 > 12 -> drag */
	CHECK(vp42_is_drag(100.0, 200.0, 108.0, 208.0) == 0); /* hypot(8,8)=11.31 <= 12 -> tap */
	CHECK(vp42_is_drag(NAN, 0.0, 0.0, 0.0) == 1);
	CHECK(vp42_is_drag(0.0, 0.0, INFINITY, 0.0) == 1);

	/* Full touch tracker lifecycle */
	struct vp42_touch_tracker tr;
	memset(&tr, 0, sizeof(tr));

	/* 1. Clean tap (small jitter <= 12 pt) -> ACCEPTED */
	vp42_touch_began(&tr, 0xA001u, 150.0, 320.0, 1000);
	vp42_touch_moved(&tr, 0xA001u, 153.0, 324.0); /* 5 pt */
	CHECK(vp42_touch_ended_is_tap(&tr, 0xA001u, 154.0, 323.0, 1080) == 1);
	/* Replaying Ended for same touch without a new Began -> REJECTED */
	CHECK(vp42_touch_ended_is_tap(&tr, 0xA001u, 154.0, 323.0, 1090) == 0);

	/* 2. Vertical scroll drag (30 pt) -> REJECTED */
	vp42_touch_began(&tr, 0xA002u, 150.0, 320.0, 2000);
	vp42_touch_moved(&tr, 0xA002u, 150.0, 290.0);
	CHECK(vp42_touch_ended_is_tap(&tr, 0xA002u, 150.0, 285.0, 2120) == 0);

	/* 3. Drag out (> 12 pt) and back to start point -> STILL REJECTED (latched!) */
	vp42_touch_began(&tr, 0xA003u, 150.0, 320.0, 3000);
	vp42_touch_moved(&tr, 0xA003u, 150.0, 345.0); /* 25 pt away */
	vp42_touch_moved(&tr, 0xA003u, 150.0, 320.0); /* back to start */
	CHECK(vp42_touch_ended_is_tap(&tr, 0xA003u, 150.0, 320.0, 3150) == 0);

	/* 4. Cancelled touch -> REJECTED */
	vp42_touch_began(&tr, 0xA004u, 150.0, 320.0, 4000);
	vp42_touch_cancelled(&tr, 0xA004u);
	CHECK(vp42_touch_ended_is_tap(&tr, 0xA004u, 150.0, 320.0, 4050) == 0);

	/* 5. Long press (> 2500 ms) -> REJECTED */
	vp42_touch_began(&tr, 0xA005u, 150.0, 320.0, 5000);
	CHECK(vp42_touch_ended_is_tap(&tr, 0xA005u, 150.0, 320.0, 8000) == 0);

	/* 6. Unmatched touchEnded (never saw Began) -> REJECTED */
	CHECK(vp42_touch_ended_is_tap(&tr, 0xDEADu, 100.0, 100.0, 9000) == 0);

	/* Context guard: strictly requires top_is_general && !top_is_about */
	CHECK(vp42_context_allows_about_tap(1, 0) == 1);
	CHECK(vp42_context_allows_about_tap(1, 1) == 0);
	CHECK(vp42_context_allows_about_tap(0, 0) == 0);
	CHECK(vp42_context_allows_about_tap(0, 1) == 0);
}

/* =========================================================================
 * Edge Case 3: Deep 20-hop SwiftUI row matching + pure SwiftUI row bounds
 * ========================================================================= */

struct sim_node {
	const char *cls;
	double      w;
	double      h;
	const char *strings[4];
	size_t      n_strings;
	int         parent_idx; /* -1 = root */
};

/* Mirrors vp42_find_about_row_ancestor() on a simulated SwiftUI view chain */
static int
sim_find_about_row(const struct sim_node *nodes, int start_idx, struct vp42_text_scan *out)
{
	vp42_text_scan_init(out);

	/* Pass 1: explicit cell class within 24 hops */
	int cur = start_idx;
	for (int hop = 0; cur >= 0 && hop < VP42_SUPERVIEW_MAX_HOPS; hop++) {
		if (vp42_class_is_row_stop_container(nodes[cur].cls)) break;
		if (vp42_class_is_cell_like(nodes[cur].cls)) {
			struct vp42_text_scan sc;
			vp42_text_scan_init(&sc);
			for (size_t i = 0; i < nodes[cur].n_strings; i++) {
				vp42_text_scan_feed(&sc, nodes[cur].strings[i]);
			}
			*out = sc;
			return sc.matched_about ? cur : -1;
		}
		cur = nodes[cur].parent_idx;
	}

	/* Pass 2: pure SwiftUI row bounds (28..120 x >= 180) within 24 hops */
	cur = start_idx;
	int inner_idx = -1;
	double inner_w = 0.0, inner_h = 0.0;
	size_t inner_strings = 0u;
	for (int hop = 0; cur >= 0 && hop < VP42_SUPERVIEW_MAX_HOPS; hop++) {
		if (vp42_class_is_row_stop_container(nodes[cur].cls)) break;
		if (vp42_bounds_is_settings_row(nodes[cur].w, nodes[cur].h)) {
			if (inner_idx < 0) {
				struct vp42_text_scan sc;
				vp42_text_scan_init(&sc);
				for (size_t i = 0; i < nodes[cur].n_strings; i++) {
					vp42_text_scan_feed(&sc, nodes[cur].strings[i]);
				}
				*out = sc;
				if (sc.matched_about) return cur;
				inner_idx = cur;
				inner_w = nodes[cur].w;
				inner_h = nodes[cur].h;
				inner_strings = sc.total_strings;
			} else if (vp42_row_step_up_allowed(inner_strings, inner_w, inner_h,
			    nodes[cur].w, nodes[cur].h)) {
				struct vp42_text_scan sc;
				vp42_text_scan_init(&sc);
				for (size_t i = 0; i < nodes[cur].n_strings; i++) {
					vp42_text_scan_feed(&sc, nodes[cur].strings[i]);
				}
				*out = sc;
				if (sc.matched_about) return cur;
				inner_w = nodes[cur].w;
				inner_h = nodes[cur].h;
				inner_strings = sc.total_strings;
			} else {
				break;
			}
		}
		cur = nodes[cur].parent_idx;
	}
	return -1;
}

static void
test_edge3_deep_20hop_and_pure_swiftui_rows(void)
{
	/* Bounds checks */
	CHECK(vp42_bounds_is_settings_row(360.0, 44.0) == 1);
	CHECK(vp42_bounds_is_settings_row(180.0, 28.0) == 1);
	CHECK(vp42_bounds_is_settings_row(393.0, 120.0) == 1);
	CHECK(vp42_bounds_is_settings_row(179.9, 44.0) == 0); /* too narrow (icon/badge) */
	CHECK(vp42_bounds_is_settings_row(360.0, 27.9) == 0); /* too short */
	CHECK(vp42_bounds_is_settings_row(360.0, 120.1) == 0); /* too tall (section/table) */
	CHECK(vp42_bounds_is_settings_row(NAN, 44.0) == 0);

	/* Cell & stop container classifiers */
	CHECK(vp42_class_is_cell_like("SwiftUI.ListCoreCellHost") == 1);
	CHECK(vp42_class_is_cell_like("UICollectionViewListCell") == 1);
	CHECK(vp42_class_is_cell_like("_UIHostingView") == 0);
	CHECK(vp42_class_is_row_stop_container("SwiftUI.UpdateCoalescingCollectionView") == 1);
	CHECK(vp42_class_is_row_stop_container("UIScrollView") == 1);
	CHECK(vp42_class_is_row_stop_container("SwiftUI.ListCoreCellHost") == 0);

	/* Scenario A: Deep 20-hop chain (> old 12-hop cap!) inside pure SwiftUI _UIHostingView row */
	struct sim_node deep_chain[22];
	memset(deep_chain, 0, sizeof(deep_chain));
	/* Node 0 = leaf touched icon (24x24), nodes 1..19 = nested SwiftUI wrappers,
	 * node 20 = pure SwiftUI row container (360x48, NOT inheriting from UI*Cell!),
	 * node 21 = UpdateCoalescingCollectionView (393x800). */
	for (int i = 0; i < 20; i++) {
		deep_chain[i].cls = "_TtCV7SwiftUI14DisplayListView";
		deep_chain[i].w = 24.0;
		deep_chain[i].h = 24.0;
		deep_chain[i].parent_idx = i + 1;
	}
	deep_chain[20].cls = "_TtC7SwiftUI14_UIHostingView";
	deep_chain[20].w = 361.0;
	deep_chain[20].h = 48.0;
	deep_chain[20].strings[0] = "Info";
	deep_chain[20].strings[1] = "About";
	deep_chain[20].n_strings = 2;
	deep_chain[20].parent_idx = 21;

	deep_chain[21].cls = "SwiftUI.UpdateCoalescingCollectionView";
	deep_chain[21].w = 393.0;
	deep_chain[21].h = 800.0;
	deep_chain[21].parent_idx = -1;

	struct vp42_text_scan sc;
	int hit = sim_find_about_row(deep_chain, 0, &sc);
	CHECK(hit == 20); /* Found at hop 20 (would have FAILED under f41's 12-hop cap!) */
	CHECK(sc.matched_about == 1);
	CHECK_STR(sc.matched_text, "About");

	/* Scenario B: Deep 20-hop chain inside SwiftUI.ListCoreCellHost (Russian) */
	deep_chain[20].cls = "SwiftUI.ListCoreCellHost";
	deep_chain[20].strings[0] = "Info";
	deep_chain[20].strings[1] = "\xD0\x9E\xD0\xB1 \xD1\x8D\xD1\x82\xD0\xBE\xD0\xBC \xD1\x83\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD1\x81\xD1\x82\xD0\xB2\xD0\xB5";
	hit = sim_find_about_row(deep_chain, 0, &sc);
	CHECK(hit == 20);
	CHECK(sc.matched_about == 1);

	/* Scenario C: Tapping "Software Update" (360x44) inside a 2-row section wrapper (360x88)
	 * that also contains "About" MUST NOT bleed into the 88 pt section wrapper! */
	struct sim_node sec_bleed[3];
	memset(sec_bleed, 0, sizeof(sec_bleed));
	sec_bleed[0].cls = "_UIHostingView";
	sec_bleed[0].w = 360.0;
	sec_bleed[0].h = 44.0;
	sec_bleed[0].strings[0] = "Software Update";
	sec_bleed[0].n_strings = 1;
	sec_bleed[0].parent_idx = 1;

	sec_bleed[1].cls = "_UIHostingView"; /* 2-row section container: 88 pt <= 120 pt! */
	sec_bleed[1].w = 360.0;
	sec_bleed[1].h = 88.0;
	sec_bleed[1].strings[0] = "About";
	sec_bleed[1].strings[1] = "Software Update";
	sec_bleed[1].n_strings = 2;
	sec_bleed[1].parent_idx = 2;

	sec_bleed[2].cls = "UIScrollView";
	sec_bleed[2].w = 393.0;
	sec_bleed[2].h = 800.0;
	sec_bleed[2].parent_idx = -1;

	hit = sim_find_about_row(sec_bleed, 0, &sc);
	CHECK(hit == -1);
	CHECK(sc.matched_about == 0);

	/* Scenario D: Tapping an inner sub-width HStack (200x32 "Info") inside single row (360x48 "About") */
	struct sim_node hslice[2];
	memset(hslice, 0, sizeof(hslice));
	hslice[0].cls = "_UIHostingView";
	hslice[0].w = 200.0;
	hslice[0].h = 32.0;
	hslice[0].strings[0] = "Info";
	hslice[0].n_strings = 1;
	hslice[0].parent_idx = 1;

	hslice[1].cls = "_UIHostingView";
	hslice[1].w = 360.0;
	hslice[1].h = 48.0;
	hslice[1].strings[0] = "Info";
	hslice[1].strings[1] = "About";
	hslice[1].n_strings = 2;
	hslice[1].parent_idx = -1;

	hit = sim_find_about_row(hslice, 0, &sc);
	CHECK(hit == 1);
	CHECK(sc.matched_about == 1);
}

/* =========================================================================
 * Edge Case 4: Owning UINavigationController scoring (UISplitViewController)
 * ========================================================================= */

static void
test_edge4_split_view_nav_scoring(void)
{
	/* With hintView present: wrong column (contains_hint=0) MUST score 0 even if deeper/general! */
	unsigned wrong_col = vp42_score_nav_candidate(1, 0, 1, 0, 5, 1);
	unsigned right_col = vp42_score_nav_candidate(1, 1, 1, 0, 2, 1);
	CHECK(wrong_col == 0u);
	CHECK(right_col > 1000u);

	/* Without hintView (e.g. openURL): prefers General nav in key window over non-General */
	unsigned s_other = vp42_score_nav_candidate(0, 0, 0, 0, 2, 1);
	unsigned s_gen = vp42_score_nav_candidate(0, 0, 1, 0, 2, 1);
	CHECK(s_gen > s_other);
}

/* =========================================================================
 * Edge Case 5: Dual async PSGAboutController recheck (450 ms + 900 ms)
 * ========================================================================= */

static void
test_edge5_dual_recheck_450_900(void)
{
	CHECK(VP42_RECHECK1_MS == 450);
	CHECK(VP42_RECHECK2_MS == 900);
	CHECK(VP42_RECHECK2_DELTA_MS == 450);

	/* 1. Empty SwiftUI NavigationStackHostingController under General at 450 ms -> NATIVE_FIRST */
	struct vp42_observation o;
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_hosting = 1;
	o.parent_is_general = 1;
	o.depth_after = 3;
	o.vc_stage = VP42_STAGE_NONE;
	o.table_rows = 0;
	o.non_empty_labels = 1; /* title only -> insufficient */
	CHECK(vp42_push_decide(&o) == VP42_ACT_WATCH);
	CHECK(vp42_recheck_decide(&o) == VP42_ACT_NATIVE_FIRST);

	/* 2. PSGAboutController pushed (STAGE_NATIVE_WAIT1) and still empty at 450 ms
	 *    -> MUST return VP42_ACT_WAIT_SECOND_RECHECK (wait until 900 ms total!) */
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_about_class = 1;
	o.depth_after = 3;
	o.vc_stage = VP42_STAGE_NATIVE_WAIT1;
	o.table_rows = 0;
	o.non_empty_labels = 1;
	CHECK(vp42_recheck_decide(&o) == VP42_ACT_WAIT_SECOND_RECHECK);

	/* 3a. If PSGAboutController finishes loading by 900 ms (>= 5 rows) -> LEAVE (keep native!) */
	o.vc_stage = VP42_STAGE_NATIVE_WAIT2;
	o.table_rows = 12;
	CHECK(vp42_recheck_decide(&o) == VP42_ACT_LEAVE);

	/* 3b. If PSGAboutController is STILL empty at 900 ms -> POPULATE (3-section VayuAboutViewController) */
	o.table_rows = 2;
	o.non_empty_labels = 4;
	CHECK(vp42_recheck_decide(&o) == VP42_ACT_POPULATE);

	/* 4. Once VayuAboutViewController is visible (STAGE_POPULATED) -> ALWAYS LEAVE */
	o.vc_stage = VP42_STAGE_POPULATED;
	o.table_rows = 0;
	CHECK(vp42_recheck_decide(&o) == VP42_ACT_LEAVE);
	CHECK(vp42_push_decide(&o) == VP42_ACT_LEAVE);

	/* General at depth 2 with title="General" MUST NEVER be touched */
	memset(&o, 0, sizeof(o));
	o.native_push_on = 1;
	o.is_hosting = 1;
	o.title_is_other_nonempty = 1;
	o.depth_after = 2;
	CHECK(vp42_push_decide(&o) == VP42_ACT_LEAVE);
	CHECK(vp42_recheck_decide(&o) == VP42_ACT_LEAVE);
}

/* =========================================================================
 * Edge Case 6: mg_patch=0 default + real statfs() formatting (ZERO lies!)
 * ========================================================================= */

static void
test_edge6_gate_mg_default_and_statfs_facts(void)
{
	/* Default OFF when readable and no opt-in */
	struct vp42_gate_state g = vp42_resolve_gate(0, "metal=4 vayu_island=1");
	CHECK(g.on == 0 && g.mg_patch == 0);

	/* Opt-in via vayu_prefs27_f42=1 -> mg_patch MUST STILL BE 0 by default! */
	g = vp42_resolve_gate(0, "metal=4 vayu_prefs27_f42=1");
	CHECK(g.on == 1 && g.about_fix == 1 && g.native_push == 1 && g.mg_patch == 0);

	/* Fail-open on EPERM -> mg_patch MUST STILL BE 0! */
	g = vp42_resolve_gate(-1, "");
	CHECK(g.on == 1 && g.about_fix == 1 && g.native_push == 1 && g.mg_patch == 0 && g.failed_open == 1);

	/* Explicit kill-switch overrides older flags */
	g = vp42_resolve_gate(0, "vayu_prefs27_f41=1 vayu_prefs27=1 vayu_prefs27_f42=0");
	CHECK(g.on == 0);

	/* Only explicit vayu_about27_mg_patch=1 arms mg_patch */
	g = vp42_resolve_gate(0, "vayu_prefs27_f42=1 vayu_about27_mg_patch=1");
	CHECK(g.on == 1 && g.mg_patch == 1);

	/* Real statfs() formatting: ZERO hardcoded "128 GB" lies when statfs fails! */
	char buf[64];
	CHECK(vp42_format_statfs_bytes(0, 128000000000ULL, 0, buf, sizeof(buf)) > 0);
	CHECK_STR(buf, "Unavailable");
	CHECK(vp42_format_statfs_bytes(0, 0ULL, 1, buf, sizeof(buf)) > 0);
	CHECK_STR(buf, VP42_UNAVAILABLE_RU);

	/* Real statfs() byte precision */
	CHECK(vp42_format_statfs_bytes(1, 256000000000ULL, 0, buf, sizeof(buf)) > 0);
	CHECK_STR(buf, "256 GB");
	CHECK(vp42_format_statfs_bytes(1, 119420000000ULL, 0, buf, sizeof(buf)) > 0);
	CHECK_STR(buf, "119.4 GB");
	CHECK(vp42_format_statfs_bytes(1, 842000000ULL, 0, buf, sizeof(buf)) > 0);
	CHECK_STR(buf, "842 MB");

	/* Real device / model / iOS fallbacks */
	CHECK_STR(vp42_device_name_fallback("iPhone", "localhost"), "POCO X3 Pro (vayu)");
	CHECK_STR(vp42_device_name_fallback("My POCO", "vayu"), "My POCO");
	CHECK_STR(vp42_model_name_fallback(NULL), "POCO X3 Pro (vayu)");
	CHECK_STR(vp42_model_number_fallback(NULL, "iPhone10,3", "D22AP"), "iPhone10,3");
	CHECK_STR(vp42_model_number_fallback(NULL, NULL, NULL), "iPhone10,3");
	CHECK_STR(vp42_serial_fallback(NULL, "REAL_SER", "REAL_UDID"), "REAL_SER");
	CHECK_STR(vp42_serial_fallback(NULL, NULL, "REAL_UDID"), "REAL_UDID");

	CHECK(vp42_format_ios_version("27.0.1", "24A446", buf, sizeof(buf)) > 0);
	CHECK_STR(buf, "27.0.1 (24A446)");
	CHECK(vp42_format_ios_version(NULL, NULL, buf, sizeof(buf)) > 0);
	CHECK_STR(buf, "27.0.1");

	/* Kernel formatting (real uname/sysctl, zero fake fallback if all NULL) */
	char kbuf[160];
	CHECK(vp42_format_kernel("26.0.0", "24A446", "Darwin xnu-12377.1.2~1/DEV", kbuf, sizeof(kbuf)) > 0);
	CHECK_STR(kbuf, "XNU 12377 (Darwin 26.0.0 / 24A446)");
	CHECK(vp42_format_kernel(NULL, NULL, NULL, kbuf, sizeof(kbuf)) == 0);

	/* ARM64e PAC-safe prologue decoder */
	uint32_t pac_fn[4] = { 0xD503237Fu, 0xA9BF7BFDu, 0x910003FDu, 0xAA0003F3u };
	struct vmg_prologue pro;
	const char *why = NULL;
	CHECK(vmg_decode(pac_fn, &pro, &why) && pro.pac == 1);
	uint32_t br[4];
	vmg_encode_branch(0x0000000104008000ULL, br);
	CHECK(vmg_is_patched(br));
	vmg_restore(&pro, br);
	CHECK(memcmp(br, pac_fn, sizeof(pac_fn)) == 0);
}

int
main(void)
{
	test_edge1_multi_string_scan();
	test_edge2_drag_and_context_guards();
	test_edge3_deep_20hop_and_pure_swiftui_rows();
	test_edge4_split_view_nav_scoring();
	test_edge5_dual_recheck_450_900();
	test_edge6_gate_mg_default_and_statfs_facts();

	printf("test_f42_05: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}
