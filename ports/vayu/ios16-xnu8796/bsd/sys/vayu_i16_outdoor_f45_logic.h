/*
 * vayu_i16_outdoor_f45_logic.h — Pure C11 state machines & validators for HakiOS iOS 16.5 (vayu / SM8150)
 * Track F45-10: Fixes for the 4 remaining outdoor daily-driver bugs identified by F45-06:
 *   1. net_test.m: fail-CLOSED kern.vayu_wifi_sta parsing + active stale configd Wi-Fi key scrubbing
 *   2. vayu_cell_data.c: enforce wda_dl_agg = 0 under vayu_cell_failover=1 (independent of vayu_f37)
 *   3. apphangd.m: native XPC class/selector discovery & ranked resolution for callstatecontroller
 *      (TUCallServicesInterface / TUCallCenter / CSDCallStateController / NSXPCInterface)
 *   4. i16 cmdline verification for vayu_en2_isolate=1 within strict +355 <= 3950 B budget
 *
 * Freestanding / XNU kernel / Objective-C userland / host test safe:
 *   - zero dynamic allocations, zero external I/O, zero secrets.
 *   - strictly opt-in behind existing explicit boot-args (default OFF = 0).
 */
#ifndef _VAYU_I16_OUTDOOR_F45_LOGIC_H_
#define _VAYU_I16_OUTDOOR_F45_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 0. Freestanding ASCII Helpers (no <ctype.h> / <string.h> dependency)
 * ============================================================================ */

static inline char
vayu_f45_tolower(char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c + ('a' - 'A'));
	}
	return c;
}

static inline size_t
vayu_f45_strlen(const char *s)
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
vayu_f45_streq(const char *a, const char *b)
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
vayu_f45_has_prefix(const char *s, const char *prefix)
{
	size_t i = 0U;

	if (s == NULL || prefix == NULL) {
		return false;
	}
	while (prefix[i] != '\0') {
		if (s[i] != prefix[i]) {
			return false;
		}
		i++;
	}
	return true;
}

static inline bool
vayu_f45_contains_ci(const char *haystack, const char *needle)
{
	size_t hlen, nlen;

	if (haystack == NULL || needle == NULL) {
		return false;
	}
	nlen = vayu_f45_strlen(needle);
	if (nlen == 0U) {
		return true;
	}
	hlen = vayu_f45_strlen(haystack);
	if (nlen > hlen) {
		return false;
	}
	for (size_t i = 0U; i + nlen <= hlen; i++) {
		bool ok = true;
		for (size_t j = 0U; j < nlen; j++) {
			if (vayu_f45_tolower(haystack[i + j]) != vayu_f45_tolower(needle[j])) {
				ok = false;
				break;
			}
		}
		if (ok) {
			return true;
		}
	}
	return false;
}

static inline bool
vayu_f45_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static inline bool
vayu_f45_is_kv_delim(char c)
{
	return c == '\0' || vayu_f45_is_space(c) || c == ',' || c == ';' || c == ')';
}

/* ============================================================================
 * 1. Wi-Fi STA Fail-CLOSED Parser & Stale configd Scrubbing FSM (net_test.m)
 * ============================================================================ */

#define VAYU_F45_WIFI_SCRUB_DEBOUNCE_TICKS  2U
#define VAYU_F45_WIFI_SCRUB_COOLDOWN_TICKS  5U

/*
 * Parses kern.vayu_wifi_sta sysctl output with strict FAIL-CLOSED semantics:
 *   - Any sysctl error (sysctl_rc != 0), NULL buffer, or empty output returns false!
 *   - Requires exact token "state=4" bounded by delimiters (never matches "state=40"
 *     or "xstate=4").
 */
static inline bool
vayu_f45_wifi_sta_linked_from_sysctl(int sysctl_rc, const char *buf, size_t len)
{
	static const char kTok[] = "state=4";
	const size_t kLen = 7U;

	if (sysctl_rc != 0 || buf == NULL || len < kLen) {
		return false;
	}
	for (size_t i = 0U; i + kLen <= len; i++) {
		if (buf[i] == '\0') {
			break;
		}
		if (i > 0U && !vayu_f45_is_kv_delim(buf[i - 1U]) && buf[i - 1U] != '(') {
			continue;
		}
		bool match = true;
		for (size_t j = 0U; j < kLen; j++) {
			if (buf[i + j] != kTok[j]) {
				match = false;
				break;
			}
		}
		if (match) {
			char after = (i + kLen < len) ? buf[i + kLen] : '\0';
			if (vayu_f45_is_kv_delim(after)) {
				return true;
			}
		}
	}
	return false;
}

/*
 * Guard for SCDynamicStore service key scrubbing: returns true ONLY when the service
 * belongs to Wi-Fi interface "en0" and is NOT the cellular service UUID.
 */
static inline bool
vayu_f45_service_is_en0_wifi(const char *svc_uuid, const char *cell_svc_uuid,
    const char *if_name)
{
	if (svc_uuid == NULL || svc_uuid[0] == '\0' || if_name == NULL) {
		return false;
	}
	if (cell_svc_uuid != NULL && vayu_f45_streq(svc_uuid, cell_svc_uuid)) {
		return false;
	}
	return vayu_f45_streq(if_name, "en0");
}

struct vayu_f45_wifi_scrub_state {
	bool prev_sta_linked;
	uint32_t unlinked_stale_ticks;
	uint32_t scrub_cooldown_ticks;
	uint32_t total_scrubs;
};

struct vayu_f45_wifi_scrub_actions {
	bool scrub_now;
	bool link_drop_edge;
	bool set_en0_link_inactive;
	bool remove_en0_ipv4;
	bool remove_wifi_svc_ipv4_dns;
	bool demote_wifi_rank_fallback;
	bool force_cell_republish;
};

static inline void
vayu_f45_wifi_scrub_state_init(struct vayu_f45_wifi_scrub_state *st)
{
	if (st == NULL) {
		return;
	}
	st->prev_sta_linked = false;
	st->unlinked_stale_ticks = 0U;
	st->scrub_cooldown_ticks = 0U;
	st->total_scrubs = 0U;
}

/*
 * Evaluates whether net_test.m should actively scrub stale Wi-Fi configd keys so iOS 16.5
 * immediately drops the fake Wi-Fi status icon outdoors and promotes pdp_ip0:
 *   - Strictly opt-in (failover_en == false -> no-op).
 *   - Never scrubs while wifi_sta_linked == true.
 *   - Scrubs with 0-tick latency on the true -> false link-drop edge if any stale configd
 *     Wi-Fi state remains (en0/Link Active, en0/IPv4, or Service/<wifi>/IPv4|DNS).
 *   - Scrubs after VAYU_F45_WIFI_SCRUB_DEBOUNCE_TICKS (2 s) if stale keys persist while
 *     already unlinked, rate-limited by VAYU_F45_WIFI_SCRUB_COOLDOWN_TICKS (5 s).
 */
static inline struct vayu_f45_wifi_scrub_actions
vayu_f45_wifi_configd_scrub_step(bool failover_en,
    struct vayu_f45_wifi_scrub_state *st,
    bool wifi_sta_linked, bool en0_link_active, bool en0_has_ip,
    bool wifi_svc_has_stale_state)
{
	struct vayu_f45_wifi_scrub_actions act = { 0 };
	bool dropped_edge;
	bool has_stale;

	if (!failover_en || st == NULL) {
		return act;
	}
	if (wifi_sta_linked) {
		st->prev_sta_linked = true;
		st->unlinked_stale_ticks = 0U;
		st->scrub_cooldown_ticks = 0U;
		return act;
	}

	dropped_edge = st->prev_sta_linked;
	st->prev_sta_linked = false;
	has_stale = en0_link_active || en0_has_ip || wifi_svc_has_stale_state;

	if (!has_stale) {
		st->unlinked_stale_ticks = 0U;
		if (st->scrub_cooldown_ticks > 0U) {
			st->scrub_cooldown_ticks--;
		}
		return act;
	}

	if (st->unlinked_stale_ticks < 1000U) {
		st->unlinked_stale_ticks++;
	}

	if (dropped_edge ||
	    (st->unlinked_stale_ticks >= VAYU_F45_WIFI_SCRUB_DEBOUNCE_TICKS &&
	     st->scrub_cooldown_ticks == 0U)) {
		act.scrub_now = true;
		act.link_drop_edge = dropped_edge;
		act.set_en0_link_inactive = en0_link_active || dropped_edge;
		act.remove_en0_ipv4 = en0_has_ip;
		act.remove_wifi_svc_ipv4_dns = wifi_svc_has_stale_state;
		act.demote_wifi_rank_fallback = wifi_svc_has_stale_state;
		act.force_cell_republish = true;
		st->scrub_cooldown_ticks = VAYU_F45_WIFI_SCRUB_COOLDOWN_TICKS;
		st->total_scrubs++;
	} else if (st->scrub_cooldown_ticks > 0U) {
		st->scrub_cooldown_ticks--;
	}

	return act;
}

/* ============================================================================
 * 2. vayu_cell_data WDA DL Aggregation Resolution (vayu_cell_failover=1)
 * ============================================================================ */

#define VAYU_F45_WDA_AGG_MAX  0x11U

struct vayu_f45_wda_cfg {
	uint32_t wda_dl_agg;
	uint32_t wda_dl_datagrams;
	uint32_t wda_dl_size;
	uint32_t cell_lte_fix;
};

/*
 * Resolves WDA DL aggregation parameters in vayu_cell_data.c.
 * Fixes the F41-04 bug where vayu_cell_failover=1 failed to set data.wda_dl_agg = 0
 * directly (relying on vayu_f37=1 or cell_lte_fix != 0).
 * Precedence:
 *   1. Default OFF: base_agg (VAYU_CELL_QMAP=5), base_datagrams (16), base_size (0x3800), lte_fix=0.
 *   2. vayu_f37 != 0 || vayu_cell_failover != 0 -> wda_dl_agg = 0.
 *   3. vayu_f38 != 0 || vayu_cell_failover != 0 -> cell_lte_fix = 1 (overridable by explicit vayu_lte_fix).
 *   4. cell_lte_fix != 0 -> wda_dl_agg = 0, and sets 1 x size_fix_val unless explicitly overridden.
 *   5. Explicit vayu_cell_wda_dl_agg=N (N <= 0x11) always has final override precedence.
 */
static inline struct vayu_f45_wda_cfg
vayu_f45_resolve_wda_dl_cfg(uint32_t base_agg, uint32_t base_datagrams,
    uint32_t base_size, uint32_t size_fix_val,
    uint32_t vayu_f37, uint32_t vayu_f38, uint32_t vayu_cell_failover,
    bool has_lte_fix, uint32_t lte_fix_val,
    bool has_dl_datagrams, bool has_dl_size,
    bool has_dl_agg, uint32_t dl_agg_val)
{
	struct vayu_f45_wda_cfg cfg;

	cfg.wda_dl_agg = base_agg;
	cfg.wda_dl_datagrams = base_datagrams;
	cfg.wda_dl_size = base_size;
	cfg.cell_lte_fix = 0U;

	if (vayu_f37 != 0U || vayu_cell_failover != 0U) {
		cfg.wda_dl_agg = 0U;
	}
	if (vayu_f38 != 0U || vayu_cell_failover != 0U) {
		cfg.cell_lte_fix = 1U;
	}
	if (has_lte_fix) {
		cfg.cell_lte_fix = lte_fix_val;
	}
	if (cfg.cell_lte_fix != 0U) {
		cfg.wda_dl_agg = 0U;
		if (!has_dl_datagrams) {
			cfg.wda_dl_datagrams = 1U;
		}
		if (!has_dl_size) {
			cfg.wda_dl_size = size_fix_val;
		}
	}
	if (has_dl_agg && dl_agg_val <= VAYU_F45_WDA_AGG_MAX) {
		cfg.wda_dl_agg = dl_agg_val;
	}
	return cfg;
}

/* ============================================================================
 * 3. apphangd.m Native XPC Interface Discovery & Ranking (callstatecontroller)
 * ============================================================================ */

enum vayu_f45_xpc_side {
	VAYU_F45_XPC_SIDE_NONE    = 0,
	VAYU_F45_XPC_SIDE_SERVER  = 1,
	VAYU_F45_XPC_SIDE_CLIENT  = 2,
	VAYU_F45_XPC_SIDE_UNKNOWN = 3,
};

/*
 * Returns true for safe candidate ObjC classes to scan for 0-arg +*Interface builders:
 *   - NSXPCInterface (categories installed by TelephonyUtilities / CallServices / CallKit)
 *   - Classes prefixed TU*, CSD*, CX* (TUCallCenter, TUCallServicesInterface,
 *     CSDCallStateController, CSDCallCenter, CXCallController, etc.)
 *   - Any class residing in a TelephonyUtilities, CallServices, or CallKit image.
 */
static inline bool
vayu_f45_xpc_class_candidate(const char *class_name, const char *image_name,
    bool is_nsxpc_interface)
{
	if (is_nsxpc_interface) {
		return true;
	}
	if (class_name != NULL && class_name[0] != '\0') {
		if (vayu_f45_has_prefix(class_name, "TU") ||
		    vayu_f45_has_prefix(class_name, "CSD") ||
		    vayu_f45_has_prefix(class_name, "CX")) {
			return true;
		}
	}
	if (image_name != NULL && image_name[0] != '\0') {
		if (vayu_f45_contains_ci(image_name, "TelephonyUtilities") ||
		    vayu_f45_contains_ci(image_name, "CallServices") ||
		    vayu_f45_contains_ci(image_name, "CallKit")) {
			return true;
		}
	}
	return false;
}

static inline bool
vayu_f45_xpc_selector_is_telephony_nsxpc(const char *sel_name)
{
	if (sel_name == NULL || sel_name[0] == '\0') {
		return false;
	}
	return vayu_f45_contains_ci(sel_name, "tu_") ||
	    vayu_f45_contains_ci(sel_name, "csd_") ||
	    vayu_f45_contains_ci(sel_name, "cx_") ||
	    vayu_f45_contains_ci(sel_name, "callservices") ||
	    vayu_f45_contains_ci(sel_name, "callcenter") ||
	    vayu_f45_contains_ci(sel_name, "callstate") ||
	    vayu_f45_contains_ci(sel_name, "callcapabilities") ||
	    vayu_f45_contains_ci(sel_name, "callprovider") ||
	    vayu_f45_contains_ci(sel_name, "callhistory") ||
	    vayu_f45_contains_ci(sel_name, "conversationmanager") ||
	    vayu_f45_contains_ci(sel_name, "momentscontroller") ||
	    vayu_f45_contains_ci(sel_name, "reportingcontroller") ||
	    vayu_f45_contains_ci(sel_name, "neighborhood") ||
	    vayu_f45_contains_ci(sel_name, "conduit") ||
	    vayu_f45_contains_ci(sel_name, "telephony");
}

/*
 * Classifies a 0-arg Objective-C class selector as a telephony/XPC interface builder.
 * Case-insensitive matching ensures lowercase variants like serverInterface,
 * clientInterface, daemonDelegateInterface, callStateControllerServerXPCInterface,
 * and tu_callServicesServerXPCInterface are never missed.
 */
static inline enum vayu_f45_xpc_side
vayu_f45_xpc_selector_side(const char *sel_name)
{
	bool looks_like_builder;

	if (sel_name == NULL || sel_name[0] == '\0') {
		return VAYU_F45_XPC_SIDE_NONE;
	}
	/* Must be a 0-arg selector (no ':') */
	for (size_t i = 0U; sel_name[i] != '\0'; i++) {
		if (sel_name[i] == ':') {
			return VAYU_F45_XPC_SIDE_NONE;
		}
	}
	if (!vayu_f45_contains_ci(sel_name, "interface")) {
		return VAYU_F45_XPC_SIDE_NONE;
	}
	/* Reject non-builder / lifecycle / generic methods */
	if (vayu_f45_has_prefix(sel_name, "init") ||
	    vayu_f45_has_prefix(sel_name, "set") ||
	    vayu_f45_has_prefix(sel_name, "_set") ||
	    vayu_f45_streq(sel_name, "interface")) {
		return VAYU_F45_XPC_SIDE_NONE;
	}

	looks_like_builder =
	    vayu_f45_contains_ci(sel_name, "xpcinterface") ||
	    vayu_f45_contains_ci(sel_name, "xpc") ||
	    vayu_f45_contains_ci(sel_name, "server") ||
	    vayu_f45_contains_ci(sel_name, "client") ||
	    vayu_f45_contains_ci(sel_name, "daemon") ||
	    vayu_f45_contains_ci(sel_name, "delegate") ||
	    vayu_f45_contains_ci(sel_name, "observer") ||
	    vayu_f45_xpc_selector_is_telephony_nsxpc(sel_name);

	if (!looks_like_builder) {
		return VAYU_F45_XPC_SIDE_NONE;
	}

	/* Apple TelephonyUtilities convention:
	 *   daemonObserver* / *Observer* / *Client* -> CLIENT side
	 *   daemonDelegate* / *Server* / *Daemon*   -> SERVER side
	 * NOTE: Check "observer" BEFORE "server" because "observer" contains "server"! */
	if (vayu_f45_contains_ci(sel_name, "daemonobserver") ||
	    vayu_f45_contains_ci(sel_name, "observer") ||
	    vayu_f45_contains_ci(sel_name, "client")) {
		return VAYU_F45_XPC_SIDE_CLIENT;
	}
	if (vayu_f45_contains_ci(sel_name, "server") ||
	    vayu_f45_contains_ci(sel_name, "daemondelegate") ||
	    vayu_f45_contains_ci(sel_name, "daemonxpcinterface") ||
	    vayu_f45_contains_ci(sel_name, "daemoninterface")) {
		return VAYU_F45_XPC_SIDE_SERVER;
	}
	return VAYU_F45_XPC_SIDE_UNKNOWN;
}

static inline enum vayu_f45_xpc_side
vayu_f45_xpc_protocol_side(const char *proto_name)
{
	if (proto_name == NULL || proto_name[0] == '\0') {
		return VAYU_F45_XPC_SIDE_UNKNOWN;
	}
	/* Check "observer"/"client" before "server" because "observer" contains "server"! */
	if (vayu_f45_contains_ci(proto_name, "observer") ||
	    vayu_f45_contains_ci(proto_name, "client")) {
		return VAYU_F45_XPC_SIDE_CLIENT;
	}
	if (vayu_f45_contains_ci(proto_name, "server") ||
	    vayu_f45_contains_ci(proto_name, "daemondelegate") ||
	    vayu_f45_contains_ci(proto_name, "actions")) {
		return VAYU_F45_XPC_SIDE_SERVER;
	}
	return VAYU_F45_XPC_SIDE_UNKNOWN;
}

static inline bool
vayu_f45_xpc_is_callstate_wanted(const char *wanted_proto, const char *fallback_proto)
{
	return (wanted_proto != NULL &&
	        (vayu_f45_contains_ci(wanted_proto, "TUCallServicesXPC") ||
	         vayu_f45_contains_ci(wanted_proto, "TUCallCenterXPC") ||
	         vayu_f45_contains_ci(wanted_proto, "CSDCallStateController"))) ||
	    (fallback_proto != NULL &&
	     (vayu_f45_contains_ci(fallback_proto, "TUCallCenterXPC") ||
	      vayu_f45_contains_ci(fallback_proto, "CSDCallStateController")));
}

static inline bool
vayu_f45_xpc_is_callstate_candidate(const char *cand_class, const char *cand_sel,
    const char *cand_proto)
{
	return (cand_class != NULL &&
	        (vayu_f45_contains_ci(cand_class, "TUCallServices") ||
	         vayu_f45_contains_ci(cand_class, "TUCallCenter") ||
	         vayu_f45_contains_ci(cand_class, "CSDCallStateController") ||
	         vayu_f45_contains_ci(cand_class, "CSDCallCenter"))) ||
	    (cand_proto != NULL &&
	     (vayu_f45_contains_ci(cand_proto, "TUCallServices") ||
	      vayu_f45_contains_ci(cand_proto, "TUCallCenter") ||
	      vayu_f45_contains_ci(cand_proto, "CallStateController"))) ||
	    (cand_sel != NULL &&
	     (vayu_f45_contains_ci(cand_sel, "callservices") ||
	      vayu_f45_contains_ci(cand_sel, "callcenter") ||
	      vayu_f45_contains_ci(cand_sel, "callstate")));
}

/*
 * Ranks a discovered NSXPCInterface candidate for a requested protocol & XPC side.
 * Returns 0 to reject, or a positive score (higher is strictly better):
 *   - Never cross-wires a CLIENT candidate onto SERVER or vice versa.
 *   - Exact protocol match (1000) > conforms-to-wanted (850) > exact fallback (750)
 *     > conforms-to-fallback (700) > callstatecontroller family match (650)
 *     > wanted-conforms-to-cand (500).
 *   - Small deterministic tie-breakers (+20/+10/+5) prefer TUCallServicesInterface,
 *     TUCallCenter, and CSDCallStateController builders.
 */
static inline int
vayu_f45_xpc_rank_candidate(const char *wanted_proto, const char *fallback_proto,
    enum vayu_f45_xpc_side wanted_side,
    const char *cand_class, const char *cand_sel, const char *cand_proto,
    bool cand_conforms_to_wanted, bool cand_conforms_to_fallback,
    bool wanted_conforms_to_cand)
{
	enum vayu_f45_xpc_side proto_side;
	enum vayu_f45_xpc_side sel_side;
	enum vayu_f45_xpc_side eff_side;
	int score = 0;

	if (wanted_proto == NULL || wanted_proto[0] == '\0' ||
	    cand_proto == NULL || cand_proto[0] == '\0') {
		return 0;
	}
	if (wanted_side != VAYU_F45_XPC_SIDE_SERVER &&
	    wanted_side != VAYU_F45_XPC_SIDE_CLIENT) {
		return 0;
	}

	proto_side = vayu_f45_xpc_protocol_side(cand_proto);
	sel_side = vayu_f45_xpc_selector_side(cand_sel);
	eff_side = (proto_side == VAYU_F45_XPC_SIDE_SERVER ||
	            proto_side == VAYU_F45_XPC_SIDE_CLIENT) ? proto_side : sel_side;

	/* Strict side non-confusion guard */
	if (eff_side == VAYU_F45_XPC_SIDE_SERVER && wanted_side == VAYU_F45_XPC_SIDE_CLIENT) {
		return 0;
	}
	if (eff_side == VAYU_F45_XPC_SIDE_CLIENT && wanted_side == VAYU_F45_XPC_SIDE_SERVER) {
		return 0;
	}

	if (vayu_f45_streq(cand_proto, wanted_proto)) {
		score = 1000;
	} else if (cand_conforms_to_wanted) {
		score = 850;
	} else if (fallback_proto != NULL && fallback_proto[0] != '\0' &&
	    vayu_f45_streq(cand_proto, fallback_proto)) {
		score = 750;
	} else if (cand_conforms_to_fallback) {
		score = 700;
	} else if (vayu_f45_xpc_is_callstate_wanted(wanted_proto, fallback_proto) &&
	    vayu_f45_xpc_is_callstate_candidate(cand_class, cand_sel, cand_proto) &&
	    eff_side == wanted_side) {
		score = 650;
	} else if (wanted_conforms_to_cand && eff_side == wanted_side) {
		score = 500;
	} else {
		return 0;
	}

	/* Deterministic tie-breakers (never jump tiers) */
	if (cand_class != NULL &&
	    (vayu_f45_streq(cand_class, "TUCallServicesInterface") ||
	     vayu_f45_streq(cand_class, "TUCallCenter") ||
	     vayu_f45_streq(cand_class, "CSDCallStateController") ||
	     vayu_f45_streq(cand_class, "CSDCallCenter"))) {
		score += 20;
	}
	if (cand_sel != NULL &&
	    (vayu_f45_contains_ci(cand_sel, "callservices") ||
	     vayu_f45_contains_ci(cand_sel, "callcenter") ||
	     vayu_f45_contains_ci(cand_sel, "callstate"))) {
		score += 10;
	}
	if (sel_side == wanted_side) {
		score += 5;
	}
	return score;
}

/*
 * Expanded NSSecureCoding fallback whitelist prefix check for telephony_classes().
 * Only classes that ALSO pass [cls conformsToProtocol:@protocol(NSSecureCoding)]
 * are admitted in apphangd.m.
 */
static inline bool
vayu_f45_xpc_secure_class_allowed(const char *class_name)
{
	if (class_name == NULL || class_name[0] == '\0') {
		return false;
	}
	return vayu_f45_has_prefix(class_name, "TU") ||
	    vayu_f45_has_prefix(class_name, "CSD") ||
	    vayu_f45_has_prefix(class_name, "CX") ||
	    vayu_f45_has_prefix(class_name, "CN") ||
	    vayu_f45_has_prefix(class_name, "CS") ||
	    vayu_f45_has_prefix(class_name, "TP") ||
	    vayu_f45_has_prefix(class_name, "IM") ||
	    vayu_f45_has_prefix(class_name, "NW") ||
	    vayu_f45_has_prefix(class_name, "PK");
}

/* ============================================================================
 * 4. i16 Cmdline vayu_en2_isolate=1 & Byte Budget Audit (+355 <= 3950 B)
 * ============================================================================ */

#define VAYU_F45_CMDLINE_LOADER_SUFFIX  355U
#define VAYU_F45_CMDLINE_PACK_CAP       3950U
#define VAYU_F45_CMDLINE_XNU_CAP        4095U

struct vayu_f45_cmdline_audit {
	size_t raw_len;
	size_t total_with_suffix;
	int32_t pack_margin;
	int32_t xnu_margin;
	bool within_pack_cap;
	bool within_xnu_cap;
	bool has_en2_isolate;
	bool has_wifi_linkloss;
	bool has_cell_failover;
	bool has_voice_f41;
	bool has_power_save;
	bool outdoor_ready;
};

static inline bool
vayu_f45_cmdline_has_token(const char *cmdline, const char *token)
{
	size_t clen, tlen;

	if (cmdline == NULL || token == NULL || token[0] == '\0') {
		return false;
	}
	clen = vayu_f45_strlen(cmdline);
	tlen = vayu_f45_strlen(token);
	if (tlen > clen) {
		return false;
	}
	for (size_t i = 0U; i + tlen <= clen; i++) {
		if (i > 0U && !vayu_f45_is_space(cmdline[i - 1U])) {
			continue;
		}
		if (i + tlen < clen && !vayu_f45_is_space(cmdline[i + tlen])) {
			continue;
		}
		bool ok = true;
		for (size_t j = 0U; j < tlen; j++) {
			if (cmdline[i + j] != token[j]) {
				ok = false;
				break;
			}
		}
		if (ok) {
			return true;
		}
	}
	return false;
}

static inline struct vayu_f45_cmdline_audit
vayu_f45_cmdline_audit_eval(const char *cmdline)
{
	struct vayu_f45_cmdline_audit a = { 0 };
	size_t start = 0U;
	size_t end;

	if (cmdline == NULL) {
		a.pack_margin = (int32_t)VAYU_F45_CMDLINE_PACK_CAP - (int32_t)VAYU_F45_CMDLINE_LOADER_SUFFIX;
		a.xnu_margin = (int32_t)VAYU_F45_CMDLINE_XNU_CAP - (int32_t)VAYU_F45_CMDLINE_LOADER_SUFFIX;
		return a;
	}
	end = vayu_f45_strlen(cmdline);
	while (start < end && vayu_f45_is_space(cmdline[start])) {
		start++;
	}
	while (end > start && vayu_f45_is_space(cmdline[end - 1U])) {
		end--;
	}
	a.raw_len = end - start;
	a.total_with_suffix = a.raw_len + VAYU_F45_CMDLINE_LOADER_SUFFIX;
	a.pack_margin = (int32_t)VAYU_F45_CMDLINE_PACK_CAP - (int32_t)a.total_with_suffix;
	a.xnu_margin = (int32_t)VAYU_F45_CMDLINE_XNU_CAP - (int32_t)a.total_with_suffix;
	a.within_pack_cap = (a.total_with_suffix <= VAYU_F45_CMDLINE_PACK_CAP);
	a.within_xnu_cap = (a.total_with_suffix <= VAYU_F45_CMDLINE_XNU_CAP);
	a.has_en2_isolate = vayu_f45_cmdline_has_token(cmdline, "vayu_en2_isolate=1");
	a.has_wifi_linkloss = vayu_f45_cmdline_has_token(cmdline, "vayu_wifi_linkloss=1");
	a.has_cell_failover = vayu_f45_cmdline_has_token(cmdline, "vayu_cell_failover=1");
	a.has_voice_f41 = vayu_f45_cmdline_has_token(cmdline, "vayu_voice_f41=1");
	a.has_power_save = vayu_f45_cmdline_has_token(cmdline, "vayu_i16_power_save=1");
	a.outdoor_ready = a.within_pack_cap && a.has_en2_isolate &&
	    a.has_wifi_linkloss && a.has_cell_failover &&
	    a.has_voice_f41 && a.has_power_save;
	return a;
}

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_I16_OUTDOOR_F45_LOGIC_H_ */
