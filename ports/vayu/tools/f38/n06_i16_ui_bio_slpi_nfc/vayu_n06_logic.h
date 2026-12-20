/*
 * vayu_n06_logic.h -- f38 pure-C11 host-testable state machines & validators for:
 *   - Track 2: Touch ID rock-solid long-sleep unlock chain (vayu_fp.c, MiniAppleKeyStore.cpp,
 *              passcoded.m, vayu_biod.c)
 *   - Track 3: SLPI Apps SMMU (0x15000000) Stage-1 CB allocation & Wi-Fi/Camera non-conflict
 *              validation (vayu_fastrpc.c)
 *   - Track 4: NFC CoreNFC + RF discovery hang guard + Listen-mode routing cache + HCE transit
 *              APDU responder (MiniAppleStockholm.cpp, vayu_nfc.c)
 *
 * Self-contained C11 (static inline), no kernel or Apple SDK headers required.
 */
#ifndef _VAYU_N06_LOGIC_H_
#define _VAYU_N06_LOGIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* =========================================================================
 * TRACK 2: Touch ID long-sleep unlock resilience
 * ========================================================================= */

#define VAYU_GF_RC_OK               0
#define VAYU_GF_RC_NOT_MATCH        1064
#define VAYU_GF_RC_QUAL_MIN         1094
#define VAYU_GF_RC_QUAL_MAX         1099

#define VAYU_BIO_ACTION_MATCH       0
#define VAYU_BIO_ACTION_MISMATCH    1   /* real wrong finger -> -ENOENT -> SpringBoard counts failure */
#define VAYU_BIO_ACTION_RETRY_INT   2   /* transient quality/wake -> retry inside kernel, or -EAGAIN */
#define VAYU_BIO_ACTION_FAULT       3   /* hard error -> -EIO (or -EAGAIN when sleep_fix retries) */

static inline int
vayu_bio_classify_ta_rc(int32_t ta_rc, uint32_t fid, uint32_t qual_retry_mode,
    uint32_t qual_retries_so_far, uint32_t qual_retry_cap)
{
	if (ta_rc == VAYU_GF_RC_OK && fid != 0) {
		return VAYU_BIO_ACTION_MATCH;
	}
	if (ta_rc == VAYU_GF_RC_NOT_MATCH) {
		return VAYU_BIO_ACTION_MISMATCH;
	}
	if (qual_retry_mode >= 2 && ta_rc >= VAYU_GF_RC_QUAL_MIN && ta_rc <= VAYU_GF_RC_QUAL_MAX) {
		/* f38: transient partial/fast/wet/wake capture quality errors NEVER return -ENOENT
		 * (which would burn SpringBoard's 3-strike passcode budget!). */
		if (qual_retries_so_far < qual_retry_cap) {
			return VAYU_BIO_ACTION_RETRY_INT;
		}
		return VAYU_BIO_ACTION_FAULT; /* caller returns -EAGAIN under qual_retry>=2 */
	}
	if (qual_retry_mode >= 1 && ta_rc == VAYU_GF_RC_QUAL_MIN && qual_retries_so_far < qual_retry_cap) {
		return VAYU_BIO_ACTION_RETRY_INT;
	}
	return VAYU_BIO_ACTION_FAULT;
}

/*
 * Sleep-aware GPIO 120 poll period:
 * When screen is off (vayu_cpufreq_display_is_off() == true) and sleep_fix=1,
 * poll every 15 ms (66 Hz, 7.5x fewer sleep wakeups) instead of 2 ms (500 Hz).
 */
static inline uint32_t
vayu_bio_irq_poll_us(bool display_off, bool sleep_fix, uint32_t base_us)
{
	uint32_t period = base_us != 0 ? base_us : 2000u;

	if (sleep_fix && display_off && period < 15000u) {
		return 15000u;
	}
	return period;
}

/*
 * Cancel generation check: eliminates race where an old cancel from the previous screen-off
 * aborts a newly started fp_bio_auth() after wake.
 */
static inline bool
vayu_bio_cancel_triggered(uint32_t start_gen, uint32_t current_gen)
{
	return current_gen != start_gen;
}

/*
 * vayu_biod error classification for lock-screen matches:
 * Only real -ENOENT (wrong finger, TA 1064) should emit matchResult:nil to SpringBoard.
 * Transient kernel wake/bus errors (-EIO, -EBUSY, -ETIMEDOUT) should retry silently up to
 * max_silent_retries when sleep_fix is enabled, preventing spurious passcode prompts.
 */
static inline bool
vayu_biod_should_retry_silently(int neg_errno, bool sleep_fix, unsigned silent_retries,
    unsigned max_silent_retries)
{
	if (!sleep_fix || silent_retries >= max_silent_retries) {
		return false;
	}
	/* EIO=5, EBUSY=16, ETIMEDOUT=60 (Darwin/POSIX standard values also covered) */
	if (neg_errno == -5 || neg_errno == -16 || neg_errno == -60 || neg_errno == -110) {
		return true;
	}
	return false;
}

/* MiniAppleKeyStore BFU + gAKSNotifyState invariant state model */
struct vayu_aks_f38_state {
	bool has_passcode;
	bool locked;
	bool unlocked_once;
	bool notify_state_set;
	uint32_t blocked_sec;
	bool bio_unlock_on;
	bool bio_bfu_ok;
};

static inline void
vayu_aks_f38_boot(struct vayu_aks_f38_state *s, bool has_passcode, bool bio_unlock_on, bool bio_bfu_ok)
{
	memset(s, 0, sizeof(*s));
	s->has_passcode = has_passcode;
	s->bio_unlock_on = bio_unlock_on;
	s->bio_bfu_ok = bio_bfu_ok;
	if (!has_passcode) {
		s->locked = false;
		s->unlocked_once = true;
		s->notify_state_set = true;
		return;
	}
	s->locked = true;
	s->unlocked_once = (bio_bfu_ok && bio_unlock_on);
	if (s->unlocked_once) {
		s->notify_state_set = true;
	}
}

static inline void
vayu_aks_f38_lock(struct vayu_aks_f38_state *s)
{
	if (s->has_passcode) {
		s->locked = true;
	}
	/* unlocked_once and notify_state_set MUST NEVER be cleared on lock/sleep! */
}

static inline bool
vayu_aks_f38_bio_unlock(struct vayu_aks_f38_state *s)
{
	if (!s->has_passcode) {
		return true;
	}
	if (s->blocked_sec > 0 || (!s->unlocked_once && !s->bio_unlock_on)) {
		return false;
	}
	s->locked = false;
	s->unlocked_once = true;
	s->notify_state_set = true; /* f38 invariant: always sync gAKSNotifyState */
	return true;
}

static inline bool
vayu_aks_f38_passcode_unlock(struct vayu_aks_f38_state *s)
{
	if (!s->has_passcode) {
		return true;
	}
	if (s->blocked_sec > 0) {
		return false;
	}
	s->locked = false;
	s->unlocked_once = true;
	s->notify_state_set = true; /* f38 invariant: always sync gAKSNotifyState */
	return true;
}

/* =========================================================================
 * TRACK 3: SLPI Apps SMMU (0x15000000) conflict & Stage-1 CB validator
 * ========================================================================= */

#define VAYU_SMMU_MAX_SMR           64u
#define VAYU_SMMU_MAX_CB            64u
#define VAYU_SMMU_ANOC2_SID_LO      0x400u
#define VAYU_SMMU_ANOC2_SID_HI      0x7ffu
#define VAYU_SMMU_PTE_PA_MASK       0x0000fffffffff000ULL

struct vayu_smmu_sim {
	uint32_t matches;
	uint32_t contexts;
	uint32_t smr[VAYU_SMMU_MAX_SMR];
	uint32_t s2cr[VAYU_SMMU_MAX_SMR];
	uint32_t cb_sctlr[VAYU_SMMU_MAX_CB];
	uint32_t cb_cbar[VAYU_SMMU_MAX_CB];
	uint64_t cb_ttbr0[VAYU_SMMU_MAX_CB];
};

static inline bool
vayu_smmu_sid_overlaps(uint16_t sid_a, uint16_t mask_a, uint16_t sid_b, uint16_t mask_b)
{
	uint32_t diff = ((uint32_t)sid_a ^ (uint32_t)sid_b) & 0x7fffu;
	uint32_t care = ~((uint32_t)mask_a | (uint32_t)mask_b) & 0x7fffu;

	return (diff & care) == 0u;
}

static inline bool
vayu_smmu_sid_needs_anoc2_tbu(uint16_t sid)
{
	return sid >= VAYU_SMMU_ANOC2_SID_LO && sid <= VAYU_SMMU_ANOC2_SID_HI;
}

static inline uint16_t
vayu_smmu_frpc_exact_sid(uint16_t base_sid, uint32_t frpc_cb)
{
	uint32_t low = frpc_cb & 0xfu;

	if (low == 0u) {
		low = 1u; /* SLPI sensors PD uses 0x5a1..0x5a3, never 0x5a0 */
	}
	return (uint16_t)((base_sid & 0x7ff0u) | low);
}

static inline bool
vayu_smmu_ttbr0_valid(uint64_t tables_pa, uint32_t ctx, uint64_t readback)
{
	uint64_t expected;

	if (tables_pa == 0 || (tables_pa & VAYU_SMMU_PTE_PA_MASK) != tables_pa) {
		return false;
	}
	expected = tables_pa | ((uint64_t)(ctx & 0xffu) << 48);
	return readback == expected;
}

/*
 * Allocate a non-conflicting (SMR, Stage-1 CB) pair in the simulated Apps SMMU.
 * Matches the hardened f38 vayu_fastrpc.c / vayu_wifi_smmu.c / vayu_camera.c rules:
 *  - refuses if any active SMR overlaps (sid, mask)
 *  - marks used[cb] ONLY for TRANSLATE S2CR entries (((s2cr >> 16) & 3) == 0)
 *  - requires an inactive CB ((cb_sctlr[c] & 1) == 0)
 *  - validates 48-bit aligned tables_pa and full 64-bit TTBR0 readback.
 */
static inline bool
vayu_smmu_sim_alloc(struct vayu_smmu_sim *smmu, uint16_t sid, uint16_t mask, uint64_t tables_pa,
    uint32_t *out_smr, uint32_t *out_cb)
{
	bool used[VAYU_SMMU_MAX_CB];
	uint32_t match = ~0u, ctx = ~0u;
	uint32_t n_smr, n_cb;

	if (smmu == NULL || tables_pa == 0 || (tables_pa & VAYU_SMMU_PTE_PA_MASK) != tables_pa) {
		return false;
	}
	n_smr = smmu->matches <= VAYU_SMMU_MAX_SMR ? smmu->matches : VAYU_SMMU_MAX_SMR;
	n_cb = smmu->contexts <= VAYU_SMMU_MAX_CB ? smmu->contexts : VAYU_SMMU_MAX_CB;
	memset(used, 0, sizeof(used));

	for (uint32_t n = 0; n < n_smr; n++) {
		uint32_t smr = smmu->smr[n];
		uint32_t s2cr = smmu->s2cr[n];
		if ((smr >> 31) != 0u) {
			uint16_t st = (uint16_t)(smr & 0x7fffu);
			uint16_t mk = (uint16_t)((smr >> 16) & 0x7fffu);
			if (((s2cr >> 16) & 3u) == 0u) {
				uint32_t cb_idx = s2cr & 0xffu;
				if (cb_idx < VAYU_SMMU_MAX_CB) {
					used[cb_idx] = true;
				}
			}
			if (vayu_smmu_sid_overlaps(st, mk, sid, mask)) {
				return false;
			}
		} else if (match == ~0u) {
			match = n;
		}
	}
	if (match == ~0u) {
		return false;
	}
	for (uint32_t c = 0; c < n_cb; c++) {
		if (!used[c] && (smmu->cb_sctlr[c] & 1u) == 0u) {
			ctx = c;
			break;
		}
	}
	if (ctx == ~0u) {
		return false;
	}
	smmu->cb_cbar[ctx] = (1u << 16) | (3u << 8) | (0xfu << 12);
	smmu->cb_ttbr0[ctx] = tables_pa | ((uint64_t)ctx << 48);
	smmu->cb_sctlr[ctx] = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12);
	smmu->s2cr[match] = ctx;
	smmu->smr[match] = (1u << 31) | ((uint32_t)(mask & 0x7fffu) << 16) | (uint32_t)(sid & 0x7fffu);
	if (out_smr != NULL) *out_smr = match;
	if (out_cb != NULL) *out_cb = ctx;
	return vayu_smmu_ttbr0_valid(tables_pa, ctx, smmu->cb_ttbr0[ctx]);
}

/* =========================================================================
 * TRACK 4: NFC RF Discovery Guard + Multi-Segment Routing + HCE Transit
 * ========================================================================= */

enum vayu_nfc_rf_state {
	VNFC_RF_IDLE          = 0,
	VNFC_RF_DISCOVERY     = 1,
	VNFC_RF_POLL_ACTIVE   = 2,
	VNFC_RF_LISTEN_ACTIVE = 3,
};

struct vayu_nfc_rf_tracker {
	enum vayu_nfc_rf_state state;
	bool listen_configured;
	uint32_t discover_count;
	uint32_t predeact_count;
	uint32_t disconnect_deact_count;
};

static inline void
vayu_nfc_rf_init(struct vayu_nfc_rf_tracker *t)
{
	if (t == NULL) return;
	memset(t, 0, sizeof(*t));
}

static inline bool
vayu_nfc_rf_needs_fast_irq(const struct vayu_nfc_rf_tracker *t)
{
	if (t == NULL) return false;
	return t->state == VNFC_RF_POLL_ACTIVE || t->state == VNFC_RF_LISTEN_ACTIVE ||
	    (t->state == VNFC_RF_DISCOVERY && t->listen_configured);
}

/*
 * Inspect outgoing NCI command from nfcd (TX) and decide if pre-deactivation
 * (21 06 01 00) is required before forwarding RF_DISCOVER_CMD (21 03).
 * Returns true if a stale non-idle RF state requires 21 06 01 00 first.
 */
static inline bool
vayu_nfc_rf_on_tx(struct vayu_nfc_rf_tracker *t, const uint8_t *pkt, unsigned len)
{
	if (t == NULL || pkt == NULL || len < 3) {
		return false;
	}
	/* CORE_RESET (20 00) resets controller RF state to IDLE. */
	if (pkt[0] == 0x20 && pkt[1] == 0x00) {
		t->state = VNFC_RF_IDLE;
		t->listen_configured = false;
		return false;
	}
	/* RF_DEACTIVATE_CMD (21 06 01 <type>) */
	if (pkt[0] == 0x21 && pkt[1] == 0x06 && len >= 4) {
		uint8_t deact_type = pkt[3];
		if (deact_type == 0x00) {
			t->state = VNFC_RF_IDLE;
			t->listen_configured = false;
		} else if (deact_type == 0x03) {
			t->state = VNFC_RF_DISCOVERY;
		}
		return false;
	}
	/* RF_DISCOVER_CMD (21 03 <len> <num_cfg> [<tech> <freq>]...) */
	if (pkt[0] == 0x21 && pkt[1] == 0x03 && len >= 4) {
		bool need_predeact = (t->state != VNFC_RF_IDLE);
		bool has_listen = false;
		unsigned num = pkt[3];

		for (unsigned i = 0; i < num && (4u + i * 2u) < len; i++) {
			if (pkt[4u + i * 2u] >= 0x80u) {
				has_listen = true;
			}
		}
		if (need_predeact) {
			t->predeact_count++;
		}
		t->state = VNFC_RF_DISCOVERY;
		t->listen_configured = has_listen;
		t->discover_count++;
		return need_predeact;
	}
	return false;
}

/* Update RF state tracker from incoming PN553 RSP/NTF (RX). */
static inline void
vayu_nfc_rf_on_rx(struct vayu_nfc_rf_tracker *t, const uint8_t *pkt, unsigned len)
{
	if (t == NULL || pkt == NULL || len < 4) {
		return;
	}
	/* RF_DISCOVER_RSP (41 03 01 <status>): if failed (not OK), fall back to IDLE unless semantic */
	if (pkt[0] == 0x41 && pkt[1] == 0x03) {
		if (pkt[3] != 0x00 && pkt[3] != 0x09) {
			t->state = VNFC_RF_IDLE;
			t->listen_configured = false;
		}
		return;
	}
	/* RF_INTF_ACTIVATED_NTF (61 05 ...): byte 6 is RF Technology and Mode */
	if (pkt[0] == 0x61 && pkt[1] == 0x05 && len >= 7) {
		uint8_t tech = pkt[6];
		t->state = (tech >= 0x80u) ? VNFC_RF_LISTEN_ACTIVE : VNFC_RF_POLL_ACTIVE;
		return;
	}
	/* RF_DEACTIVATE_NTF (61 06 02 <type> <reason>) */
	if (pkt[0] == 0x61 && pkt[1] == 0x06) {
		uint8_t deact_type = pkt[3];
		if (deact_type == 0x00) {
			t->state = VNFC_RF_IDLE;
			t->listen_configured = false;
		} else if (deact_type == 0x03) {
			t->state = VNFC_RF_DISCOVERY;
		}
		return;
	}
	/* CORE_RESET_NTF (60 00 ...) */
	if (pkt[0] == 0x60 && pkt[1] == 0x00) {
		t->state = VNFC_RF_IDLE;
		t->listen_configured = false;
	}
}

static inline bool
vayu_nfc_rf_on_disconnect(struct vayu_nfc_rf_tracker *t)
{
	if (t == NULL || t->state == VNFC_RF_IDLE) {
		return false;
	}
	t->state = VNFC_RF_IDLE;
	t->listen_configured = false;
	t->disconnect_deact_count++;
	return true; /* caller must send 21 06 01 00 before closing bridge */
}

/*
 * Multi-segment RF_SET_LISTEN_MODE_ROUTING_CMD (21 01) cache for CoreNFC / HCE.
 * NCI 1.0 §6.3.2 payload: [more (0=last, 1=more)][num_entries][TLV entries...].
 * Accumulates across more=1 segments into a single clean NTF payload for 21 02 readback.
 */
#define VNFC_RT_MAX_PAYLOAD 252u

struct vayu_nfc_rt_cache {
	uint8_t entries_buf[VNFC_RT_MAX_PAYLOAD - 2u];
	uint16_t entries_len;
	uint16_t entries_count;
	bool building;
	bool valid;
};

static inline void
vayu_nfc_rt_reset(struct vayu_nfc_rt_cache *c)
{
	if (c == NULL) return;
	memset(c, 0, sizeof(*c));
}

static inline bool
vayu_nfc_rt_ingest(struct vayu_nfc_rt_cache *c, const uint8_t *payload, unsigned len)
{
	uint8_t more, num;
	unsigned body_len;

	if (c == NULL || payload == NULL || len < 2u || len > VNFC_RT_MAX_PAYLOAD) {
		return false;
	}
	more = payload[0];
	num = payload[1];
	body_len = len - 2u;
	if (!c->building) {
		c->entries_len = 0;
		c->entries_count = 0;
		c->building = true;
		c->valid = false;
	}
	if ((unsigned)c->entries_len + body_len > sizeof(c->entries_buf) ||
	    (unsigned)c->entries_count + num > 255u) {
		c->building = false;
		return false;
	}
	if (body_len > 0) {
		memcpy(c->entries_buf + c->entries_len, payload + 2, body_len);
		c->entries_len += (uint16_t)body_len;
	}
	c->entries_count += num;
	if (more == 0u) {
		c->building = false;
		c->valid = true;
	}
	return true;
}

/* Build RF_GET_LISTEN_MODE_ROUTING_NTF (61 02 <len> 00 <count> <entries...>). Returns frame len. */
static inline unsigned
vayu_nfc_rt_build_ntf(const struct vayu_nfc_rt_cache *c, uint8_t *out, unsigned cap)
{
	if (out == NULL || cap < 5u) return 0;
	if (c == NULL || !c->valid) {
		out[0] = 0x61; out[1] = 0x02; out[2] = 0x02; out[3] = 0x00; out[4] = 0x00;
		return 5u;
	}
	unsigned plen = 2u + (unsigned)c->entries_len;
	if (plen > 255u || 3u + plen > cap) {
		return 0;
	}
	out[0] = 0x61;
	out[1] = 0x02;
	out[2] = (uint8_t)plen;
	out[3] = 0x00; /* more = 0 */
	out[4] = (uint8_t)c->entries_count;
	if (c->entries_len > 0) {
		memcpy(out + 5, c->entries_buf, c->entries_len);
	}
	return 3u + plen;
}

/*
 * HCE ISO-DEP Transit card helper (HCE_CARD_TRANSIT = 0x4, vayu_nfc_hce_transit=1):
 * Answers SELECT by AID for standard ISO 7816-4 transit / DESFire EV1/EV2 / Troika demo AIDs
 * and READ BINARY (CLA 00 INS B0) with an immutable 16-byte transit demo ticket header.
 * Never touches SE/flash; strictly RAM-backed HCE over NCI Listen-A ISO-DEP.
 */
#define VNFC_HCE_CARD_TRANSIT       0x4u
#define VNFC_SW_OK                  0x9000u
#define VNFC_SW_WRONG_LEN           0x6700u
#define VNFC_SW_CONDITIONS          0x6985u
#define VNFC_SW_NOT_FOUND           0x6a82u

struct vayu_nfc_transit_state {
	uint8_t selected_aid; /* 0 = none, 1 = DESFire/ISO-Transit, 2 = Troika demo */
	uint32_t taps;
};

static inline uint16_t
vayu_nfc_transit_apdu(struct vayu_nfc_transit_state *st, const uint8_t *apdu, unsigned len,
    uint8_t *rsp, unsigned cap, unsigned *rsp_len)
{
	static const uint8_t aid_desfire[7] = { 0xd2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x00 };
	static const uint8_t aid_mifare[8]  = { 0xa0, 0x00, 0x00, 0x03, 0x96, 0x56, 0x43, 0x41 };
	static const uint8_t aid_troika[7]  = { 0xf0, 0x54, 0x52, 0x4f, 0x49, 0x4b, 0x41 };
	static const uint8_t fci_transit[14] = {
		0x6f, 0x0c, 0x84, 0x07, 0xf0, 0x54, 0x52, 0x4f, 0x49, 0x4b, 0x41, 0xa5, 0x01, 0x01
	};
	static const uint8_t ticket_bin[16] = {
		'H', 'K', 'T', 'R', 0x01, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x00, 0x20, 0x26, 0x12, 0x31
	};

	if (rsp_len != NULL) *rsp_len = 0;
	if (st == NULL || apdu == NULL || rsp == NULL || rsp_len == NULL || len < 4u) {
		return VNFC_SW_WRONG_LEN;
	}
	uint8_t cla = apdu[0], ins = apdu[1], p1 = apdu[2], p2 = apdu[3];
	const uint8_t *data = NULL;
	unsigned lc = 0;
	if (len > 5u) {
		lc = apdu[4];
		if (5u + lc > len) return VNFC_SW_WRONG_LEN;
		data = apdu + 5;
	}
	if (cla == 0x00 && ins == 0xa4 && p1 == 0x04 && data != NULL) {
		bool matched =
		    (lc == sizeof(aid_desfire) && memcmp(data, aid_desfire, lc) == 0) ||
		    (lc == sizeof(aid_mifare)  && memcmp(data, aid_mifare,  lc) == 0) ||
		    (lc == sizeof(aid_troika)  && memcmp(data, aid_troika,  lc) == 0);
		if (matched) {
			st->selected_aid = (lc == sizeof(aid_troika) && memcmp(data, aid_troika, lc) == 0) ? 2u : 1u;
			st->taps++;
			if (sizeof(fci_transit) > cap) return VNFC_SW_WRONG_LEN;
			memcpy(rsp, fci_transit, sizeof(fci_transit));
			*rsp_len = (unsigned)sizeof(fci_transit);
			return VNFC_SW_OK;
		}
		return VNFC_SW_NOT_FOUND;
	}
	if (cla == 0x00 && ins == 0xb0) {
		unsigned off = ((unsigned)p1 << 8) | p2;
		unsigned le = (len >= 5u) ? (apdu[4] == 0 ? (unsigned)sizeof(ticket_bin) : apdu[4]) : (unsigned)sizeof(ticket_bin);
		if (st->selected_aid == 0) return VNFC_SW_CONDITIONS;
		if (off >= sizeof(ticket_bin)) return VNFC_SW_WRONG_LEN;
		unsigned avail = (unsigned)sizeof(ticket_bin) - off;
		if (le > avail) le = avail;
		if (le > cap) return VNFC_SW_WRONG_LEN;
		memcpy(rsp, ticket_bin + off, le);
		*rsp_len = le;
		return VNFC_SW_OK;
	}
	return VNFC_SW_NOT_FOUND;
}

#endif /* _VAYU_N06_LOGIC_H_ */
