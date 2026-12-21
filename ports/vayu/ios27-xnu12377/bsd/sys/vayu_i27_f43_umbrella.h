/*
 * vayu_i27_f43_umbrella.h — Pure C11 freestanding umbrella & cellular parity logic
 * for HakiOS iOS 27 (XNU 12377 / POCO X3 Pro, vayu / SM8150) — Round F43-06.
 *
 * Covers:
 *   1. Cmdline umbrella resolution:
 *      - vayu_i27_f43=1 (requires vayu27=1): implies
 *          vayu_bt_ble_fix=1, vayu_bt_ssp_fix=1, vayu_bt_airpods=1,
 *          vayu_bt_adv_bridge=1, vayu_venus_vt=1, vayu_venus_regs=1,
 *          vayu_prefs27_f41=1, vayu_wallpaper27_f41=1, vayu_sleep_f41=1
 *          (plus vayu_voice_f41=1 and cellular WDA/MRU parity when cell27=1).
 *      - vayu_cell27_data=1 (requires vayu27=1 AND vayu_cell27=1): implies
 *          vayu_ipa=1, vayu_ipa_data=1, vayu_wds=1, vayu_wds_default=1,
 *          vayu_ipa_filter_accept=1, vayu_ipa_qmi_vendor_acks=1,
 *          vayu_ipa_flt_lift=1, vayu_cell_failover=1.
 *      - Explicit `=0` on ANY individual boot-arg or umbrella ALWAYS overrides!
 *   2. IPA flt_lift policy & fail-closed vs lifted filter_error step (vayu_ipa_data.c).
 *   3. Cellular RX MRU 1500B floor & en0-safe default-route failover (vayu_cell_net.c).
 *   4. Cmdline byte-savings & 3950 B iOS 27 live bootargs budget verifier.
 *
 * Freestanding / XNU kernel (C & C++) / Objective-C userland / host C11 ASan+UBSan safe:
 *   - zero libc stdio/stdlib/string dependencies, zero heap allocations, zero mutable globals,
 *     zero secrets.
 */
#ifndef _VAYU_I27_F43_UMBRELLA_H_
#define _VAYU_I27_F43_UMBRELLA_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 0. Freestanding Micro-Helpers (no libc dependency)
 * ============================================================================ */

static inline size_t
vayu_f43_cstrlen(const char *s)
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
vayu_f43_mem_eq(const char *a, const char *b, size_t n)
{
	for (size_t i = 0U; i < n; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static inline bool
vayu_f43_str_eq(const char *a, const char *b)
{
	size_t la;
	size_t lb;

	if (a == NULL || b == NULL) {
		return false;
	}
	la = vayu_f43_cstrlen(a);
	lb = vayu_f43_cstrlen(b);
	if (la != lb) {
		return false;
	}
	return vayu_f43_mem_eq(a, b, la);
}

static inline void
vayu_f43_zero(void *dst, size_t len)
{
	uint8_t *p = (uint8_t *)dst;

	if (p == NULL) {
		return;
	}
	for (size_t i = 0U; i < len; i++) {
		p[i] = 0U;
	}
}

static inline bool
vayu_f43_is_ws(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* ============================================================================
 * 1. Strict Token-Bounded Boot-Arg Parser & Explicit-Override Resolvers
 * ============================================================================ */

/*
 * Finds `key=<u32>` on a whitespace-delimited boot-args line.
 * Mirrors XNU PE_parse_boot_argn():
 *   - Exact key match (never matches prefix/suffix substrings like `foo_vayu_ipa=1`
 *     or `vayu_ipa_data=1` when searching for `vayu_ipa`).
 *   - If a key appears multiple times, the LAST valid occurrence wins.
 *   - Rejects non-decimal or uint32-overflow values.
 */
static inline bool
vayu_f43_find_u32_arg(const char *cmdline, const char *key, uint32_t *out_val)
{
	size_t klen;
	const char *p;
	bool found = false;
	uint32_t last_val = 0U;

	if (cmdline == NULL || key == NULL) {
		return false;
	}
	klen = vayu_f43_cstrlen(key);
	if (klen == 0U) {
		return false;
	}
	p = cmdline;
	while (*p != '\0') {
		while (vayu_f43_is_ws(*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && !vayu_f43_is_ws(*p)) {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen > klen + 1U && vayu_f43_mem_eq(tok, key, klen) && tok[klen] == '=') {
			uint64_t val = 0ULL;
			bool valid = true;

			for (size_t i = klen + 1U; i < tlen; i++) {
				char c = tok[i];
				if (c < '0' || c > '9') {
					valid = false;
					break;
				}
				val = val * 10ULL + (uint64_t)(c - '0');
				if (val > 0xffffffffULL) {
					valid = false;
					break;
				}
			}
			if (valid) {
				found = true;
				last_val = (uint32_t)val;
			}
		}
	}
	if (found && out_val != NULL) {
		*out_val = last_val;
	}
	return found;
}

/*
 * Explicit `=0` ALWAYS overrides umbrella_implied=true.
 * Explicit `!=0` ALWAYS enables even when umbrella_implied=false.
 */
static inline bool
vayu_f43_resolve_bool(bool has_explicit, uint32_t explicit_val, bool umbrella_implied)
{
	if (has_explicit) {
		return explicit_val != 0U;
	}
	return umbrella_implied;
}

/*
 * For strict `== 1` boot-args (e.g. vayu_ipa=1, vayu_wds=1, vayu_ipa_flt_lift=1):
 *   - Explicit `=0` or `>1` returns false (refused / disabled).
 *   - Explicit `=1` returns true.
 *   - Absent falls back to umbrella_implied.
 */
static inline bool
vayu_f43_resolve_eq1(bool has_explicit, uint32_t explicit_val, bool umbrella_implied)
{
	if (has_explicit) {
		return explicit_val == 1U;
	}
	return umbrella_implied;
}

/*
 * For multi-value boot-args (e.g. vayu_bt_adv_bridge=0|1|2, vayu_venus_vt=0|1|2):
 *   - Explicit value ALWAYS wins (clamped to max_val if max_val > 0).
 *   - Otherwise returns implied_val when umbrella_implied is true, else default_val.
 */
static inline uint32_t
vayu_f43_resolve_u32(bool has_explicit, uint32_t explicit_val, bool umbrella_implied,
    uint32_t implied_val, uint32_t default_val, uint32_t max_val)
{
	uint32_t v;

	if (has_explicit) {
		v = explicit_val;
	} else {
		v = umbrella_implied ? implied_val : default_val;
	}
	if (max_val != 0U && v > max_val) {
		v = max_val;
	}
	return v;
}

/* ============================================================================
 * 2. Complete F43-06 Cmdline Umbrella State Resolver
 * ============================================================================ */

#define VAYU_F43_WDA_QMAP_DEFAULT       5U

struct vayu_i27_f43_flags {
	/* Top-level domain & umbrella gates */
	bool vayu27;                  /* vayu27=1 */
	bool cell27;                  /* vayu_cell27=1 */
	bool i27_f43;                 /* vayu27=1 && vayu_i27_f43=1 (explicit =0 overrides) */
	bool cell27_data;             /* vayu27=1 && vayu_cell27=1 && vayu_cell27_data=1 */

	/* 9 flags implied by vayu_i27_f43=1 (explicit =0 ALWAYS overrides) */
	bool bt_ble_fix;              /* vayu_bt_ble_fix */
	bool bt_ssp_fix;              /* vayu_bt_ssp_fix */
	bool bt_airpods;              /* vayu_bt_airpods */
	uint32_t bt_adv_bridge;       /* vayu_bt_adv_bridge (0..2, implied 1) */
	uint32_t venus_vt;            /* vayu_venus_vt (implied 1) */
	bool venus_regs;              /* vayu_venus_regs */
	bool prefs27_f41;             /* vayu_prefs27_f41 */
	bool wallpaper27_f41;         /* vayu_wallpaper27_f41 */
	bool sleep_f41;               /* vayu_sleep_f41 */

	/* Voice parity implied by vayu_i27_f43=1 (explicit =0 ALWAYS overrides) */
	bool voice_f41;               /* vayu_voice_f41 */
	bool voice_route_fix;         /* vayu_voice_route_fix (implied by voice_f41) */

	/* 8 flags implied by vayu_cell27_data=1 (ONLY when vayu_cell27=1; explicit =0 overrides) */
	bool ipa;                     /* vayu_ipa */
	bool ipa_data;                /* vayu_ipa_data */
	bool wds;                     /* vayu_wds */
	bool wds_default;             /* vayu_wds_default */
	bool ipa_filter_accept;       /* vayu_ipa_filter_accept */
	bool ipa_qmi_vendor_acks;     /* vayu_ipa_qmi_vendor_acks */
	bool ipa_flt_lift;            /* vayu_ipa_flt_lift */
	bool cell_failover;           /* vayu_cell_failover */

	/* Derived cellular WDA / MRU / Hotspot parity */
	uint32_t wda_dl_agg;          /* 0 under cell27_data/i27_f43/f38/f39_hw (with cell27), else 5 */
	bool wda_norm;                /* true under cell27_data/i27_f43/f38/f39_hw (with cell27) */
	bool rx_mru_floor_1500;       /* true under cell27_data || i27_f43 (with cell27) */
	bool hotspot_fix;             /* ctshimd g_hotspot_fix under cell27_data || i27_f43 */
};

/*
 * Pure IPA flt_lift resolver (extends F42-03 with vayu_cell27_data=1):
 *   - Explicit vayu_ipa_flt_lift=0 ALWAYS returns 0 (fail-closed preserved).
 *   - Explicit vayu_ipa_flt_lift=1 returns 1; values > 1 clamp to 0.
 *   - Otherwise returns 1 when cell27_data==true OR cell_failover!=0, else 0.
 */
static inline uint32_t
vayu_f43_ipa_resolve_flt_lift(bool cell27_data, uint32_t cell_failover,
    bool has_explicit_flt_lift, uint32_t explicit_flt_lift)
{
	if (has_explicit_flt_lift) {
		return explicit_flt_lift == 1U ? 1U : 0U;
	}
	return (cell27_data || cell_failover != 0U) ? 1U : 0U;
}

static inline void
vayu_i27_f43_resolve_cmdline(const char *cmdline, struct vayu_i27_f43_flags *out)
{
	uint32_t v = 0U;
	bool has;
	bool f38 = false;
	bool f39_hw = false;
	bool ad_f38 = false;
	bool f41_conn = false;

	if (out == NULL) {
		return;
	}
	vayu_f43_zero(out, sizeof(*out));

	out->vayu27 = vayu_f43_find_u32_arg(cmdline, "vayu27", &v) && v != 0U;
	out->cell27 = vayu_f43_find_u32_arg(cmdline, "vayu_cell27", &v) && v == 1U;

	has = vayu_f43_find_u32_arg(cmdline, "vayu_i27_f43", &v);
	out->i27_f43 = out->vayu27 && has && v != 0U;

	has = vayu_f43_find_u32_arg(cmdline, "vayu_cell27_data", &v);
	out->cell27_data = out->vayu27 && out->cell27 && has && v == 1U;

	f38 = vayu_f43_find_u32_arg(cmdline, "vayu_i27_f38", &v) && v != 0U;
	f39_hw = vayu_f43_find_u32_arg(cmdline, "vayu_i27_f39_hw", &v) && v != 0U;
	ad_f38 = vayu_f43_find_u32_arg(cmdline, "vayu_airdrop_f38", &v) && v != 0U;
	f41_conn = vayu_f43_find_u32_arg(cmdline, "vayu_f41_conn", &v) && v != 0U;

	/* ---- Group 1: vayu_i27_f43=1 (9 explicit flags + vayu_voice_f41) ---- */
	has = vayu_f43_find_u32_arg(cmdline, "vayu_bt_ble_fix", &v);
	out->bt_ble_fix = vayu_f43_resolve_bool(has, v, out->i27_f43);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_bt_ssp_fix", &v);
	out->bt_ssp_fix = vayu_f43_resolve_bool(has, v, out->i27_f43);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_bt_airpods", &v);
	out->bt_airpods = vayu_f43_resolve_bool(has, v, out->i27_f43);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_bt_adv_bridge", &v);
	out->bt_adv_bridge = vayu_f43_resolve_u32(has, v,
	    out->i27_f43 || out->bt_airpods || ad_f38 || f41_conn, 1U, 0U, 2U);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_venus_vt", &v);
	out->venus_vt = vayu_f43_resolve_u32(has, v, out->i27_f43, 1U, 0U, 0U);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_venus_regs", &v);
	out->venus_regs = vayu_f43_resolve_bool(has, v, out->i27_f43);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_prefs27_f41", &v);
	out->prefs27_f41 = vayu_f43_resolve_bool(has, v, out->i27_f43);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_wallpaper27_f41", &v);
	out->wallpaper27_f41 = vayu_f43_resolve_bool(has, v, out->i27_f43);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_sleep_f41", &v);
	out->sleep_f41 = vayu_f43_resolve_bool(has, v, out->i27_f43);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_voice_f41", &v);
	out->voice_f41 = vayu_f43_resolve_bool(has, v, out->i27_f43);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_voice_route_fix", &v);
	out->voice_route_fix = vayu_f43_resolve_bool(has, v, out->voice_f41);

	/* ---- Group 2: vayu_cell27_data=1 (ONLY when vayu_cell27=1) ---- */
	has = vayu_f43_find_u32_arg(cmdline, "vayu_ipa", &v);
	out->ipa = out->cell27 && vayu_f43_resolve_eq1(has, v, out->cell27_data);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_ipa_data", &v);
	out->ipa_data = out->cell27 && vayu_f43_resolve_eq1(has, v, out->cell27_data);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_wds", &v);
	out->wds = out->cell27 && vayu_f43_resolve_eq1(has, v, out->cell27_data);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_wds_default", &v);
	out->wds_default = out->cell27 && vayu_f43_resolve_eq1(has, v, out->cell27_data);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_ipa_filter_accept", &v);
	out->ipa_filter_accept = out->cell27 && vayu_f43_resolve_eq1(has, v, out->cell27_data);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_ipa_qmi_vendor_acks", &v);
	out->ipa_qmi_vendor_acks = out->cell27 && vayu_f43_resolve_eq1(has, v, out->cell27_data);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_cell_failover", &v);
	out->cell_failover = out->cell27 && vayu_f43_resolve_bool(has, v, out->cell27_data);

	has = vayu_f43_find_u32_arg(cmdline, "vayu_ipa_flt_lift", &v);
	out->ipa_flt_lift = out->cell27 &&
	    (vayu_f43_ipa_resolve_flt_lift(out->cell27_data, out->cell_failover ? 1U : 0U, has, v) == 1U);

	/* ---- Derived Cellular WDA / MRU / Hotspot Parity ---- */
	{
		bool wda_umb = out->cell27 && (out->cell27_data || out->i27_f43 || f38 || f39_hw);
		has = vayu_f43_find_u32_arg(cmdline, "vayu_cell_wda_dl_agg", &v);
		if (has && v <= 0x11U) {
			out->wda_dl_agg = v;
		} else {
			out->wda_dl_agg = wda_umb ? 0U : VAYU_F43_WDA_QMAP_DEFAULT;
		}
		has = vayu_f43_find_u32_arg(cmdline, "vayu_cell_wda_norm", &v);
		out->wda_norm = has ? (v == 1U) : wda_umb;
		out->rx_mru_floor_1500 = out->cell27 && (out->cell27_data || out->i27_f43);
	}

	has = vayu_f43_find_u32_arg(cmdline, "vayu_hotspot_fix", &v);
	out->hotspot_fix = vayu_f43_resolve_bool(has, v,
	    out->cell27_data || out->i27_f43 || f41_conn);
}

/* ============================================================================
 * 3. IPA flt_lift Filter-Error State Machine (vayu_ipa_data.c:2300-2306)
 * ============================================================================ */

static inline bool
vayu_f43_ipa_filter_error_should_poison(uint32_t flt_lift)
{
	return flt_lift != 1U;
}

/*
 * Executes one vayu_ipa_data_filter_error() event:
 *   - When flt_lift == 1: increments *flt_lifted, NEVER latches *filter_failed or clears *ready,
 *     and returns true on event 1, 32, 64, ... so logging is bounded.
 *   - When flt_lift != 1: latches *filter_failed = true and *ready = false, returning true
 *     only on the first latch (preserving exact base fail-closed semantics).
 */
static inline bool
vayu_f43_ipa_filter_error_step(uint32_t flt_lift, bool *filter_failed, bool *ready,
    uint64_t *flt_lifted)
{
	if (!vayu_f43_ipa_filter_error_should_poison(flt_lift)) {
		uint64_t count = 1ULL;
		if (flt_lifted != NULL) {
			(*flt_lifted)++;
			count = *flt_lifted;
		}
		return (count == 1ULL || (count % 32ULL) == 0ULL);
	}
	bool first_latch = (filter_failed != NULL) ? !(*filter_failed) : true;
	if (filter_failed != NULL) {
		*filter_failed = true;
	}
	if (ready != NULL) {
		*ready = false;
	}
	return first_latch;
}

/* ============================================================================
 * 4. Cellular RX MRU Floor & en0-Safe Default Route Failover (vayu_cell_net.c)
 * ============================================================================ */

#define VAYU_F43_CELL_RX_MRU_FLOOR      1500U

/*
 * Strictly opt-in RX MRU floor:
 *   - When mru_floor_on == true (behind vayu_cell27_data=1 / vayu_i27_f43=1),
 *     accepts inbound frames up to max(mtu_val, 1500) so carriers transmitting
 *     1500B packets over a 1280/1420 MTU PDP context are not dropped on RX.
 *   - When mru_floor_on == false, preserves exact base limit (mtu_val).
 */
static inline uint32_t
vayu_f43_cell_rx_limit(uint32_t mtu_val, bool mru_floor_on)
{
	if (!mru_floor_on) {
		return mtu_val;
	}
	return (mtu_val > VAYU_F43_CELL_RX_MRU_FLOOR) ? mtu_val : VAYU_F43_CELL_RX_MRU_FLOOR;
}

static inline uint32_t
vayu_f43_cell_tx_limit(uint32_t mtu_val)
{
	return mtu_val;
}

enum vayu_f43_route_decision {
	VAYU_F43_ROUTE_NONE = 0,            /* session not eligible */
	VAYU_F43_ROUTE_KEEP_OTHER_IF,       /* default route belongs to en0/other -> NEVER hijack! */
	VAYU_F43_ROUTE_ADD_ONLY,            /* no current default route -> add pdp_ip0 default */
	VAYU_F43_ROUTE_REPLACE_OURS         /* stale default route belongs to pdp_ip0 -> delete & add */
};

static inline enum vayu_f43_route_decision
vayu_f43_plan_default_route(bool default_route_enabled, bool session_up, bool fully_configured,
    uint32_t gateway, bool has_existing_default, const char *existing_ifname,
    const char *our_ifname)
{
	if (!default_route_enabled || !session_up || !fully_configured || gateway == 0U ||
	    our_ifname == NULL || our_ifname[0] == '\0') {
		return VAYU_F43_ROUTE_NONE;
	}
	if (!has_existing_default) {
		return VAYU_F43_ROUTE_ADD_ONLY;
	}
	if (existing_ifname == NULL || !vayu_f43_str_eq(existing_ifname, our_ifname)) {
		return VAYU_F43_ROUTE_KEEP_OTHER_IF;
	}
	return VAYU_F43_ROUTE_REPLACE_OURS;
}

/* ============================================================================
 * 5. Cmdline Byte-Savings & iOS 27 Budget Verifier
 * ============================================================================ */

#define VAYU_F43_I27_CMDLINE_LIVE_MAX   3950U
#define VAYU_F43_I27_BOOTLOADER_PREFIX  355U
#define VAYU_F43_I27_IMAGE_MAX          (VAYU_F43_I27_CMDLINE_LIVE_MAX - VAYU_F43_I27_BOOTLOADER_PREFIX)

struct vayu_f43_cmdline_budget {
	size_t expanded_bytes;
	size_t umbrella_bytes;
	size_t saved_bytes;
	size_t total_live_bytes;
	bool   fits_live_budget;
};

static inline struct vayu_f43_cmdline_budget
vayu_f43_compute_cmdline_savings(const char *base_cmdline,
    const char *expanded_flags, const char *umbrella_flags)
{
	struct vayu_f43_cmdline_budget b;
	size_t base_len = vayu_f43_cstrlen(base_cmdline);
	size_t exp_len = vayu_f43_cstrlen(expanded_flags);
	size_t umb_len = vayu_f43_cstrlen(umbrella_flags);
	size_t img_len = base_len + (base_len > 0U && umb_len > 0U ? 1U : 0U) + umb_len;

	b.expanded_bytes = exp_len;
	b.umbrella_bytes = umb_len;
	b.saved_bytes = (exp_len >= umb_len) ? (exp_len - umb_len) : 0U;
	b.total_live_bytes = img_len + VAYU_F43_I27_BOOTLOADER_PREFIX;
	b.fits_live_budget = (b.total_live_bytes <= VAYU_F43_I27_CMDLINE_LIVE_MAX);
	return b;
}

/* ============================================================================
 * 6. XNU 12377 Kernel Declarations (bsd/dev/vayu_board.c)
 * ============================================================================ */

#if defined(KERNEL_PRIVATE) || defined(XNU_KERNEL_PRIVATE)
bool vayu_i27_f43_on(void);
bool vayu_cell27_data_on(void);
bool vayu_arg_or(const char *name, bool umbrella_implied);
bool vayu_arg_eq1_or(const char *name, bool umbrella_implied);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_I27_F43_UMBRELLA_H_ */
