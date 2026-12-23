/*
 * vayu_i27_f46_13_logic.h -- Freestanding C11/C++17 logic header for Track F46-13:
 *   1. R46-02 P0-1: iOS 27 HakiosMetal shader-cache key contract (metal_cc=3 mandatory
 *      for the 917-stage metal-cache.vmc.gz; vayu_metal_turbo=1 / metal_spec_halve=1
 *      compatibility and wb_fast safety guard).
 *   2. R46-02 P0-2 & P1-4: arm64e zero-PAC binary gate (pac_ret == 0 && pac_call == 0)
 *      and AArch64 PAC instruction mnemonic classifier.
 *   3. R46-05 P0-2: vayu_en2_isolate=1 default-route suppression policy (default 0).
 *   4. R46-02 P0-5: vayu_ipa_fw_f46=1 extended firmware lookup dirs, bounded wait, and
 *      vayu-ipa-qmi S1 SMP2P wait budget (default 0 -> legacy behavior).
 *   5. R46-02 P1-6: vayu_venus_log_dedup=1 say() single-sink deduplication policy
 *      (default 0 -> legacy behavior; strictly orthogonal to SESSION_OPEN / HFI).
 *
 * Strictly freestanding: zero libc/stdlib/malloc dependencies; compiles cleanly under
 * GCC/Clang -std=c11 -ffreestanding -Wall -Wextra -Werror -Wpedantic and G++ -std=c++17.
 */
#ifndef VAYU_I27_F46_13_LOGIC_H
#define VAYU_I27_F46_13_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. R46-02 P0-1: HakiosMetal Stage Cache Key & i27 Cmdline Contract
 * ============================================================================ */

#define VAYU_F46_13_METAL_CC_I27_CACHE        3u   /* bit 0 (null-tex fold) | bit 1 (dead scratch) */
#define VAYU_F46_13_METAL_CC_NULL_TEX_BIT     1u
#define VAYU_F46_13_METAL_CC_DEAD_SCRATCH_BIT 2u

#define VAYU_F46_13_FNV_H0_INIT 0xcbf29ce484222325ULL
#define VAYU_F46_13_FNV_H1_INIT 0x84222325cbf29ce4ULL

struct vayu_f46_13_stage_key {
	uint64_t h0;
	uint64_t h1;
};

static inline void
vayu_f46_13_stage_key_init(struct vayu_f46_13_stage_key *k)
{
	k->h0 = VAYU_F46_13_FNV_H0_INIT;
	k->h1 = VAYU_F46_13_FNV_H1_INIT;
}

static inline void
vayu_f46_13_stage_key_mix(struct vayu_f46_13_stage_key *k, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	for (size_t i = 0; i < len; i++) {
		const uint8_t b = p[i];
		k->h0 = (k->h0 ^ (uint64_t)b) * 0x100000001b3ULL;
		k->h1 = (k->h1 ^ (uint64_t)b) * 0x1000193ULL + (k->h1 >> 29);
	}
}

/*
 * Exact replica of hakios-metal/src/compiler.cpp:1442-1446 stageCacheName()
 * metal_cc mixing rule. Note that metal_cc == 0 skips mixing completely,
 * whereas metal_cc != 0 mixes the 8-byte literal "metal_cc" followed by the
 * 4-byte little-endian uint32_t value. Runtime tuning knobs (vayu_metal_turbo,
 * metal_spec_halve, metal_fps, vayu_metal_fg_prio) are NEVER mixed.
 */
static inline void
vayu_f46_13_stage_key_mix_metal_cc(struct vayu_f46_13_stage_key *k, uint32_t metal_cc)
{
	if (metal_cc != 0u) {
		static const uint8_t tag[8] = { 'm', 'e', 't', 'a', 'l', '_', 'c', 'c' };
		uint8_t le[4];
		le[0] = (uint8_t)(metal_cc & 0xffu);
		le[1] = (uint8_t)((metal_cc >> 8) & 0xffu);
		le[2] = (uint8_t)((metal_cc >> 16) & 0xffu);
		le[3] = (uint8_t)((metal_cc >> 24) & 0xffu);
		vayu_f46_13_stage_key_mix(k, tag, sizeof(tag));
		vayu_f46_13_stage_key_mix(k, le, sizeof(le));
	}
}

static inline bool
vayu_f46_13_stage_keys_equal(struct vayu_f46_13_stage_key a, struct vayu_f46_13_stage_key b)
{
	return a.h0 == b.h0 && a.h1 == b.h1;
}

/* Freestanding whole-token key=value parser for kernel boot-args. */
static inline bool
vayu_f46_13_find_u32_arg(const char *cmdline, const char *key, uint32_t *out)
{
	size_t key_len = 0;
	const char *p = cmdline;

	if (cmdline == NULL || key == NULL) {
		return false;
	}
	while (key[key_len] != '\0') {
		key_len++;
	}
	if (key_len == 0u) {
		return false;
	}
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
			p++;
		}
		size_t tok_len = (size_t)(p - tok);
		if (tok_len > key_len + 1u && tok[key_len] == '=') {
			bool match = true;
			for (size_t i = 0; i < key_len; i++) {
				if (tok[i] != key[i]) {
					match = false;
					break;
				}
			}
			if (match) {
				const char *v = tok + key_len + 1u;
				const char *end = tok + tok_len;
				uint64_t acc = 0;
				uint32_t base = 10u;
				if (v + 2 <= end && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
					base = 16u;
					v += 2;
				}
				if (v >= end) {
					continue;
				}
				bool ok = true;
				while (v < end) {
					uint32_t d;
					if (*v >= '0' && *v <= '9') {
						d = (uint32_t)(*v - '0');
					} else if (base == 16u && *v >= 'a' && *v <= 'f') {
						d = (uint32_t)(*v - 'a') + 10u;
					} else if (base == 16u && *v >= 'A' && *v <= 'F') {
						d = (uint32_t)(*v - 'A') + 10u;
					} else {
						ok = false;
						break;
					}
					acc = acc * (uint64_t)base + (uint64_t)d;
					if (acc > 0xffffffffULL) {
						acc = 0xffffffffULL;
					}
					v++;
				}
				if (ok) {
					if (out != NULL) {
						*out = (uint32_t)acc;
					}
					return true;
				}
			}
		}
	}
	return false;
}

enum vayu_f46_13_metal_cache_status {
	VAYU_METAL_CACHE_OK = 0,
	VAYU_METAL_CACHE_ERR_MISSING_CC3 = 1,       /* metal_cc != 3 -> 0% hit on 917-stage seed */
	VAYU_METAL_CACHE_ERR_TURBO_NO_WB_FAST = 2,  /* vayu_metal_turbo=1 without wb_fast/f43 */
	VAYU_METAL_CACHE_ERR_BAD_CMDLINE = 3
};

struct vayu_f46_13_metal_audit {
	uint32_t metal_cc;
	bool     has_metal_cc;
	bool     wb_fast_effective;
	bool     turbo_on;
	bool     spec_halve_on;
	bool     fg_prio_on;
	bool     cache_key_matches_917_seed;
	enum vayu_f46_13_metal_cache_status status;
};

static inline struct vayu_f46_13_metal_audit
vayu_f46_13_audit_i27_metal_cmdline(const char *cmdline)
{
	struct vayu_f46_13_metal_audit r;
	uint32_t v = 0;

	r.metal_cc = 0u;
	r.has_metal_cc = false;
	r.wb_fast_effective = false;
	r.turbo_on = false;
	r.spec_halve_on = false;
	r.fg_prio_on = false;
	r.cache_key_matches_917_seed = false;
	r.status = VAYU_METAL_CACHE_ERR_BAD_CMDLINE;

	if (cmdline == NULL) {
		return r;
	}

	if (vayu_f46_13_find_u32_arg(cmdline, "metal_cc", &v)) {
		r.has_metal_cc = true;
		r.metal_cc = v;
	}
	r.cache_key_matches_917_seed = (r.has_metal_cc && r.metal_cc == VAYU_F46_13_METAL_CC_I27_CACHE);

	/* vayu_metal_wb_fast=0 explicitly overrides vayu_i27_f43=1; absent defaults to f43 */
	if (vayu_f46_13_find_u32_arg(cmdline, "vayu_metal_wb_fast", &v)) {
		r.wb_fast_effective = (v != 0u);
	} else if (vayu_f46_13_find_u32_arg(cmdline, "vayu_i27_f43", &v)) {
		r.wb_fast_effective = (v != 0u);
	}

	if (vayu_f46_13_find_u32_arg(cmdline, "vayu_metal_turbo", &v)) {
		r.turbo_on = (v != 0u);
	}
	if (vayu_f46_13_find_u32_arg(cmdline, "metal_spec_halve", &v)) {
		r.spec_halve_on = (v != 0u);
	}
	if (vayu_f46_13_find_u32_arg(cmdline, "vayu_metal_fg_prio", &v)) {
		r.fg_prio_on = (v != 0u);
	}

	if (!r.cache_key_matches_917_seed) {
		r.status = VAYU_METAL_CACHE_ERR_MISSING_CC3;
	} else if (r.turbo_on && !r.wb_fast_effective) {
		r.status = VAYU_METAL_CACHE_ERR_TURBO_NO_WB_FAST;
	} else {
		r.status = VAYU_METAL_CACHE_OK;
	}
	return r;
}

/* ============================================================================
 * 2. R46-02 P0-2 & P1-4: arm64e Zero-PAC Audit Gate (pac_ret=0, pac_call=0)
 * ============================================================================ */

enum vayu_f46_13_pac_kind {
	VAYU_PAC_NONE = 0,
	VAYU_PAC_RET  = 1,
	VAYU_PAC_CALL = 2
};

static inline bool
vayu_f46_13_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *b != '\0') {
		if (*a != *b) {
			return false;
		}
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static inline enum vayu_f46_13_pac_kind
vayu_f46_13_classify_pac_mnemonic(const char *mnem)
{
	if (mnem == NULL) {
		return VAYU_PAC_NONE;
	}
	/* Return-signing / return-auth / instruction-pointer PAC */
	if (vayu_f46_13_streq(mnem, "pacibsp") ||
	    vayu_f46_13_streq(mnem, "paciasp") ||
	    vayu_f46_13_streq(mnem, "pacib")   ||
	    vayu_f46_13_streq(mnem, "pacia")   ||
	    vayu_f46_13_streq(mnem, "pacibz")  ||
	    vayu_f46_13_streq(mnem, "paciaz")  ||
	    vayu_f46_13_streq(mnem, "pacib1716") ||
	    vayu_f46_13_streq(mnem, "pacia1716") ||
	    vayu_f46_13_streq(mnem, "autibsp") ||
	    vayu_f46_13_streq(mnem, "autiasp") ||
	    vayu_f46_13_streq(mnem, "autib")   ||
	    vayu_f46_13_streq(mnem, "autia")   ||
	    vayu_f46_13_streq(mnem, "autibz")  ||
	    vayu_f46_13_streq(mnem, "autiaz")  ||
	    vayu_f46_13_streq(mnem, "autib1716") ||
	    vayu_f46_13_streq(mnem, "autia1716") ||
	    vayu_f46_13_streq(mnem, "retab")   ||
	    vayu_f46_13_streq(mnem, "retaa")) {
		return VAYU_PAC_RET;
	}
	/* Call / branch / data-pointer / strip PAC */
	if (vayu_f46_13_streq(mnem, "blraa")   ||
	    vayu_f46_13_streq(mnem, "blrab")   ||
	    vayu_f46_13_streq(mnem, "blraaz")  ||
	    vayu_f46_13_streq(mnem, "blrabz")  ||
	    vayu_f46_13_streq(mnem, "braa")    ||
	    vayu_f46_13_streq(mnem, "brab")    ||
	    vayu_f46_13_streq(mnem, "braaz")   ||
	    vayu_f46_13_streq(mnem, "brabz")   ||
	    vayu_f46_13_streq(mnem, "pacda")   ||
	    vayu_f46_13_streq(mnem, "pacdb")   ||
	    vayu_f46_13_streq(mnem, "pacdza")  ||
	    vayu_f46_13_streq(mnem, "pacdzb")  ||
	    vayu_f46_13_streq(mnem, "autda")   ||
	    vayu_f46_13_streq(mnem, "autdb")   ||
	    vayu_f46_13_streq(mnem, "autdza")  ||
	    vayu_f46_13_streq(mnem, "autdzb")  ||
	    vayu_f46_13_streq(mnem, "pacga")   ||
	    vayu_f46_13_streq(mnem, "xpaci")   ||
	    vayu_f46_13_streq(mnem, "xpacd")   ||
	    vayu_f46_13_streq(mnem, "xpaclri") ||
	    vayu_f46_13_streq(mnem, "ldraa")   ||
	    vayu_f46_13_streq(mnem, "ldrab")   ||
	    vayu_f46_13_streq(mnem, "eretaa")  ||
	    vayu_f46_13_streq(mnem, "eretab")) {
		return VAYU_PAC_CALL;
	}
	return VAYU_PAC_NONE;
}

static inline bool
vayu_f46_13_pac_binary_pass(bool is_arm64e, uint32_t pac_ret, uint32_t pac_call, bool codesign_ok)
{
	return is_arm64e && pac_ret == 0u && pac_call == 0u && codesign_ok;
}

/* ============================================================================
 * 3. R46-05 P0-2: vayu_en2_isolate=1 Policy (vayu_usbnet_ecm.c)
 * ============================================================================ */

static inline bool
vayu_f46_13_en2_isolate_active(uint32_t en2_isolate_arg)
{
	return en2_isolate_arg != 0u;
}

static inline bool
vayu_f46_13_en2_should_add_default_route(uint32_t en2_isolate_arg)
{
	/* Default 0 -> legacy behavior (install 0.0.0.0/0 via 10.11.0.1).
	 * Non-zero (=1) -> isolated: 10.11.0.0/24 stays local, NO default route. */
	return !vayu_f46_13_en2_isolate_active(en2_isolate_arg);
}

/* ============================================================================
 * 4. R46-02 P0-5: IPA Firmware Probe / Search Order & QMI SMP2P Wait Policy
 * ============================================================================ */

#define VAYU_F46_13_IPA_FW_DIRS_LEGACY     3u
#define VAYU_F46_13_IPA_FW_DIRS_EXTENDED   5u
#define VAYU_F46_13_IPA_FW_POLL_MS         250u
#define VAYU_F46_13_IPA_FW_WAIT_DEFAULT_MS 5000u
#define VAYU_F46_13_IPA_FW_WAIT_MAX_MS     30000u
#define VAYU_F46_13_IPA_QMI_SMP2P_LEGACY_MS 5000u
#define VAYU_F46_13_IPA_QMI_SMP2P_F46_MS    15000u

static inline uint32_t
vayu_f46_13_ipa_fw_dir_count(bool ipa_fw_f46)
{
	return ipa_fw_f46 ? VAYU_F46_13_IPA_FW_DIRS_EXTENDED : VAYU_F46_13_IPA_FW_DIRS_LEGACY;
}

static inline const char *
vayu_f46_13_ipa_fw_dir_at(uint32_t idx, bool ipa_fw_f46)
{
	static const char *const dirs[VAYU_F46_13_IPA_FW_DIRS_EXTENDED] = {
		"/fw",
		"/private/bootstrap/fw",
		"/redwood/fw",
		"/private/var/hakios/fw",
		"/private/bootstrap/share/fw"
	};
	if (idx >= vayu_f46_13_ipa_fw_dir_count(ipa_fw_f46)) {
		return NULL;
	}
	return dirs[idx];
}

static inline uint32_t
vayu_f46_13_ipa_fw_wait_ms(bool ipa_fw_f46, bool has_explicit_wait, uint32_t explicit_ms)
{
	if (!ipa_fw_f46) {
		return 0u;
	}
	uint32_t ms = has_explicit_wait ? explicit_ms : VAYU_F46_13_IPA_FW_WAIT_DEFAULT_MS;
	if (ms > VAYU_F46_13_IPA_FW_WAIT_MAX_MS) {
		ms = VAYU_F46_13_IPA_FW_WAIT_MAX_MS;
	}
	return ms;
}

static inline uint32_t
vayu_f46_13_ipa_qmi_smp2p_wait_ms(bool ipa_fw_f46)
{
	return ipa_fw_f46 ? VAYU_F46_13_IPA_QMI_SMP2P_F46_MS : VAYU_F46_13_IPA_QMI_SMP2P_LEGACY_MS;
}

/* ============================================================================
 * 5. R46-02 P1-6: vayu_venus.c say() Log-Sink Deduplication Policy
 * ============================================================================ */

enum vayu_f46_13_venus_log_sink {
	VAYU_VENUS_LOG_LEGACY_BOTH = 0,  /* g_leaving=0, dedup=0: loader_log_putc + printf (legacy) */
	VAYU_VENUS_LOG_PRINTF_ONLY = 1,  /* g_leaving=0, dedup=1: printf only (sweet_log_append handles loader_log) */
	VAYU_VENUS_LOG_LOADER_ONLY = 2   /* g_leaving=1: loader_log_line only (interrupts off, no printf) */
};

static inline enum vayu_f46_13_venus_log_sink
vayu_f46_13_venus_log_sink_pick(bool g_leaving, bool log_dedup_on)
{
	if (g_leaving) {
		return VAYU_VENUS_LOG_LOADER_ONLY;
	}
	if (log_dedup_on) {
		return VAYU_VENUS_LOG_PRINTF_ONLY;
	}
	return VAYU_VENUS_LOG_LEGACY_BOTH;
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_I27_F46_13_LOGIC_H */
