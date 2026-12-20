/*
 * vayu_i16_hw_f39_logic.h — Round f39 (M07) pure C11 state machines for POCO X3 Pro (vayu)
 *
 * Subsystems covered (all strictly opt-in behind vayu_f39_hw=1 / vayu_f38=1 with =0 overrides):
 *   1. Touch ID Goodix GF3626 (vayu_biod.c, passcoded.m, MiniAppleKeyStore.cpp, vayu_fp.c)
 *   2. SLPI / FastRPC Stage-1 SMMU CB + SSC sensors (vayu_fastrpc.c, vayu_ssc.c)
 *   3. NFC NXP PN553 (MiniAppleStockholm.cpp, vayu_nfc.c)
 *   4. GNSS QMI LOC (vayu_gnss.c, vayu_gnss_qmi.h)
 */
#ifndef VAYU_I16_HW_F39_LOGIC_H
#define VAYU_I16_HW_F39_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

/* =========================================================================
 * 0. Exact-token boot-arg parsing (last occurrence wins; explicit =0 wins)
 * ========================================================================= */

static inline bool
vayu_f39_is_sep(char c)
{
	return c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/*
 * Parse exact token `<key>=<int>` from boot-args string.
 * Returns true if found (setting *out to the LAST matching token's integer value).
 */
static inline bool
vayu_f39_bootarg_get(const char *bootargs, const char *key, long *out)
{
	if (bootargs == NULL || key == NULL || key[0] == '\0') {
		return false;
	}
	const size_t klen = strlen(key);
	const char *p = bootargs;
	bool found = false;
	long val = 0;

	while (*p != '\0') {
		while (*p != '\0' && vayu_f39_is_sep(*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && !vayu_f39_is_sep(*p)) {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen > klen + 1u && memcmp(tok, key, klen) == 0 && tok[klen] == '=') {
			const char *num = tok + klen + 1u;
			const char *end = tok + tlen;
			bool neg = false;
			if (num < end && (*num == '-' || *num == '+')) {
				neg = (*num == '-');
				num++;
			}
			if (num < end) {
				long acc = 0;
				bool ok = true;
				for (const char *q = num; q < end; q++) {
					if (*q < '0' || *q > '9') {
						ok = false;
						break;
					}
					acc = acc * 10 + (*q - '0');
				}
				if (ok) {
					val = neg ? -acc : acc;
					found = true;
				}
			}
		}
	}
	if (found && out != NULL) {
		*out = val;
	}
	return found;
}

/*
 * Resolve an opt-in feature flag under umbrella flags `vayu_f39_hw=1` / `vayu_f38=1`.
 * Explicit `<key>=<val>` always overrides umbrella defaults. Default is 0 (off).
 */
static inline long
vayu_f39_flag_value(const char *bootargs, const char *key, long umbrella_default)
{
	long v = 0;
	if (vayu_f39_bootarg_get(bootargs, key, &v)) {
		return v;
	}
	long f39 = 0, f38 = 0;
	if ((vayu_f39_bootarg_get(bootargs, "vayu_f39_hw", &f39) && f39 != 0) ||
	    (vayu_f39_bootarg_get(bootargs, "vayu_f38", &f38) && f38 != 0)) {
		return umbrella_default;
	}
	return 0;
}

/* =========================================================================
 * 1. Touch ID Goodix GF3626 (vayu_biod, passcoded, MiniAppleKeyStore, vayu_fp)
 * ========================================================================= */

/*
 * passcoded.m bio_bfu_ok():
 * - Exact token matching (never substring match!)
 * - Rejects if `vayu_bio_unlock=0` OR `vayu_bio_bfu_ok=0`
 * - Accepts if `vayu_bio_bfu_ok=1` OR `vayu_f37=1` OR `vayu_f38=1` OR `vayu_f39_hw=1`
 */
static inline bool
vayu_f39_bio_bfu_ok(const char *bootargs)
{
	long v = 0;
	if (vayu_f39_bootarg_get(bootargs, "vayu_bio_unlock", &v) && v == 0) {
		return false;
	}
	if (vayu_f39_bootarg_get(bootargs, "vayu_bio_bfu_ok", &v)) {
		return v != 0;
	}
	if (vayu_f39_bootarg_get(bootargs, "vayu_f37", &v) && v == 1) {
		return true;
	}
	if (vayu_f39_bootarg_get(bootargs, "vayu_f38", &v) && v == 1) {
		return true;
	}
	if (vayu_f39_bootarg_get(bootargs, "vayu_f39_hw", &v) && v == 1) {
		return true;
	}
	return false;
}

struct vayu_f39_lock_state_info {
	int32_t  lock_state;
	uint64_t failed_attempts;
	uint64_t back_off;
	bool     should_wipe;
	uint32_t max_failed_attempts;
};

static inline void
vayu_f39_fill_lock_state_info(const uint64_t out[5], struct vayu_f39_lock_state_info *info)
{
	info->lock_state = (int32_t)out[1];
	info->failed_attempts = out[2];
	info->back_off = out[3];
	info->should_wipe = false;
	info->max_failed_attempts = 10u;
}

/*
 * vayu_biod.c:2204-2217 Phase-2 abort fix:
 * Old buggy condition: stopOnSuccess || !continuous || (!extendEnroll && delivered)
 * Fixed condition:     (!extendEnroll && (stopOnSuccess || delivered)) || !continuous
 */
static inline bool
vayu_f39_bio_should_break_match(bool extend_enroll, bool stop_on_success,
    bool continuous, bool delivered, bool phase2_fix)
{
	if (phase2_fix) {
		return (!extend_enroll && (stop_on_success || delivered)) || !continuous;
	}
	return stop_on_success || !continuous || (!extend_enroll && delivered);
}

enum vayu_f39_bio_err_action {
	VAYU_BIO_ACT_EMIT_NIL = 0,     /* Real -ENOENT wrong finger: emit matchResult:nil */
	VAYU_BIO_ACT_RETRY_SILENT = 1, /* Transient -EAGAIN/-EBUSY/-EIO: silent retry (60 ms, up to 4x) */
	VAYU_BIO_ACT_REOPEN_RETRY = 2, /* Wake glitch -ENODEV/-EBADF: reopen sensor & retry (200 ms, up to 2x) */
	VAYU_BIO_ACT_CANCEL_ONLY = 3,  /* Exhausted non-ENOENT error: break -> BK_STATUS_CANCELLED, NO matchResult:nil */
};

#define VAYU_BIO_ERR_ENOENT  (-2)
#define VAYU_BIO_ERR_EIO     (-5)
#define VAYU_BIO_ERR_EBADF   (-9)
#define VAYU_BIO_ERR_EAGAIN  (-11)
#define VAYU_BIO_ERR_EBUSY   (-16)
#define VAYU_BIO_ERR_ENODEV  (-19)

struct vayu_f39_bio_err_decision {
	enum vayu_f39_bio_err_action action;
	uint32_t sleep_ms;
};

/*
 * vayu_biod.c:2233-2302 error classifier under vayu_bio_sleep_fix=1:
 * Only real -ENOENT emits matchResult:nil (which consumes SpringBoard's 3-strike lockout).
 * Transient -EAGAIN/-EBUSY/-EIO silently retry up to 4x with 60 ms gap.
 * Wake-glitch -ENODEV/-EBADF reopen up to 2x with 200 ms gap, then fall back to CANCEL_ONLY.
 */
static inline struct vayu_f39_bio_err_decision
vayu_f39_bio_classify_error(int32_t result, bool sleep_fix,
    uint32_t *transient_retries, uint32_t *reopen_faults)
{
	struct vayu_f39_bio_err_decision d = { VAYU_BIO_ACT_CANCEL_ONLY, 0 };

	if (result == VAYU_BIO_ERR_ENOENT) {
		*transient_retries = 0;
		*reopen_faults = 0;
		d.action = VAYU_BIO_ACT_EMIT_NIL;
		return d;
	}
	if (!sleep_fix) {
		/* Legacy behavior */
		if (result == VAYU_BIO_ERR_EAGAIN) {
			d.action = VAYU_BIO_ACT_RETRY_SILENT;
			d.sleep_ms = 0;
			return d;
		}
		if (result != VAYU_BIO_ERR_ENODEV && result != VAYU_BIO_ERR_EBADF) {
			d.action = VAYU_BIO_ACT_EMIT_NIL;
			return d;
		}
		if ((*reopen_faults)++ < 2u) {
			d.action = VAYU_BIO_ACT_REOPEN_RETRY;
			d.sleep_ms = 200u;
			return d;
		}
		d.action = VAYU_BIO_ACT_EMIT_NIL;
		return d;
	}
	/* sleep_fix == true */
	if (result == VAYU_BIO_ERR_EAGAIN || result == VAYU_BIO_ERR_EBUSY || result == VAYU_BIO_ERR_EIO) {
		if (*transient_retries < 4u) {
			(*transient_retries)++;
			d.action = VAYU_BIO_ACT_RETRY_SILENT;
			d.sleep_ms = 60u;
			return d;
		}
		d.action = VAYU_BIO_ACT_CANCEL_ONLY;
		return d;
	}
	if (result == VAYU_BIO_ERR_ENODEV || result == VAYU_BIO_ERR_EBADF) {
		if (*reopen_faults < 2u) {
			(*reopen_faults)++;
			d.action = VAYU_BIO_ACT_REOPEN_RETRY;
			d.sleep_ms = 200u;
			return d;
		}
		d.action = VAYU_BIO_ACT_CANCEL_ONLY;
		return d;
	}
	/* Any other unexpected kernel/TA error: never burn 3-strike lockout */
	d.action = VAYU_BIO_ACT_CANCEL_ONLY;
	return d;
}

/*
 * Build 0xC08-byte BKMatchDetailTopologyData.
 * - extend_commit=true writes commit flag 0 @ in+0x06 (else -1).
 * - extend_grow=false (default 0) keeps exact 1-node static layout.
 * - extend_grow=true (opt-in vayu_bio_extend_grow=1) progressively grows nodes 1..8 & area 100..800.
 */
#define VAYU_BIO_TOPO_SIZE 0xC08u

static inline void
vayu_f39_bio_build_topology(uint8_t topo[VAYU_BIO_TOPO_SIZE], unsigned step,
    bool extend_commit, bool extend_grow)
{
	static const int16_t ring_xy[8][2] = {
		{   0,   0 }, {  24,   0 }, { -24,   0 }, {   0,  24 },
		{   0, -24 }, {  18,  18 }, { -18,  18 }, {  18, -18 }
	};
	uint8_t *in = topo + 0x0C;
	unsigned nodes = 1u;

	if (extend_grow) {
		nodes = step < 1u ? 1u : (step > 8u ? 8u : step);
	}
	memset(topo, 0, VAYU_BIO_TOPO_SIZE);
	int16_t match_node = (int16_t)(nodes - 1u);
	uint16_t inner_size = 0x0BF4u;
	uint16_t version = 0x0003u;
	int16_t node_count = (int16_t)(nodes + 1u); /* active nodes + sentinel */
	int16_t commit_flag = extend_commit ? 0 : -1;
	int16_t dpi = 500;
	uint16_t comp_nodes = (uint16_t)nodes;
	int16_t comp_area = (int16_t)(100u * nodes);

	memcpy(topo + 0x04, &match_node, sizeof(match_node));
	memcpy(in + 0x00, &inner_size, sizeof(inner_size));
	memcpy(in + 0x02, &version, sizeof(version));
	memcpy(in + 0x04, &node_count, sizeof(node_count));
	memcpy(in + 0x06, &commit_flag, sizeof(commit_flag));
	memcpy(in + 0x2E, &dpi, sizeof(dpi));

	for (unsigned i = 0; i < nodes; i++) {
		uint8_t *nd = in + 0x30u + i * 10u;
		int16_t x = ring_xy[i][0];
		int16_t y = ring_xy[i][1];
		int16_t parent = 0;
		memcpy(nd + 0, &x, sizeof(x));
		memcpy(nd + 2, &y, sizeof(y));
		memcpy(nd + 6, &parent, sizeof(parent));
	}
	/* Sentinel node at index `nodes` with parent = -1 */
	int16_t sentinel = -1;
	memcpy(in + 0x30u + nodes * 10u + 6u, &sentinel, sizeof(sentinel));

	memcpy(in + 0xBE8, &comp_nodes, sizeof(comp_nodes));
	memcpy(in + 0xBEA, &comp_area, sizeof(comp_area));
	memcpy(in + 0xBEC, &comp_nodes, sizeof(comp_nodes));
	memcpy(in + 0xBEE, &comp_area, sizeof(comp_area));
}

/*
 * vayu_fp.c Goodix GF3626 TA status classifier:
 * - GF_ERROR_NOT_MATCH = 1064: marks mismatch_seen=true -> returns -ENOENT on window end
 * - 1094..1099 (quality errors): with qual_retry>=2, retries internally up to 6x,
 *   then returns -EAGAIN (never burning 3-strike lockout).
 */
#define VAYU_FP_GF_ERROR_NOT_MATCH 1064

enum vayu_f39_fp_ta_action {
	VAYU_FP_TA_CONTINUE = 0,
	VAYU_FP_TA_RETURN_EAGAIN = 1,
	VAYU_FP_TA_RETURN_ENOENT = 2,
	VAYU_FP_TA_RETURN_EIO = 3,
};

static inline enum vayu_f39_fp_ta_action
vayu_f39_fp_classify_ta_rc(int32_t ta_rc, uint32_t auth_retry, uint32_t qual_retry,
    uint32_t *qual_retries, bool *mismatch_seen)
{
	bool is_qual = (ta_rc == 1094) || (qual_retry >= 2u && ta_rc >= 1094 && ta_rc <= 1099);
	uint32_t max_q = qual_retry >= 2u ? 6u : 4u;

	if (auth_retry != 0u) {
		if (ta_rc == VAYU_FP_GF_ERROR_NOT_MATCH) {
			*mismatch_seen = true;
			return VAYU_FP_TA_CONTINUE;
		}
		if (is_qual && *qual_retries < max_q) {
			(*qual_retries)++;
			return VAYU_FP_TA_CONTINUE;
		}
		if (qual_retry >= 2u) {
			return VAYU_FP_TA_RETURN_EAGAIN;
		}
		return qual_retry != 0u ? VAYU_FP_TA_RETURN_ENOENT : VAYU_FP_TA_RETURN_EIO;
	}
	return VAYU_FP_TA_RETURN_ENOENT;
}

/* vayu_fp.c cached fp_bio_ids() during active auth_owner != 0 */
#define VAYU_FP_CACHE_MAX_FINGERS 5u

struct vayu_f39_fp_ids_cache {
	uint32_t fids[VAYU_FP_CACHE_MAX_FINGERS];
	uint32_t count;
	bool     valid;
};

static inline bool
vayu_f39_fp_ids_try_cached(const struct vayu_f39_fp_ids_cache *c, int auth_owner,
    bool sleep_fix, uint32_t *out_fids, uint32_t *out_count)
{
	if (!sleep_fix || auth_owner == 0 || !c->valid) {
		return false;
	}
	*out_count = c->count;
	if (c->count > 0u) {
		memcpy(out_fids, c->fids, c->count * sizeof(uint32_t));
	}
	return true;
}

static inline void
vayu_f39_fp_ids_store(struct vayu_f39_fp_ids_cache *c, const uint32_t *fids, uint32_t count)
{
	if (count <= VAYU_FP_CACHE_MAX_FINGERS) {
		if (count > 0u) {
			memcpy(c->fids, fids, count * sizeof(uint32_t));
		}
		c->count = count;
		c->valid = true;
	}
}

static inline void
vayu_f39_fp_ids_invalidate(struct vayu_f39_fp_ids_cache *c)
{
	c->valid = false;
}

/* MiniAppleKeyStore.cpp gAKSNotifyState invariant model */
struct vayu_f39_aks_state {
	bool has_passcode;
	bool locked;
	bool unlocked_once;
	bool notify_state;
	bool notify_sync_enabled;
};

static inline void
vayu_f39_aks_load(struct vayu_f39_aks_state *ks, bool has_passcode, bool bfu_ok,
    bool bio_unlock_enabled, bool notify_sync)
{
	ks->has_passcode = has_passcode;
	ks->notify_sync_enabled = notify_sync;
	ks->notify_state = false;
	if (!has_passcode) {
		ks->locked = false;
		ks->unlocked_once = true;
		return;
	}
	ks->locked = true;
	ks->unlocked_once = (bfu_ok && bio_unlock_enabled);
	if (ks->unlocked_once) {
		ks->notify_state = true;
	}
}

static inline void
vayu_f39_aks_on_try_passcode_unlock(struct vayu_f39_aks_state *ks)
{
	ks->locked = false;
	ks->unlocked_once = true;
	if (ks->notify_sync_enabled) {
		ks->notify_state = true;
	}
}

static inline void
vayu_f39_aks_on_change_secret(struct vayu_f39_aks_state *ks, bool new_has_passcode)
{
	ks->has_passcode = new_has_passcode;
	ks->locked = false;
	ks->unlocked_once = true;
	if (ks->notify_sync_enabled) {
		ks->notify_state = true;
	}
}

static inline void
vayu_f39_aks_on_bio_unlock(struct vayu_f39_aks_state *ks)
{
	ks->locked = false;
	ks->unlocked_once = true;
	if (ks->notify_sync_enabled) {
		ks->notify_state = true;
	}
}

/* =========================================================================
 * 2. SLPI / FastRPC Stage-1 SMMU CB + SSC sensors (vayu_fastrpc.c, vayu_ssc.c)
 * ========================================================================= */

#define VAYU_FRPC_PAGE            4096u
#define VAYU_FRPC_BUF_SIZE        65536u
#define VAYU_FRPC_SLOTS           2u
#define VAYU_FRPC_IOVA_BASE       0x10000000ULL
#define VAYU_FRPC_PTE_PA_MASK     0x0000fffffffff000ULL
#define VAYU_FRPC_SMMU_PTE        (3ULL | (1ULL << 6) | (2ULL << 8) | (1ULL << 10) | (1ULL << 11))
#define VAYU_FRPC_SID             0x5a0u
#define VAYU_FRPC_SID_MASK        0x3u
#define VAYU_FRPC_GCC_TBU2_GDSCR  0x17d048u
#define VAYU_FRPC_GDSC_SW_COLLAPSE (1u << 0)
#define VAYU_FRPC_GDSC_PWR_ON     (1u << 31)

#define VAYU_SMMU_REG_SMR(n)      (0x800u + 4u * (n))
#define VAYU_SMMU_REG_S2CR(n)     (0xc00u + 4u * (n))
#define VAYU_SMMU_REG_CBAR(n)     (0x10000u + 4u * (n))
#define VAYU_SMMU_REG_CBA2R(n)    (0x10800u + 4u * (n))
#define VAYU_SMMU_REG_CB_SCTLR    0x20000u
#define VAYU_SMMU_REG_CB_TTBR0_LO 0x20020u
#define VAYU_SMMU_REG_CB_TTBR0_HI 0x20024u
#define VAYU_SMMU_REG_CB_TLBIASID 0x20610u
#define VAYU_SMMU_REG_CB_TLBSYNC  0x207f0u
#define VAYU_SMMU_REG_CB_TLBSTAT  0x207f4u
#define VAYU_SMMU_CBAR_STAGE_1    ((1u << 16) | (3u << 8) | (0xfu << 12))
#define VAYU_SMMU_CBA2R_64_BIT    1u
#define VAYU_SMMU_SCTLR_ON        ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12))

static inline bool
vayu_f39_smmu_pa_valid(uint64_t pa)
{
	return pa != 0ULL && (pa & 0xfffULL) == 0ULL && (pa & VAYU_FRPC_PTE_PA_MASK) == pa;
}

static inline uint32_t
vayu_f39_smmu_exact_smr(uint32_t frpc_cb)
{
	uint32_t exact_cb = (frpc_cb & 0xfu) != 0u ? (frpc_cb & 0xfu) : 1u;
	return (1u << 31) | ((VAYU_FRPC_SID | exact_cb) & 0x7fffu);
}

static inline bool
vayu_f39_smmu_s2cr_is_translate(uint32_t s2cr)
{
	return ((s2cr >> 16) & 3u) == 0u;
}

typedef uint64_t (*vayu_f39_kvtophys_fn)(void *ctx, uint64_t va);

/*
 * Validate all physical addresses (root, second, third, and all slot data pages)
 * BEFORE writing PTEs into the 3-page Stage-1 table.
 */
static inline bool
vayu_f39_smmu_build_tables(uint64_t *root, uint64_t *second, uint64_t *third,
    uint64_t tables_va, const uint64_t slot_va[VAYU_FRPC_SLOTS],
    vayu_f39_kvtophys_fn kvtophys_fn, void *ctx, uint64_t *out_root_pa)
{
	uint64_t pa_root = kvtophys_fn(ctx, tables_va);
	uint64_t pa_second = kvtophys_fn(ctx, tables_va + VAYU_FRPC_PAGE);
	uint64_t pa_third = kvtophys_fn(ctx, tables_va + 2u * VAYU_FRPC_PAGE);

	if (!vayu_f39_smmu_pa_valid(pa_root) ||
	    !vayu_f39_smmu_pa_valid(pa_second) ||
	    !vayu_f39_smmu_pa_valid(pa_third)) {
		return false;
	}
	uint64_t page_pas[VAYU_FRPC_SLOTS][VAYU_FRPC_BUF_SIZE / VAYU_FRPC_PAGE];
	for (unsigned s = 0; s < VAYU_FRPC_SLOTS; s++) {
		for (unsigned pg = 0; pg < VAYU_FRPC_BUF_SIZE / VAYU_FRPC_PAGE; pg++) {
			uint64_t pa = kvtophys_fn(ctx, slot_va[s] + (uint64_t)pg * VAYU_FRPC_PAGE);
			if (!vayu_f39_smmu_pa_valid(pa)) {
				return false;
			}
			page_pas[s][pg] = pa;
		}
	}
	root[(VAYU_FRPC_IOVA_BASE >> 30) & 0x1ffu] = pa_second | 3ULL;
	second[(VAYU_FRPC_IOVA_BASE >> 21) & 0x1ffu] = pa_third | 3ULL;
	for (unsigned s = 0; s < VAYU_FRPC_SLOTS; s++) {
		unsigned base_idx = (unsigned)((VAYU_FRPC_IOVA_BASE >> 12) & 0x1ffu) +
		    s * (VAYU_FRPC_BUF_SIZE / VAYU_FRPC_PAGE);
		for (unsigned pg = 0; pg < VAYU_FRPC_BUF_SIZE / VAYU_FRPC_PAGE; pg++) {
			third[base_idx + pg] = page_pas[s][pg] | VAYU_FRPC_SMMU_PTE;
		}
	}
	*out_root_pa = pa_root;
	return true;
}

struct vayu_f39_smmu_ops {
	uint32_t (*rd)(void *ctx, uint32_t reg);
	void     (*wr)(void *ctx, uint32_t reg, uint32_t val);
	void     (*sleep_ms)(void *ctx, uint32_t ms);
	void     (*dsb_sy)(void *ctx);
	void     (*free_tables)(void *ctx);
};

struct vayu_f39_smmu_cb_state {
	bool     on;
	uint32_t match;
	uint32_t context;
	uint32_t old_smr;
	uint32_t old_s2cr;
	uint32_t old_sctlr;
	uint32_t old_cba2r;
	uint32_t old_cbar;
	uint32_t active_smr;
	bool     tables_allocated;
};

/*
 * Program Stage-1 CB with old_cba2r/old_cbar save+restore on TLBSYNC timeout or readback failure,
 * and 64-bit TTBR0_LO + TTBR0_HI + CBAR + SCTLR readback verification.
 */
static inline bool
vayu_f39_smmu_cb_program(struct vayu_f39_smmu_cb_state *st, const struct vayu_f39_smmu_ops *ops,
    void *ctx, uint32_t match, uint32_t cb_idx, uint64_t root_pa, uint32_t frpc_cb, bool f39_fix)
{
	uint64_t table_root = root_pa | ((uint64_t)cb_idx << 48);
	uint32_t old_smr = ops->rd(ctx, VAYU_SMMU_REG_SMR(match));
	uint32_t old_s2cr = ops->rd(ctx, VAYU_SMMU_REG_S2CR(match));
	uint32_t old_sctlr = ops->rd(ctx, VAYU_SMMU_REG_CB_SCTLR);
	uint32_t old_cba2r = ops->rd(ctx, VAYU_SMMU_REG_CBA2R(cb_idx));
	uint32_t old_cbar = ops->rd(ctx, VAYU_SMMU_REG_CBAR(cb_idx));

	ops->wr(ctx, VAYU_SMMU_REG_CB_SCTLR, 0u);
	ops->wr(ctx, VAYU_SMMU_REG_CBA2R(cb_idx), VAYU_SMMU_CBA2R_64_BIT);
	ops->wr(ctx, VAYU_SMMU_REG_CBAR(cb_idx), VAYU_SMMU_CBAR_STAGE_1);
	ops->wr(ctx, VAYU_SMMU_REG_CB_TTBR0_LO, (uint32_t)table_root);
	ops->wr(ctx, VAYU_SMMU_REG_CB_TTBR0_HI, (uint32_t)(table_root >> 32));
	ops->wr(ctx, VAYU_SMMU_REG_CB_TLBIASID, cb_idx);
	ops->wr(ctx, VAYU_SMMU_REG_CB_TLBSYNC, 1u);

	for (unsigned ms = 0; (ops->rd(ctx, VAYU_SMMU_REG_CB_TLBSTAT) & 1u) != 0u; ms++) {
		if (ms >= 100u) {
			ops->wr(ctx, VAYU_SMMU_REG_CB_SCTLR, old_sctlr);
			if (f39_fix) {
				ops->wr(ctx, VAYU_SMMU_REG_CBA2R(cb_idx), old_cba2r);
				ops->wr(ctx, VAYU_SMMU_REG_CBAR(cb_idx), old_cbar);
			}
			ops->free_tables(ctx);
			st->tables_allocated = false;
			return false;
		}
		ops->sleep_ms(ctx, 1u);
	}
	ops->wr(ctx, VAYU_SMMU_REG_CB_SCTLR, VAYU_SMMU_SCTLR_ON);

	bool cb_regs_ok = (ops->rd(ctx, VAYU_SMMU_REG_CB_SCTLR) & 1u) != 0u &&
	    (ops->rd(ctx, VAYU_SMMU_REG_CBAR(cb_idx)) & 0x30000u) == (VAYU_SMMU_CBAR_STAGE_1 & 0x30000u) &&
	    ops->rd(ctx, VAYU_SMMU_REG_CB_TTBR0_LO) == (uint32_t)table_root &&
	    ops->rd(ctx, VAYU_SMMU_REG_CB_TTBR0_HI) == (uint32_t)(table_root >> 32);

	uint32_t sees_masked = (1u << 31) | ((VAYU_FRPC_SID_MASK & 0x7fffu) << 16) | (VAYU_FRPC_SID & 0x7fffu);
	uint32_t sees_exact = vayu_f39_smmu_exact_smr(frpc_cb);
	uint32_t sees_used = 0;
	bool smr_ok = false;

	ops->wr(ctx, VAYU_SMMU_REG_S2CR(match), cb_idx);
	ops->wr(ctx, VAYU_SMMU_REG_SMR(match), sees_masked);
	if (cb_regs_ok &&
	    ops->rd(ctx, VAYU_SMMU_REG_SMR(match)) == sees_masked &&
	    (ops->rd(ctx, VAYU_SMMU_REG_S2CR(match)) & 0x300ffu) == cb_idx) {
		smr_ok = true;
		sees_used = sees_masked;
	} else {
		ops->wr(ctx, VAYU_SMMU_REG_S2CR(match), cb_idx);
		ops->wr(ctx, VAYU_SMMU_REG_SMR(match), sees_exact);
		if (cb_regs_ok &&
		    ops->rd(ctx, VAYU_SMMU_REG_SMR(match)) == sees_exact &&
		    (ops->rd(ctx, VAYU_SMMU_REG_S2CR(match)) & 0x300ffu) == cb_idx) {
			smr_ok = true;
			sees_used = sees_exact;
		}
	}
	if (!smr_ok) {
		ops->wr(ctx, VAYU_SMMU_REG_SMR(match), old_smr);
		ops->wr(ctx, VAYU_SMMU_REG_S2CR(match), old_s2cr);
		ops->wr(ctx, VAYU_SMMU_REG_CB_SCTLR, old_sctlr);
		if (f39_fix) {
			ops->wr(ctx, VAYU_SMMU_REG_CBA2R(cb_idx), old_cba2r);
			ops->wr(ctx, VAYU_SMMU_REG_CBAR(cb_idx), old_cbar);
			ops->wr(ctx, VAYU_SMMU_REG_CB_TLBIASID, cb_idx);
			ops->wr(ctx, VAYU_SMMU_REG_CB_TLBSYNC, 1u);
			for (unsigned ms = 0; ms < 100u && (ops->rd(ctx, VAYU_SMMU_REG_CB_TLBSTAT) & 1u) != 0u; ms++) {
				ops->sleep_ms(ctx, 1u);
			}
			ops->dsb_sy(ctx);
		}
		ops->free_tables(ctx);
		st->tables_allocated = false;
		return false;
	}

	st->on = true;
	st->match = match;
	st->context = cb_idx;
	st->old_smr = old_smr;
	st->old_s2cr = old_s2cr;
	st->old_sctlr = old_sctlr;
	st->old_cba2r = old_cba2r;
	st->old_cbar = old_cbar;
	st->active_smr = sees_used;
	st->tables_allocated = true;
	return true;
}

/*
 * frpc_smmu_cb_down() with mandatory TLBIASID + TLBSYNC + TLBSTATUS poll (100 ms cap) + dsb sy
 * BEFORE kmem_free(tables).
 */
static inline void
vayu_f39_smmu_cb_down(struct vayu_f39_smmu_cb_state *st, const struct vayu_f39_smmu_ops *ops,
    void *ctx, bool f39_fix)
{
	if (!st->on) {
		return;
	}
	ops->wr(ctx, VAYU_SMMU_REG_SMR(st->match), st->old_smr);
	ops->wr(ctx, VAYU_SMMU_REG_S2CR(st->match), st->old_s2cr);
	ops->wr(ctx, VAYU_SMMU_REG_CB_SCTLR, st->old_sctlr);
	if (f39_fix) {
		ops->wr(ctx, VAYU_SMMU_REG_CBA2R(st->context), st->old_cba2r);
		ops->wr(ctx, VAYU_SMMU_REG_CBAR(st->context), st->old_cbar);
		ops->wr(ctx, VAYU_SMMU_REG_CB_TLBIASID, st->context);
		ops->wr(ctx, VAYU_SMMU_REG_CB_TLBSYNC, 1u);
		for (unsigned ms = 0; ms < 100u && (ops->rd(ctx, VAYU_SMMU_REG_CB_TLBSTAT) & 1u) != 0u; ms++) {
			ops->sleep_ms(ctx, 1u);
		}
		ops->dsb_sy(ctx);
	}
	if (st->tables_allocated) {
		ops->free_tables(ctx);
		st->tables_allocated = false;
	}
	st->on = false;
}

/* vayu_ssc.c stall recovery: all 5 sensor SUIDs refreshed alongside registry */
enum vayu_f39_ssc_sensor {
	VAYU_SSC_REGISTRY  = 0,
	VAYU_SSC_ACCEL     = 1,
	VAYU_SSC_GYRO      = 2,
	VAYU_SSC_MAG       = 3,
	VAYU_SSC_LIGHT     = 4,
	VAYU_SSC_PROXIMITY = 5,
};

static inline size_t
vayu_f39_ssc_stall_refresh_list(bool f39_fix, enum vayu_f39_ssc_sensor out[6])
{
	out[0] = VAYU_SSC_REGISTRY;
	out[1] = VAYU_SSC_ACCEL;
	if (!f39_fix) {
		return 2u;
	}
	out[2] = VAYU_SSC_GYRO;
	out[3] = VAYU_SSC_MAG;
	out[4] = VAYU_SSC_LIGHT;
	out[5] = VAYU_SSC_PROXIMITY;
	return 6u;
}

/* =========================================================================
 * 3. NFC NXP PN553 (MiniAppleStockholm.cpp, vayu_nfc.c)
 * ========================================================================= */

#define VAYU_NFC_RF_IDLE          0u
#define VAYU_NFC_RF_DISCOVERY     1u
#define VAYU_NFC_RF_POLL_ACTIVE   2u
#define VAYU_NFC_RF_LISTEN_ACTIVE 3u

struct vayu_f39_nfc_rf {
	_Atomic uint8_t  rf_state;
	_Atomic uint32_t swallow_deact_rsp;
	_Atomic uint32_t swallow_deact_ntf;
	_Atomic uint32_t rf_retried;
	_Atomic uint32_t rf_retry_pending;
	bool             rf_listen;
	bool             bridge_rf_active;
	uint8_t          last_discover[64];
	uint32_t         last_discover_len;
	uint32_t         swallowed_rsp_count;
	uint32_t         swallowed_ntf_count;
	uint32_t         retry_09_count;
};

static inline void
vayu_f39_nfc_rf_init(struct vayu_f39_nfc_rf *rf)
{
	memset(rf, 0, sizeof(*rf));
	atomic_store_explicit(&rf->rf_state, VAYU_NFC_RF_IDLE, memory_order_release);
	atomic_store_explicit(&rf->swallow_deact_rsp, 0u, memory_order_release);
	atomic_store_explicit(&rf->swallow_deact_ntf, 0u, memory_order_release);
	atomic_store_explicit(&rf->rf_retried, 0u, memory_order_release);
	atomic_store_explicit(&rf->rf_retry_pending, 0u, memory_order_release);
}

struct vayu_f39_nfc_io {
	int  (*send_chip)(void *ctx, const uint8_t *pkt, uint32_t len);
	void (*sleep_ms)(void *ctx, uint32_t ms); /* may drive rx callbacks in unit tests */
};

/*
 * Wait up to 150 ms (75 x 2 ms) for bridgeRx() to swallow synthetic 41 06 / 61 06.
 * Always disarms any leftover swallow flags on timeout so future real packets are never eaten.
 */
static inline bool
vayu_f39_nfc_deact_and_wait(struct vayu_f39_nfc_rf *rf, const struct vayu_f39_nfc_io *io,
    void *ctx, uint8_t cur_state)
{
	static const uint8_t deact_idle[4] = { 0x21, 0x06, 0x01, 0x00 };
	atomic_store_explicit(&rf->swallow_deact_rsp, 1u, memory_order_release);
	atomic_store_explicit(&rf->swallow_deact_ntf, cur_state >= VAYU_NFC_RF_POLL_ACTIVE ? 1u : 0u,
	    memory_order_release);

	(void)io->send_chip(ctx, deact_idle, sizeof(deact_idle));

	bool drained = false;
	for (unsigned step = 0; step < 75u; step++) {
		if (atomic_load_explicit(&rf->swallow_deact_rsp, memory_order_acquire) == 0u &&
		    atomic_load_explicit(&rf->swallow_deact_ntf, memory_order_acquire) == 0u) {
			drained = true;
			break;
		}
		io->sleep_ms(ctx, 2u);
	}
	if (!drained) {
		/* Check one last time after final sleep */
		if (atomic_load_explicit(&rf->swallow_deact_rsp, memory_order_acquire) == 0u &&
		    atomic_load_explicit(&rf->swallow_deact_ntf, memory_order_acquire) == 0u) {
			drained = true;
		}
	}
	atomic_store_explicit(&rf->swallow_deact_rsp, 0u, memory_order_release);
	atomic_store_explicit(&rf->swallow_deact_ntf, 0u, memory_order_release);
	atomic_store_explicit(&rf->rf_state, VAYU_NFC_RF_IDLE, memory_order_release);
	rf->rf_listen = false;
	rf->bridge_rf_active = false;
	return drained;
}

/*
 * Host -> chip RF_DISCOVER (21 03) pre-hook.
 * Returns true if synthetic pre-deactivate ran (and sets *out_drained if wait completed cleanly).
 */
static inline bool
vayu_f39_nfc_tx_discover(struct vayu_f39_nfc_rf *rf, const struct vayu_f39_nfc_io *io,
    void *ctx, const uint8_t *pkt, uint32_t len, bool *out_drained)
{
	bool did_deact = false;
	bool drained = true;

	atomic_store_explicit(&rf->rf_retried, 0u, memory_order_release);
	atomic_store_explicit(&rf->rf_retry_pending, 0u, memory_order_release);
	if (len >= 4u && len <= sizeof(rf->last_discover)) {
		memcpy(rf->last_discover, pkt, len);
		rf->last_discover_len = len;
	} else {
		rf->last_discover_len = 0u;
	}

	uint8_t state = atomic_load_explicit(&rf->rf_state, memory_order_acquire);
	if (state != VAYU_NFC_RF_IDLE) {
		did_deact = true;
		drained = vayu_f39_nfc_deact_and_wait(rf, io, ctx, state);
	}
	bool has_listen = false;
	if (len >= 4u) {
		for (unsigned ri = 0; ri < pkt[3] && (4u + ri * 2u) < len; ri++) {
			if (pkt[4u + ri * 2u] >= 0x80u) {
				has_listen = true;
			}
		}
	}
	atomic_store_explicit(&rf->rf_state, VAYU_NFC_RF_DISCOVERY, memory_order_release);
	rf->rf_listen = has_listen;
	rf->bridge_rf_active = has_listen;
	if (out_drained != NULL) {
		*out_drained = drained;
	}
	return did_deact;
}

/*
 * Chip -> host bridgeRx() hook, called BEFORE deliverToNfcd() / answerNfcd().
 * Returns true if the packet MUST BE SWALLOWED (not delivered to nfcd).
 */
static inline bool
vayu_f39_nfc_rx_filter(struct vayu_f39_nfc_rf *rf, const struct vayu_f39_nfc_io *io,
    void *ctx, const uint8_t *pkt, uint32_t len)
{
	if (len < 4u) {
		return false;
	}
	/* 41 06: RF_DEACTIVATE_RSP */
	if (pkt[0] == 0x41u && pkt[1] == 0x06u) {
		uint32_t expected = 1u;
		if (atomic_compare_exchange_strong_explicit(&rf->swallow_deact_rsp, &expected, 0u,
		    memory_order_acq_rel, memory_order_acquire)) {
			rf->swallowed_rsp_count++;
			if (pkt[3] != 0x00u) {
				/* Rejected (e.g. already IDLE): no 61 06 NTF will follow */
				atomic_store_explicit(&rf->swallow_deact_ntf, 0u, memory_order_release);
			}
			uint32_t pend = 1u;
			if (atomic_compare_exchange_strong_explicit(&rf->rf_retry_pending, &pend, 0u,
			    memory_order_acq_rel, memory_order_acquire)) {
				if (rf->last_discover_len >= 4u && io != NULL && io->send_chip != NULL) {
					atomic_store_explicit(&rf->rf_state, VAYU_NFC_RF_DISCOVERY, memory_order_release);
					(void)io->send_chip(ctx, rf->last_discover, rf->last_discover_len);
				}
			}
			return true;
		}
		return false;
	}
	/* 61 06: RF_DEACTIVATE_NTF */
	if (pkt[0] == 0x61u && pkt[1] == 0x06u) {
		if (pkt[3] == 0x00u) {
			atomic_store_explicit(&rf->rf_state, VAYU_NFC_RF_IDLE, memory_order_release);
			rf->rf_listen = false;
			rf->bridge_rf_active = false;
		} else if (pkt[3] == 0x03u) {
			atomic_store_explicit(&rf->rf_state, VAYU_NFC_RF_DISCOVERY, memory_order_release);
			rf->bridge_rf_active = rf->rf_listen;
		}
		uint32_t expected = 1u;
		if (atomic_compare_exchange_strong_explicit(&rf->swallow_deact_ntf, &expected, 0u,
		    memory_order_acq_rel, memory_order_acquire)) {
			rf->swallowed_ntf_count++;
			return true;
		}
		return false;
	}
	/* 61 05: RF_INTF_ACTIVATED_NTF */
	if (pkt[0] == 0x61u && pkt[1] == 0x05u && len >= 7u) {
		atomic_store_explicit(&rf->rf_state,
		    pkt[6] >= 0x80u ? VAYU_NFC_RF_LISTEN_ACTIVE : VAYU_NFC_RF_POLL_ACTIVE,
		    memory_order_release);
		rf->bridge_rf_active = true;
		return false;
	}
	/* 41 03: RF_DISCOVER_RSP */
	if (pkt[0] == 0x41u && pkt[1] == 0x03u) {
		if (pkt[3] == 0x09u) {
			/* 1-shot guard on SEMANTIC_ERROR (already discovering) */
			uint32_t prev = atomic_exchange_explicit(&rf->rf_retried, 1u, memory_order_acq_rel);
			if (prev == 0u && rf->last_discover_len >= 4u && io != NULL && io->send_chip != NULL) {
				static const uint8_t deact_idle[4] = { 0x21, 0x06, 0x01, 0x00 };
				rf->retry_09_count++;
				atomic_store_explicit(&rf->swallow_deact_rsp, 1u, memory_order_release);
				atomic_store_explicit(&rf->swallow_deact_ntf, 0u, memory_order_release);
				atomic_store_explicit(&rf->rf_retry_pending, 1u, memory_order_release);
				(void)io->send_chip(ctx, deact_idle, sizeof(deact_idle));
				return true;
			}
			return false;
		}
		if (pkt[3] != 0x00u) {
			atomic_store_explicit(&rf->rf_state, VAYU_NFC_RF_IDLE, memory_order_release);
			rf->rf_listen = false;
			rf->bridge_rf_active = false;
		}
		return false;
	}
	/* 60 00: CORE_RESET_NTF */
	if (pkt[0] == 0x60u && pkt[1] == 0x00u) {
		atomic_store_explicit(&rf->rf_state, VAYU_NFC_RF_IDLE, memory_order_release);
		rf->rf_listen = false;
		rf->bridge_rf_active = false;
		return false;
	}
	return false;
}

static inline bool
vayu_f39_nfc_disconnect(struct vayu_f39_nfc_rf *rf, const struct vayu_f39_nfc_io *io, void *ctx)
{
	bool drained = true;
	uint8_t state = atomic_load_explicit(&rf->rf_state, memory_order_acquire);
	atomic_store_explicit(&rf->rf_retry_pending, 0u, memory_order_release);
	atomic_store_explicit(&rf->rf_retried, 0u, memory_order_release);
	rf->last_discover_len = 0u;
	if (state != VAYU_NFC_RF_IDLE) {
		drained = vayu_f39_nfc_deact_and_wait(rf, io, ctx, state);
	}
	return drained;
}

/* Multi-segment 21 01 Listen Mode Routing cache with overflow truncation guard */
struct vayu_f39_nfc_rt_cache {
	uint8_t  buf[252];
	uint8_t  len;
	uint16_t entries;
	bool     building;
	bool     truncated;
};

static inline void
vayu_f39_nfc_rt_reset(struct vayu_f39_nfc_rt_cache *rt)
{
	rt->len = 0u;
	rt->entries = 0u;
	rt->building = false;
	rt->truncated = false;
}

static inline void
vayu_f39_nfc_rt_ingest(struct vayu_f39_nfc_rt_cache *rt, const uint8_t *pkt, uint32_t length)
{
	if (length < 5u || pkt[2] != (uint8_t)(length - 3u)) {
		return;
	}
	uint8_t more = pkt[3];
	uint8_t num = pkt[4];
	unsigned body = (unsigned)pkt[2] - 2u;

	if (!rt->building) {
		rt->len = 2u;
		rt->buf[0] = 0u;
		rt->buf[1] = 0u;
		rt->entries = 0u;
		rt->building = true;
		rt->truncated = false;
	}
	if (!rt->truncated &&
	    (unsigned)rt->len + body <= sizeof(rt->buf) &&
	    (unsigned)rt->entries + num <= 255u) {
		if (body != 0u) {
			memcpy(rt->buf + rt->len, pkt + 5, body);
			rt->len = (uint8_t)(rt->len + body);
		}
		rt->entries = (uint16_t)(rt->entries + num);
		rt->buf[1] = (uint8_t)rt->entries;
	} else {
		rt->truncated = true;
	}
	if (more == 0u) {
		rt->building = false;
	}
}

/* Emit 61 02 NTF into `out[255]`, returning length. Emits empty 61 02 02 00 00 if truncated! */
static inline uint32_t
vayu_f39_nfc_rt_build_ntf(const struct vayu_f39_nfc_rt_cache *rt, uint8_t out[255])
{
	if (rt->len >= 2u && !rt->truncated) {
		out[0] = 0x61u;
		out[1] = 0x02u;
		out[2] = rt->len;
		memcpy(out + 3, rt->buf, rt->len);
		return 3u + rt->len;
	}
	out[0] = 0x61u;
	out[1] = 0x02u;
	out[2] = 0x02u;
	out[3] = 0x00u;
	out[4] = 0x00u;
	return 5u;
}

/* cfg09 standard 1-byte unsupported ID handling (status=0x09 with vlen==0 or bare_ids) */
static inline bool
vayu_f39_nfc_cfg09_should_seed(uint16_t id, bool bare_ids, unsigned vlen, bool cfg09_std)
{
	if (!bare_ids && vlen != 0u) {
		return false;
	}
	if (id >= 0xa000u) {
		return true;
	}
	return cfg09_std;
}

/* =========================================================================
 * 4. GNSS QMI LOC (vayu_gnss.c, vayu_gnss_qmi.h)
 * ========================================================================= */

#define VAYU_GNSS_ID_REG_EVENTS              0x0021u
#define VAYU_GNSS_ID_START                   0x0022u
#define VAYU_GNSS_ID_EVENT_POSITION_REPORT   0x0024u
#define VAYU_GNSS_ID_EVENT_INJECT_TIME_REQ   0x0028u
#define VAYU_GNSS_ID_EVENT_XTRA_REQUEST      0x0029u
#define VAYU_GNSS_ID_EVENT_ENGINE_STATE      0x002bu
#define VAYU_GNSS_ID_EVENT_FIX_SESSION_STATE 0x002cu
#define VAYU_GNSS_ID_GET_XTRA_SOURCE         0x0036u
#define VAYU_GNSS_ID_GET_XTRA_VALIDITY       0x0037u
#define VAYU_GNSS_ID_INJECT_UTC_TIME         0x0038u
#define VAYU_GNSS_ID_SET_ENGINE_LOCK         0x003au
#define VAYU_GNSS_ID_SET_OPERATION_MODE      0x004au
#define VAYU_GNSS_ID_INJECT_XTRA             0x00a7u

enum vayu_f39_gnss_route {
	VAYU_GNSS_ROUTE_NONE = 0,
	VAYU_GNSS_ROUTE_XTRA = 1,
	VAYU_GNSS_ROUTE_V02 = 2,
	VAYU_GNSS_ROUTE_POS_V02_ONLY = 3,
	VAYU_GNSS_ROUTE_POS_V02_THEN_V01 = 4,
};

/*
 * vayu_gnss.c:663-684 indication dispatch fix:
 * - Splits 0x28, 0x2b, 0x2c, 0x38, 0x3a, 0x4a out of gnss_xtra_indication() into gnss_v02_indication().
 * - Prevents v02 position report failure from falling through to v01 guess parser.
 */
static inline enum vayu_f39_gnss_route
vayu_f39_gnss_route_indication(uint16_t id, bool v02, bool f39_fix)
{
	switch (id) {
	case VAYU_GNSS_ID_GET_XTRA_VALIDITY:
	case VAYU_GNSS_ID_GET_XTRA_SOURCE:
	case VAYU_GNSS_ID_INJECT_XTRA:
	case VAYU_GNSS_ID_EVENT_XTRA_REQUEST:
		return VAYU_GNSS_ROUTE_XTRA;

	case VAYU_GNSS_ID_EVENT_INJECT_TIME_REQ:
	case VAYU_GNSS_ID_EVENT_ENGINE_STATE:
	case VAYU_GNSS_ID_EVENT_FIX_SESSION_STATE:
	case VAYU_GNSS_ID_INJECT_UTC_TIME:
	case VAYU_GNSS_ID_SET_ENGINE_LOCK:
	case VAYU_GNSS_ID_SET_OPERATION_MODE:
		if (f39_fix) {
			return v02 ? VAYU_GNSS_ROUTE_V02 : VAYU_GNSS_ROUTE_NONE;
		}
		return VAYU_GNSS_ROUTE_XTRA; /* legacy bug preserved when opt-in off */

	case VAYU_GNSS_ID_REG_EVENTS:
	case VAYU_GNSS_ID_START:
		return v02 ? VAYU_GNSS_ROUTE_V02 : VAYU_GNSS_ROUTE_NONE;

	case VAYU_GNSS_ID_EVENT_POSITION_REPORT:
		return (f39_fix && v02) ? VAYU_GNSS_ROUTE_POS_V02_ONLY : VAYU_GNSS_ROUTE_POS_V02_THEN_V01;

	default:
		return VAYU_GNSS_ROUTE_NONE;
	}
}

#define VAYU_GNSS_MIN_VALID_EPOCH_SEC 1700000000ULL

struct vayu_f39_gnss_time_state {
	bool     time_wanted;
	bool     time_injected;
	uint64_t last_attempt_ms;
	uint32_t attempts;
	uint32_t successes;
};

/*
 * Late NTP UTC time injection helper for gnss_thread() loop.
 * Retries automatically once NTP advances calendar_sec >= 1700000000.
 */
static inline bool
vayu_f39_gnss_utc_step(struct vayu_f39_gnss_time_state *st, uint64_t calendar_sec,
    uint64_t now_ms, bool v02, bool f39_fix,
    int (*inject_fn)(void *ctx, uint64_t epoch_sec), void *ctx)
{
	bool trigger = false;
	if (st->time_wanted) {
		st->time_wanted = false;
		trigger = true;
	} else if (f39_fix && v02 && !st->time_injected && calendar_sec >= VAYU_GNSS_MIN_VALID_EPOCH_SEC) {
		if (st->last_attempt_ms == 0ULL || now_ms >= st->last_attempt_ms + 5000ULL) {
			trigger = true;
		}
	}
	if (!trigger) {
		return false;
	}
	st->last_attempt_ms = now_ms == 0ULL ? 1ULL : now_ms;
	if (calendar_sec < VAYU_GNSS_MIN_VALID_EPOCH_SEC) {
		return false;
	}
	st->attempts++;
	int rc = inject_fn(ctx, calendar_sec);
	if (rc == 0) {
		st->time_injected = true;
		st->successes++;
		return true;
	}
	return false;
}

/* Wire-exact XTRA part request header check (vayu_gnss_qmi.h:1203: uint16_t size!) */
struct vayu_f39_gnss_xtra_part_req {
	uint32_t total;
	uint16_t parts;
	uint16_t part;
	uint16_t size; /* matches QMI_DATA_LEN elem_size = sizeof(uint16_t) */
	uint8_t  data[1024];
	uint32_t format;
};

_Static_assert(sizeof(((struct vayu_f39_gnss_xtra_part_req *)0)->size) == sizeof(uint16_t),
    "vayu_gnss_xtra_part_req.size must be uint16_t to match QMI_DATA_LEN");

#endif /* VAYU_I16_HW_F39_LOGIC_H */
