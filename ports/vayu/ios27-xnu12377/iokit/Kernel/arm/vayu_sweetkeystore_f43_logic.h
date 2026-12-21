/*
 * vayu_sweetkeystore_f43_logic.h -- Pure freestanding C11/C++17 state machine for
 * iOS 27 (XNU-12377) SweetKeyStore Goodix GF3626 Touch ID parity (Round f43 / F43-07).
 *
 * Target: POCO X3 Pro (vayu, SM8150), iOS 27 (24A446, arm64e).
 *
 * Guarantees:
 *   1. Strictly opt-in behind vayu_bio27=1 (default 0). When vayu_bio27=0,
 *      SweetKeyStore behaves 100% identically to upstream (kHK* selectors return
 *      kIOReturnUnsupported, sweetspeed&0x400000 no-passcode contract unchanged).
 *   2. Exact MiniAppleKeyStore.cpp kHK* selector ABI:
 *        0x100 kHKChangeSecret  (root-only; requires vayu_passcode=1)
 *        0x101 kHKCopyBlob      (opaque passcode metadata blob)
 *        0x102 kHKStatus        (5-scalar ABI [hasPasscode, lockState, failedAttempts,
 *                                secondsBlocked, generation], plus optional extended
 *                                scalars [bioState, wireLockoutState] when caller
 *                                provides scalarOutputCount >= 7)
 *        0x103 kHKBioUnlock     (root-only UID==0 gate FIRST before reading state;
 *                                F42-09 bioUnlockF41Enabled() no-passcode guard;
 *                                BioUnlocked (7) 15s TTL + nil-passcode promotion)
 *   3. Preserves sweetspeed&0x400000 existing no-passcode contract completely when
 *      no passcode is configured (ss=0x6, sls=3 Disabled, lock=no-op success).
 *   4. Safe hardware alias vayu_bio27_hw=1 (default 0) for vayu_fp.c / MiniAppleBiometric.cpp:
 *      vayu_bio27=1 alone NEVER activates QUP/GPIO/QSEECOM; vayu_bio27_hw=1 maps only to
 *      read-only level 1; QSEECOM runs ONLY when explicitly requested via
 *      vayu_fp_real=3 vayu_fp_qsee=1.
 *   5. Zero dynamic allocation, zero kernel-only headers, zero plaintext secret retention
 *      (HMAC-SHA256 keyed verifier + constant-time comparison).
 */
#ifndef _VAYU_SWEETKEYSTORE_F43_LOGIC_H_
#define _VAYU_SWEETKEYSTORE_F43_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Selectors (exact match to MiniAppleKeyStore.cpp & SweetKeyStore.cpp) ---- */

#define VAYU_SKS_SEL_OPEN                 0x00u
#define VAYU_SKS_SEL_GET_LOCK_STATE       0x07u
#define VAYU_SKS_SEL_LOCK_DEVICE          0x08u
#define VAYU_SKS_SEL_UNLOCK_DEVICE        0x09u
#define VAYU_SKS_SEL_GET_DEVICE_STATE     0x11u /* 17 */
#define VAYU_SKS_SEL_ASSERT_HOLD          0x1au /* 26 */
#define VAYU_SKS_SEL_LOCK_DEVICE_NOW      0x20u /* 32 */
#define VAYU_SKS_SEL_GET_EXT_DEVICE_STATE 0x23u /* 35 */
#define VAYU_SKS_SEL_VERIFY_PASSWORD      0x2au /* 42 */
#define VAYU_SKS_SEL_ASSERT_PROMOTE       0x64u /* 100 */
#define VAYU_SKS_SEL_ASSERT_CONSUME       0x65u /* 101 */

/* Port-owned kHK* selectors (exact MiniAppleKeyStore.cpp numbering) */
#define VAYU_SKS_SEL_HK_CHANGE_SECRET     0x100u
#define VAYU_SKS_SEL_HK_COPY_BLOB         0x101u
#define VAYU_SKS_SEL_HK_STATUS            0x102u
#define VAYU_SKS_SEL_HK_BIO_UNLOCK        0x103u

/* ---- IOReturn codes (exact XNU mach/IOReturn.h values) ---- */

#define VAYU_SKS_RET_OK                   ((int32_t)0x00000000u)
#define VAYU_SKS_RET_NOT_PRIVILEGED       ((int32_t)0xe00002c1u) /* kIOReturnNotPrivileged (EPERM) */
#define VAYU_SKS_RET_BAD_ARGUMENT         ((int32_t)0xe00002c2u) /* kIOReturnBadArgument */
#define VAYU_SKS_RET_NO_SPACE             ((int32_t)0xe00002c4u) /* kIOReturnNoSpace */
#define VAYU_SKS_RET_UNSUPPORTED          ((int32_t)0xe00002c7u) /* kIOReturnUnsupported */
#define VAYU_SKS_RET_NOT_READABLE         ((int32_t)0xe00002ceu) /* kIOReturnNotReadable (kAKSWrongPasscode) */
#define VAYU_SKS_RET_NOT_PERMITTED        ((int32_t)0xe00002e2u) /* kIOReturnNotPermitted (kAKSBlocked) */
#define VAYU_SKS_RET_NOT_FOUND            ((int32_t)0xe00002f0u) /* kIOReturnNotFound */

/* ---- General interest notification message codes ---- */

#define VAYU_SKS_MSG_STATUS_CHANGED       0xe3ffd00du
#define VAYU_SKS_MSG_FIRST_UNLOCK         0xe3ffd00fu

/* ---- Keybag state flags ("ss" and kAKSGetLockState) ---- */

#define VAYU_SKS_STATE_LOCKED             0x1u
#define VAYU_SKS_STATE_NOPASSCODE         0x2u
#define VAYU_SKS_STATE_UNLOCKED_ONCE      0x4u

/* ---- Lock state values ("sls" and kHKStatus out[1]) ---- */

#define VAYU_SKS_LOCK_UNLOCKED            0u
#define VAYU_SKS_LOCK_LOCKED              1u
#define VAYU_SKS_LOCK_DISABLED            3u
#define VAYU_SKS_LOCK_BIO_UNLOCKED        7u /* F41-03: kAKSLockBioUnlocked */

/* ---- Bio state summary (extended kHKStatus out[5]) ---- */

#define VAYU_SKS_BIO_STATE_DISABLED       0u
#define VAYU_SKS_BIO_STATE_READY          1u
#define VAYU_SKS_BIO_STATE_BIO_UNLOCKED   2u
#define VAYU_SKS_BIO_STATE_BFU_REQUIRED   3u
#define VAYU_SKS_BIO_STATE_BLOCKED        4u

/* ---- BiometricKit wire lockout bitmasks (F41-03 BKDevice contract) ---- */

#define VAYU_SKS_WIRE_LOCKOUT_NONE         0x208ULL /* bit3 (token valid) | bit9 -> BK 1 -> SBUI 0 */
#define VAYU_SKS_WIRE_LOCKOUT_AFTER_REBOOT 0x210ULL /* bit4 | bit9 -> BK 2 -> SBUI 4 */
#define VAYU_SKS_WIRE_LOCKOUT_BIO_LOCKOUT  0x204ULL /* bit2 | bit9 -> BK 4 -> SBUI 2 */

/* ---- Timing, limits & wire structures ---- */

#define VAYU_SKS_NSEC_PER_SEC             1000000000ULL
#define VAYU_SKS_BIO_UNLOCK_TTL_NS        (15ULL * VAYU_SKS_NSEC_PER_SEC)
#define VAYU_SKS_HK_CHANGE_MAGIC          0x484b6373u /* 'HKcs' */
#define VAYU_SKS_MAX_SECRET               256u
#define VAYU_SKS_MAX_BLOB                 2048u
#define VAYU_SKS_MAX_UNLOCK_ATTEMPTS      10u
#define VAYU_SKS_SPEED_AKS_NOPASSCODE     0x400000u

struct vayu_sks_hk_change_secret {
	uint32_t magic;
	uint32_t old_length;
	uint32_t new_length;
	uint32_t blob_length;
};

struct vayu_sks_config {
	bool bio27_enabled;           /* vayu_bio27=1 (master F43-07 gate; default false) */
	bool bio_unlock_f41_enabled;  /* vayu_bio_unlock_f41=1 (sls=7 + nil-passcode + F42-09 guard) */
	bool bio_unlock_enabled;      /* vayu_bio_unlock=1 (legacy unlock alias) */
	bool passcode_enabled;        /* vayu_passcode=1 (allows kHKChangeSecret passcode storage) */
	bool bio_bfu_ok;              /* resolved BFU policy with strict vayu_bio_bfu_ok=0 override */
	bool nopasscode_contract;     /* (sweet_speed_flags & 0x400000) != 0 */
};

struct vayu_sks_state {
	bool     has_passcode;
	bool     locked;
	bool     unlocked_once;
	bool     bio_unlocked;
	bool     notify_state;
	uint64_t bio_unlocked_until_ns;
	uint64_t blocked_until_ns;
	uint32_t failed_attempts;
	uint32_t grace_period;
	uint64_t generation;
	uint8_t  salt[16];
	uint8_t  verifier[32];        /* HMAC-SHA256(salt, passcode); plaintext never kept */
	uint32_t blob_length;
	uint8_t  blob[VAYU_SKS_MAX_BLOB];
};

/* ---- Safe hardware alias resolver for vayu_fp.c & MiniAppleBiometric.cpp ---- */

/*
 * Resolves effective vayu_fp_real level for iOS 27:
 *   - Requires vayu27=1.
 *   - Explicit vayu_fp_real=N (N != 0) always wins (QSEECOM only at N >= 3 with vayu_fp_qsee=1).
 *   - Explicit vayu_bio27_hw=1 (default 0) aliases ONLY to level 1 (read-only SE3/GPIO probe,
 *     ZERO SPI transfer, ZERO GPIO reset, ZERO QSEECOM/SMC).
 *   - vayu_bio27=1 alone (without vayu_bio27_hw=1 or vayu_fp_real=N) resolves to 0.
 */
static inline uint32_t
vayu_bio27_resolve_fp_level(bool vayu27, uint32_t fp_real, uint32_t bio27_hw)
{
	if (!vayu27) {
		return 0u;
	}
	if (fp_real != 0u) {
		return fp_real;
	}
	if (bio27_hw != 0u) {
		return 1u;
	}
	return 0u;
}

/* ---- Boot-arg config resolution (F42-09 strict BFU precedence) ---- */

static inline struct vayu_sks_config
vayu_sks_resolve_config(uint32_t bio27, uint32_t bio_unlock_f41, uint32_t bio_unlock,
    uint32_t passcode, bool has_bfu_arg, uint32_t bfu_arg_val, uint32_t sweet_speed_flags)
{
	struct vayu_sks_config cfg;
	memset(&cfg, 0, sizeof(cfg));

	cfg.bio27_enabled = (bio27 != 0u);
	cfg.bio_unlock_f41_enabled = (bio_unlock_f41 != 0u);
	cfg.bio_unlock_enabled = (bio_unlock != 0u);
	cfg.passcode_enabled = (passcode != 0u);
	cfg.nopasscode_contract = ((sweet_speed_flags & VAYU_SKS_SPEED_AKS_NOPASSCODE) != 0u);

	/*
	 * F42-09 BFU precedence: explicit vayu_bio_bfu_ok=0 ALWAYS forces strict post-reboot BFU
	 * lock even when vayu_bio_unlock_f41=1 is set.
	 */
	if (has_bfu_arg) {
		cfg.bio_bfu_ok = (bfu_arg_val != 0u);
	} else {
		cfg.bio_bfu_ok = cfg.bio_unlock_f41_enabled;
	}
	return cfg;
}

/* ---- Compact freestanding SHA-256 & HMAC-SHA256 for secret verifier ---- */

static inline uint32_t
vayu_sks_rotr32(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32u - n));
}

static inline uint32_t
vayu_sks_load_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void
vayu_sks_store_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static inline void
vayu_sks_sha256_compress(uint32_t state[8], const uint8_t block[64])
{
	static const uint32_t k[64] = {
		0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
		0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
		0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
		0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
		0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
		0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
		0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
		0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
		0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
		0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
		0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
		0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
		0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
		0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
		0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
	};
	uint32_t w[64];
	uint32_t a, b, c, d, e, f, g, h;

	for (unsigned i = 0; i < 16u; i++) {
		w[i] = vayu_sks_load_be32(block + i * 4u);
	}
	for (unsigned i = 16u; i < 64u; i++) {
		uint32_t s0 = vayu_sks_rotr32(w[i - 15u], 7u) ^ vayu_sks_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
		uint32_t s1 = vayu_sks_rotr32(w[i - 2u], 17u) ^ vayu_sks_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
		w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
	}
	a = state[0]; b = state[1]; c = state[2]; d = state[3];
	e = state[4]; f = state[5]; g = state[6]; h = state[7];
	for (unsigned i = 0; i < 64u; i++) {
		uint32_t S1 = vayu_sks_rotr32(e, 6u) ^ vayu_sks_rotr32(e, 11u) ^ vayu_sks_rotr32(e, 25u);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + k[i] + w[i];
		uint32_t S0 = vayu_sks_rotr32(a, 2u) ^ vayu_sks_rotr32(a, 13u) ^ vayu_sks_rotr32(a, 22u);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;

		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
	state[4] += e; state[5] += f; state[6] += g; state[7] += h;
	memset(w, 0, sizeof(w));
}

static inline void
vayu_sks_sha256_two(const uint8_t *p1, size_t n1, const uint8_t *p2, size_t n2, uint8_t out[32])
{
	uint32_t st[8] = {
		0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
		0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
	};
	uint8_t buf[64];
	size_t used = 0;
	uint64_t total_bits = ((uint64_t)n1 + (uint64_t)n2) * 8ULL;

	const uint8_t *parts[2] = { p1, p2 };
	size_t lens[2] = { n1, n2 };
	for (unsigned idx = 0; idx < 2u; idx++) {
		const uint8_t *src = parts[idx];
		size_t rem = lens[idx];
		while (rem > 0u) {
			size_t take = 64u - used;
			if (take > rem) {
				take = rem;
			}
			memcpy(buf + used, src, take);
			used += take;
			src += take;
			rem -= take;
			if (used == 64u) {
				vayu_sks_sha256_compress(st, buf);
				used = 0u;
			}
		}
	}
	buf[used++] = 0x80u;
	if (used > 56u) {
		memset(buf + used, 0, 64u - used);
		vayu_sks_sha256_compress(st, buf);
		used = 0u;
	}
	memset(buf + used, 0, 56u - used);
	vayu_sks_store_be32(buf + 56u, (uint32_t)(total_bits >> 32));
	vayu_sks_store_be32(buf + 60u, (uint32_t)total_bits);
	vayu_sks_sha256_compress(st, buf);

	for (unsigned i = 0; i < 8u; i++) {
		vayu_sks_store_be32(out + i * 4u, st[i]);
	}
	memset(buf, 0, sizeof(buf));
	memset(st, 0, sizeof(st));
}

static inline void
vayu_sks_hmac_sha256(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t out[32])
{
	uint8_t ipad[64];
	uint8_t opad[64];
	uint8_t inner[32];

	memset(ipad, 0x36, sizeof(ipad));
	memset(opad, 0x5c, sizeof(opad));
	for (unsigned i = 0; i < 16u; i++) {
		ipad[i] ^= key[i];
		opad[i] ^= key[i];
	}
	vayu_sks_sha256_two(ipad, sizeof(ipad), msg, len, inner);
	vayu_sks_sha256_two(opad, sizeof(opad), inner, sizeof(inner), out);
	memset(ipad, 0, sizeof(ipad));
	memset(opad, 0, sizeof(opad));
	memset(inner, 0, sizeof(inner));
}

static inline bool
vayu_sks_ct_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
	uint8_t diff = 0u;
	for (size_t i = 0; i < len; i++) {
		diff |= (uint8_t)(a[i] ^ b[i]);
	}
	return diff == 0u;
}

static inline void
vayu_sks_zero(void *ptr, size_t len)
{
	volatile uint8_t *p = (volatile uint8_t *)ptr;
	for (size_t i = 0; i < len; i++) {
		p[i] = 0u;
	}
}

/* ---- Core state machine helpers ---- */

static inline void
vayu_sks_init(struct vayu_sks_state *st)
{
	if (st == NULL) {
		return;
	}
	memset(st, 0, sizeof(*st));
	st->unlocked_once = true;
}

static inline uint32_t
vayu_sks_delay_after(uint32_t failed_attempts)
{
	if (failed_attempts < 5u) {
		return 0u;
	}
	if (failed_attempts == 5u) {
		return 60u;
	}
	if (failed_attempts == 6u) {
		return 300u;
	}
	if (failed_attempts == 7u) {
		return 900u;
	}
	return 3600u;
}

static inline uint32_t
vayu_sks_seconds_blocked(struct vayu_sks_state *st, uint64_t now_ns)
{
	if (st == NULL || st->blocked_until_ns == 0u) {
		return 0u;
	}
	if (now_ns >= st->blocked_until_ns) {
		st->blocked_until_ns = 0u;
		return 0u;
	}
	uint64_t rem_ns = st->blocked_until_ns - now_ns;
	uint64_t secs = (rem_ns + VAYU_SKS_NSEC_PER_SEC - 1ULL) / VAYU_SKS_NSEC_PER_SEC;
	return secs > 0xffffffffULL ? 0xffffffffu : (uint32_t)secs;
}

static inline bool
vayu_sks_bio_unlocked_active(struct vayu_sks_state *st, const struct vayu_sks_config *cfg, uint64_t now_ns)
{
	if (st == NULL || cfg == NULL) {
		return false;
	}
	if (!cfg->bio27_enabled || !cfg->bio_unlock_f41_enabled ||
	    !st->has_passcode || st->locked || !st->bio_unlocked) {
		return false;
	}
	if (st->bio_unlocked_until_ns == 0u || now_ns >= st->bio_unlocked_until_ns) {
		st->bio_unlocked = false;
		st->bio_unlocked_until_ns = 0u;
		return false;
	}
	return true;
}

static inline uint32_t
vayu_sks_state_flags(struct vayu_sks_state *st, const struct vayu_sks_config *cfg, uint64_t now_ns)
{
	uint32_t flags = 0u;

	if (st == NULL || cfg == NULL || !st->has_passcode) {
		return (cfg != NULL && cfg->nopasscode_contract)
		    ? (VAYU_SKS_STATE_NOPASSCODE | VAYU_SKS_STATE_UNLOCKED_ONCE)
		    : VAYU_SKS_STATE_UNLOCKED_ONCE;
	}
	if (st->locked) {
		flags |= VAYU_SKS_STATE_LOCKED;
	}
	if (st->unlocked_once || (cfg->bio_unlock_enabled && vayu_sks_seconds_blocked(st, now_ns) == 0u)) {
		flags |= VAYU_SKS_STATE_UNLOCKED_ONCE;
	}
	return flags;
}

static inline uint32_t
vayu_sks_lock_state(const struct vayu_sks_state *st, const struct vayu_sks_config *cfg)
{
	if (st == NULL || !st->has_passcode) {
		return (cfg != NULL && cfg->nopasscode_contract)
		    ? VAYU_SKS_LOCK_DISABLED
		    : VAYU_SKS_LOCK_UNLOCKED;
	}
	return st->locked ? VAYU_SKS_LOCK_LOCKED : VAYU_SKS_LOCK_UNLOCKED;
}

static inline uint32_t
vayu_sks_lock_state_extended(struct vayu_sks_state *st, const struct vayu_sks_config *cfg, uint64_t now_ns)
{
	if (st == NULL || !st->has_passcode) {
		return vayu_sks_lock_state(st, cfg);
	}
	if (st->locked) {
		return VAYU_SKS_LOCK_LOCKED;
	}
	if (vayu_sks_bio_unlocked_active(st, cfg, now_ns)) {
		return VAYU_SKS_LOCK_BIO_UNLOCKED;
	}
	return VAYU_SKS_LOCK_UNLOCKED;
}

static inline uint32_t
vayu_sks_bio_state(struct vayu_sks_state *st, const struct vayu_sks_config *cfg, uint64_t now_ns)
{
	if (st == NULL || cfg == NULL || !cfg->bio27_enabled) {
		return VAYU_SKS_BIO_STATE_DISABLED;
	}
	if (vayu_sks_seconds_blocked(st, now_ns) > 0u) {
		return VAYU_SKS_BIO_STATE_BLOCKED;
	}
	if (st->has_passcode && (vayu_sks_state_flags(st, cfg, now_ns) & VAYU_SKS_STATE_UNLOCKED_ONCE) == 0u) {
		return VAYU_SKS_BIO_STATE_BFU_REQUIRED;
	}
	if (vayu_sks_bio_unlocked_active(st, cfg, now_ns)) {
		return VAYU_SKS_BIO_STATE_BIO_UNLOCKED;
	}
	return VAYU_SKS_BIO_STATE_READY;
}

static inline uint64_t
vayu_sks_wire_lockout_state(struct vayu_sks_state *st, const struct vayu_sks_config *cfg, uint64_t now_ns)
{
	if (st == NULL || cfg == NULL || !cfg->bio27_enabled) {
		return 0ULL;
	}
	if (vayu_sks_seconds_blocked(st, now_ns) > 0u) {
		return VAYU_SKS_WIRE_LOCKOUT_BIO_LOCKOUT;
	}
	if (st->has_passcode && (vayu_sks_state_flags(st, cfg, now_ns) & VAYU_SKS_STATE_UNLOCKED_ONCE) == 0u) {
		return VAYU_SKS_WIRE_LOCKOUT_AFTER_REBOOT;
	}
	return VAYU_SKS_WIRE_LOCKOUT_NONE;
}

/* ---- Selector handlers ---- */

/*
 * kHKStatus (0x102):
 *   Requires vayu_bio27=1; otherwise returns kIOReturnUnsupported.
 *   Fills exact 5-scalar MiniAppleKeyStore ABI:
 *     out[0] = hasPasscode (0/1)
 *     out[1] = lockState (0=Unlocked, 1=Locked, 3=Disabled)
 *     out[2] = failedAttempts
 *     out[3] = secondsBlocked
 *     out[4] = generation
 *   If caller supplies scalar_cap >= 7, also fills:
 *     out[5] = bioState (VAYU_SKS_BIO_STATE_*)
 *     out[6] = wireLockoutState (0x208 None / 0x210 AfterReboot / 0x204 BioLockout)
 */
static inline int32_t
vayu_sks_hk_status(struct vayu_sks_state *st, const struct vayu_sks_config *cfg, uint64_t now_ns,
    uint64_t *out_scalars, uint32_t scalar_cap, uint32_t *out_count)
{
	if (cfg == NULL || !cfg->bio27_enabled) {
		return VAYU_SKS_RET_UNSUPPORTED;
	}
	if (st == NULL || out_scalars == NULL || scalar_cap < 5u) {
		return VAYU_SKS_RET_BAD_ARGUMENT;
	}
	out_scalars[0] = st->has_passcode ? 1ULL : 0ULL;
	out_scalars[1] = (uint64_t)vayu_sks_lock_state(st, cfg);
	out_scalars[2] = (uint64_t)st->failed_attempts;
	out_scalars[3] = (uint64_t)vayu_sks_seconds_blocked(st, now_ns);
	out_scalars[4] = st->generation;
	if (scalar_cap >= 7u) {
		out_scalars[5] = (uint64_t)vayu_sks_bio_state(st, cfg, now_ns);
		out_scalars[6] = vayu_sks_wire_lockout_state(st, cfg, now_ns);
		if (out_count != NULL) {
			*out_count = 7u;
		}
	} else {
		if (out_count != NULL) {
			*out_count = 5u;
		}
	}
	return VAYU_SKS_RET_OK;
}

/*
 * kHKBioUnlock (0x103):
 *   1. Requires vayu_bio27=1; otherwise kIOReturnUnsupported.
 *   2. Root UID gate FIRST (caller_uid == 0), before reading any keybag record so non-root
 *      learns nothing and always gets kIOReturnNotPrivileged (EPERM).
 *   3. No-passcode F42-09 guard: when !passcode_enabled, succeeds ONLY when
 *      (bio_unlock_enabled || bio_unlock_f41_enabled) && !has_passcode; else kIOReturnUnsupported.
 *   4. Passcode set: blocks with kIOReturnNotPermitted (kAKSBlocked) if lockout delay is active
 *      OR if !unlocked_once && !bio_unlock_enabled (strict BFU gate).
 *   5. On transition locked: true -> false with vayu_bio_unlock_f41=1, arms BioUnlocked (sls=7)
 *      for 15 seconds so SpringBoard receives event 4 and follows up with nil-passcode unlock.
 */
static inline int32_t
vayu_sks_hk_bio_unlock(struct vayu_sks_state *st, const struct vayu_sks_config *cfg,
    uint32_t caller_uid, uint64_t now_ns, bool *out_changed, bool *out_first)
{
	if (out_changed != NULL) {
		*out_changed = false;
	}
	if (out_first != NULL) {
		*out_first = false;
	}
	if (cfg == NULL || !cfg->bio27_enabled) {
		return VAYU_SKS_RET_UNSUPPORTED;
	}
	if (caller_uid != 0u) {
		return VAYU_SKS_RET_NOT_PRIVILEGED;
	}
	if (st == NULL) {
		return VAYU_SKS_RET_BAD_ARGUMENT;
	}

	/* F42-09: accept vayu_bio_unlock_f41=1 (or vayu_bio_unlock=1) in no-passcode mode */
	if (!cfg->passcode_enabled) {
		if ((cfg->bio_unlock_enabled || cfg->bio_unlock_f41_enabled) && !st->has_passcode) {
			st->notify_state = true;
			return VAYU_SKS_RET_OK;
		}
		return VAYU_SKS_RET_UNSUPPORTED;
	}
	if (!st->has_passcode) {
		st->notify_state = true;
		return VAYU_SKS_RET_OK;
	}
	if (vayu_sks_seconds_blocked(st, now_ns) > 0u ||
	    (!st->unlocked_once && !cfg->bio_unlock_enabled)) {
		return VAYU_SKS_RET_NOT_PERMITTED;
	}

	bool changed = false;
	bool first = false;

	if (st->failed_attempts != 0u || st->blocked_until_ns != 0u) {
		st->failed_attempts = 0u;
		st->blocked_until_ns = 0u;
		changed = true;
	}
	if (st->locked) {
		st->locked = false;
		if (cfg->bio_unlock_f41_enabled) {
			st->bio_unlocked = true;
			st->bio_unlocked_until_ns = now_ns + VAYU_SKS_BIO_UNLOCK_TTL_NS;
		}
		changed = true;
	}
	if (!st->unlocked_once) {
		st->unlocked_once = true;
		first = true;
		changed = true;
	}
	st->notify_state = true;
	if (out_changed != NULL) {
		*out_changed = changed;
	}
	if (out_first != NULL) {
		*out_first = first;
	}
	return VAYU_SKS_RET_OK;
}

/*
 * Lock device (kAKSLockDevice 0x08 / kAKSLockDeviceNow 0x20):
 *   - No-passcode: no-op success (preserves sweetspeed&0x400000 contract).
 *   - Passcode set: immediately clears BioUnlocked(7) and sets locked=true.
 */
static inline int32_t
vayu_sks_lock_device(struct vayu_sks_state *st, bool *out_changed)
{
	bool changed = false;

	if (out_changed != NULL) {
		*out_changed = false;
	}
	if (st == NULL) {
		return VAYU_SKS_RET_BAD_ARGUMENT;
	}
	if (st->bio_unlocked) {
		st->bio_unlocked = false;
		st->bio_unlocked_until_ns = 0u;
		changed = true;
	}
	if (st->has_passcode && !st->locked) {
		st->locked = true;
		changed = true;
	}
	if (out_changed != NULL) {
		*out_changed = changed;
	}
	return VAYU_SKS_RET_OK;
}

/*
 * Passcode verify / unlock (kAKSUnlockDevice 0x09 with unlock=true, kAKSVerifyPassword 0x2a
 * with unlock=false):
 *   - Handles F41-03 nil-passcode promotion: length==0 && unlock && bioUnlockedActive()
 *     promotes BioUnlocked(7) -> Unlocked(0) and returns OK.
 *   - In every other state (locked, expired, already promoted, verify-only, or f41 off),
 *     length==0 returns kAKSWrongPasscode (never counted against failed_attempts).
 */
static inline int32_t
vayu_sks_try_passcode(struct vayu_sks_state *st, const struct vayu_sks_config *cfg,
    const uint8_t *passcode, size_t length, bool unlock, uint64_t now_ns,
    bool *out_changed, bool *out_first)
{
	if (out_changed != NULL) {
		*out_changed = false;
	}
	if (out_first != NULL) {
		*out_first = false;
	}
	if (st == NULL || cfg == NULL) {
		return VAYU_SKS_RET_BAD_ARGUMENT;
	}
	if (!st->has_passcode) {
		return VAYU_SKS_RET_OK;
	}
	if (vayu_sks_seconds_blocked(st, now_ns) > 0u) {
		return VAYU_SKS_RET_NOT_PERMITTED;
	}
	if (length == 0u) {
		if (unlock && vayu_sks_bio_unlocked_active(st, cfg, now_ns)) {
			st->bio_unlocked = false;
			st->bio_unlocked_until_ns = 0u;
			st->notify_state = true;
			if (out_changed != NULL) {
				*out_changed = true;
			}
			return VAYU_SKS_RET_OK;
		}
		return VAYU_SKS_RET_NOT_READABLE;
	}
	if (passcode == NULL || length > VAYU_SKS_MAX_SECRET) {
		return VAYU_SKS_RET_BAD_ARGUMENT;
	}

	uint8_t digest[32];
	vayu_sks_hmac_sha256(st->salt, passcode, length, digest);
	bool good = vayu_sks_ct_equal(digest, st->verifier, sizeof(digest));
	vayu_sks_zero(digest, sizeof(digest));

	if (!good) {
		if (st->failed_attempts < 1000u) {
			st->failed_attempts++;
		}
		uint32_t delay = vayu_sks_delay_after(st->failed_attempts);
		if (delay > 0u) {
			st->blocked_until_ns = now_ns + (uint64_t)delay * VAYU_SKS_NSEC_PER_SEC;
		}
		if (out_changed != NULL) {
			*out_changed = true;
		}
		return VAYU_SKS_RET_NOT_READABLE;
	}

	bool changed = false;
	bool first = false;
	if (st->failed_attempts != 0u || st->blocked_until_ns != 0u) {
		st->failed_attempts = 0u;
		st->blocked_until_ns = 0u;
		changed = true;
	}
	if (unlock) {
		if (st->bio_unlocked) {
			st->bio_unlocked = false;
			st->bio_unlocked_until_ns = 0u;
			changed = true;
		}
		if (st->locked) {
			st->locked = false;
			changed = true;
		}
		if (!st->unlocked_once) {
			st->unlocked_once = true;
			first = true;
			changed = true;
		}
		st->notify_state = true;
	}
	if (out_changed != NULL) {
		*out_changed = changed;
	}
	if (out_first != NULL) {
		*out_first = first;
	}
	return VAYU_SKS_RET_OK;
}

/*
 * kHKChangeSecret (0x100):
 *   Root-only; requires vayu_bio27=1 and vayu_passcode=1.
 *   Wire payload: struct vayu_sks_hk_change_secret + oldSecret + newSecret + blob.
 */
static inline int32_t
vayu_sks_hk_change_secret(struct vayu_sks_state *st, const struct vayu_sks_config *cfg,
    uint32_t caller_uid, const uint8_t *buf, size_t len, const uint8_t new_salt[16],
    uint64_t now_ns, bool *out_changed, bool *out_first)
{
	if (out_changed != NULL) {
		*out_changed = false;
	}
	if (out_first != NULL) {
		*out_first = false;
	}
	if (cfg == NULL || !cfg->bio27_enabled) {
		return VAYU_SKS_RET_UNSUPPORTED;
	}
	if (caller_uid != 0u) {
		return VAYU_SKS_RET_NOT_PRIVILEGED;
	}
	if (!cfg->passcode_enabled) {
		return VAYU_SKS_RET_UNSUPPORTED;
	}
	if (st == NULL || buf == NULL || len < sizeof(struct vayu_sks_hk_change_secret)) {
		return VAYU_SKS_RET_BAD_ARGUMENT;
	}

	struct vayu_sks_hk_change_secret head;
	memcpy(&head, buf, sizeof(head));
	if (head.magic != VAYU_SKS_HK_CHANGE_MAGIC ||
	    head.old_length > VAYU_SKS_MAX_SECRET ||
	    head.new_length > VAYU_SKS_MAX_SECRET ||
	    head.blob_length > VAYU_SKS_MAX_BLOB ||
	    sizeof(head) + (size_t)head.old_length + (size_t)head.new_length + (size_t)head.blob_length != len) {
		return VAYU_SKS_RET_BAD_ARGUMENT;
	}

	const uint8_t *old_sec = buf + sizeof(head);
	const uint8_t *new_sec = old_sec + head.old_length;
	const uint8_t *new_blob = new_sec + head.new_length;

	if (st->has_passcode) {
		bool dummy_c = false, dummy_f = false;
		int32_t vr = vayu_sks_try_passcode(st, cfg, old_sec, head.old_length, false, now_ns, &dummy_c, &dummy_f);
		if (vr != VAYU_SKS_RET_OK) {
			if (out_changed != NULL) {
				*out_changed = dummy_c;
			}
			return vr;
		}
	}

	if (head.new_length == 0u) {
		st->has_passcode = false;
		st->locked = false;
		st->bio_unlocked = false;
		st->bio_unlocked_until_ns = 0u;
		st->failed_attempts = 0u;
		st->blocked_until_ns = 0u;
		st->blob_length = 0u;
		vayu_sks_zero(st->salt, sizeof(st->salt));
		vayu_sks_zero(st->verifier, sizeof(st->verifier));
		vayu_sks_zero(st->blob, sizeof(st->blob));
		st->generation++;
	} else {
		if (new_salt != NULL) {
			memcpy(st->salt, new_salt, sizeof(st->salt));
		} else {
			memset(st->salt, 0x5au, sizeof(st->salt));
		}
		vayu_sks_hmac_sha256(st->salt, new_sec, head.new_length, st->verifier);
		st->has_passcode = true;
		st->locked = false;
		st->bio_unlocked = false;
		st->bio_unlocked_until_ns = 0u;
		st->failed_attempts = 0u;
		st->blocked_until_ns = 0u;
		st->blob_length = head.blob_length;
		vayu_sks_zero(st->blob, sizeof(st->blob));
		if (head.blob_length > 0u) {
			memcpy(st->blob, new_blob, head.blob_length);
		}
		st->generation++;
	}

	bool first = false;
	if (!st->unlocked_once) {
		st->unlocked_once = true;
		first = true;
	}
	st->notify_state = true;
	if (out_changed != NULL) {
		*out_changed = true;
	}
	if (out_first != NULL) {
		*out_first = first;
	}
	return VAYU_SKS_RET_OK;
}

/*
 * Simulate post-reboot BFU reload (used when passcode was loaded at boot):
 *   Respects strict F42-09 bio_bfu_ok precedence.
 */
static inline void
vayu_sks_apply_boot_bfu(struct vayu_sks_state *st, const struct vayu_sks_config *cfg)
{
	if (st == NULL || cfg == NULL || !st->has_passcode) {
		return;
	}
	st->locked = true;
	st->bio_unlocked = false;
	st->bio_unlocked_until_ns = 0u;
	st->unlocked_once = (cfg->bio_bfu_ok && (cfg->bio_unlock_enabled || cfg->bio_unlock_f41_enabled));
	st->notify_state = st->unlocked_once;
}

/*
 * kHKCopyBlob (0x101):
 *   Returns stored opaque passcode blob; kIOReturnUnsupported when vayu_bio27=0.
 */
static inline int32_t
vayu_sks_hk_copy_blob(const struct vayu_sks_state *st, const struct vayu_sks_config *cfg,
    uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len)
{
	if (out_len != NULL) {
		*out_len = 0u;
	}
	if (cfg == NULL || !cfg->bio27_enabled) {
		return VAYU_SKS_RET_UNSUPPORTED;
	}
	if (st == NULL || !st->has_passcode || st->blob_length == 0u) {
		return VAYU_SKS_RET_NOT_FOUND;
	}
	if (out_buf == NULL || out_cap < st->blob_length) {
		return VAYU_SKS_RET_NO_SPACE;
	}
	memcpy(out_buf, st->blob, st->blob_length);
	if (out_len != NULL) {
		*out_len = st->blob_length;
	}
	return VAYU_SKS_RET_OK;
}

/* ---- DER SET encoder for kAKSGetDeviceState (17) & kAKSGetExtDeviceState (35) ---- */

static inline size_t
vayu_sks_der_put(uint8_t *buf, size_t len, size_t cap, const char *key, uint64_t value)
{
	size_t klen = strlen(key);
	uint8_t vbytes[9];
	size_t vn = 0u;

	for (int shift = 56; shift >= 0; shift -= 8) {
		uint8_t b = (uint8_t)(value >> shift);
		if (vn == 0u && b == 0u && shift != 0) {
			continue;
		}
		if (vn == 0u && (b & 0x80u) != 0u) {
			vbytes[vn++] = 0u;
		}
		vbytes[vn++] = b;
	}
	size_t need = 2u + 2u + klen + 2u + vn;
	if (len + need > cap) {
		return cap + 1u;
	}
	buf[len++] = 0x30u;
	buf[len++] = (uint8_t)(klen + vn + 4u);
	buf[len++] = 0x0cu;
	buf[len++] = (uint8_t)klen;
	memcpy(buf + len, key, klen);
	len += klen;
	buf[len++] = 0x02u;
	buf[len++] = (uint8_t)vn;
	memcpy(buf + len, vbytes, vn);
	return len + vn;
}

/*
 * Encodes DER SET { ss, sls, sb, sfa, sgs, sas, sgpe, srcd }.
 * When extended==true (selector 35 / 0x23), sls reports BioUnlocked (7) while TTL active.
 * Returns total encoded byte length, or 0 on buffer overflow.
 */
static inline size_t
vayu_sks_encode_device_state_der(struct vayu_sks_state *st, const struct vayu_sks_config *cfg,
    bool extended, uint64_t now_ns, uint8_t *out_buf, size_t out_cap)
{
	if (out_buf == NULL || out_cap < 8u || st == NULL || cfg == NULL) {
		return 0u;
	}
	size_t len = 4u; /* reserve up to 4-byte SET header */
	uint32_t ss = vayu_sks_state_flags(st, cfg, now_ns);
	uint32_t sls = extended
	    ? vayu_sks_lock_state_extended(st, cfg, now_ns)
	    : vayu_sks_lock_state(st, cfg);
	uint32_t sb = vayu_sks_seconds_blocked(st, now_ns);

	len = vayu_sks_der_put(out_buf, len, out_cap, "ss", ss);
	len = vayu_sks_der_put(out_buf, len, out_cap, "sls", sls);
	len = vayu_sks_der_put(out_buf, len, out_cap, "sb", sb);
	len = vayu_sks_der_put(out_buf, len, out_cap, "sfa", st->failed_attempts);
	len = vayu_sks_der_put(out_buf, len, out_cap, "sgs", st->generation);
	len = vayu_sks_der_put(out_buf, len, out_cap, "sas", 0u);
	len = vayu_sks_der_put(out_buf, len, out_cap, "sgpe", st->grace_period);
	len = vayu_sks_der_put(out_buf, len, out_cap, "srcd", 0u);
	if (len > out_cap) {
		return 0u;
	}
	size_t body = len - 4u;
	if (body < 128u) {
		out_buf[0] = 0x31u;
		out_buf[1] = (uint8_t)body;
		memmove(out_buf + 2u, out_buf + 4u, body);
		return body + 2u;
	}
	out_buf[0] = 0x31u;
	out_buf[1] = 0x82u;
	out_buf[2] = (uint8_t)(body >> 8);
	out_buf[3] = (uint8_t)body;
	return len;
}

#ifdef __cplusplus
}
#endif

#endif /* _VAYU_SWEETKEYSTORE_F43_LOGIC_H_ */
