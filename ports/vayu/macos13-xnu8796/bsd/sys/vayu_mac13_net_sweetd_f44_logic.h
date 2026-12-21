/*
 * vayu_mac13_net_sweetd_f44_logic.h
 *
 * Pure, self-contained C11 logic shared by:
 *   1. mac-f12/tree/bsd/dev/vayu_wifi_awdl.c  (AWDL PSF/MIF heartbeat & IOKit status)
 *   2. vayu_wifi_up_mac13.c                   (macOS 13.4 native Wi-Fi en0 bringup & sysdirs)
 *   3. test_f44_07.c                          (C11 ASan+UBSan host test suite)
 *
 * Design invariants:
 *   - ZERO hardcoded Wi-Fi SSIDs, passphrases, PMKs, or sweetd tokens.
 *   - ZERO OS-specific headers required (only <stdbool.h>, <stddef.h>, <stdint.h>, <string.h>).
 *   - Safe for both XNU kernel compilation (-fno-builtin / -mkernel) and host C11 userspace.
 */
#ifndef VAYU_MAC13_NET_SWEETD_F44_LOGIC_H
#define VAYU_MAC13_NET_SWEETD_F44_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define VAYU_F44_07_INLINE static inline __attribute__((unused))
#else
#define VAYU_F44_07_INLINE static inline
#endif

/* ============================================================================
 * 1. AWDL Heartbeat & Presence Cadence State Machine (vayu_mac_airdrop=1)
 * ============================================================================ */

#define VAYU_AWDL_HB_DEFAULT_PERIOD_MS  220U   /* 2x 110ms AWDL AF period: gentle on WCN3990 WMI */
#define VAYU_AWDL_HB_MIN_PERIOD_MS      110U   /* Matches AWDL_PSF_PERIOD_MS */
#define VAYU_AWDL_HB_MAX_BACKOFF_MS     2000U  /* Cap exponential backoff on consecutive WMI TX errors */
#define VAYU_AWDL_HB_MIF_EVERY          4U     /* Master emits MIF every 4th heartbeat */
#define VAYU_AWDL_HB_SUBTYPE_PSF        0x00U
#define VAYU_AWDL_HB_SUBTYPE_MIF        0x03U

typedef enum {
	VAYU_AWDL_HB_ACT_STOP = 0,       /* Timer disabled/quiesced: do NOT TX and do NOT re-arm */
	VAYU_AWDL_HB_ACT_DEFER = 1,      /* Rate-limited by recent TX: skip TX, re-arm */
	VAYU_AWDL_HB_ACT_TX_PSF = 2,     /* Transmit AWDL PSF action frame, then re-arm */
	VAYU_AWDL_HB_ACT_TX_MIF = 3,     /* Transmit AWDL MIF action frame (master), then re-arm */
} vayu_awdl_hb_action_t;

typedef struct {
	bool     enabled;                /* Opt-in gate: true iff vayu_mac_airdrop != 0 */
	bool     running;                /* Active while awdl0 is up & not quiesced */
	bool     iokit_published;        /* Captured return value of HakiosWLANAWDLStart() */
	uint32_t gen;                    /* Monotonic generation bumped on every stop/start */
	uint32_t base_period_ms;         /* Base periodic cadence (default 220ms) */
	uint32_t cur_period_ms;          /* Current cadence (may be backed off on TX errors) */
	uint32_t consec_tx_err;          /* Consecutive mgmt TX failures */
	uint32_t hb_ticks;               /* Total heartbeat callbacks processed */
	uint32_t hb_tx_ok;               /* Heartbeat frames transmitted cleanly */
	uint32_t hb_tx_fail;             /* Heartbeat frames failed in mgmt TX */
	uint32_t hb_deferred;            /* Heartbeat ticks skipped because last_psf_ms was recent */
} vayu_awdl_hb_state_t;

VAYU_F44_07_INLINE const char *
vayu_awdl_iokit_status_str(bool published)
{
	return published ? "ok" : "FAILED";
}

VAYU_F44_07_INLINE uint32_t
vayu_awdl_clamp_period(uint32_t ms)
{
	if (ms < VAYU_AWDL_HB_MIN_PERIOD_MS) {
		return VAYU_AWDL_HB_DEFAULT_PERIOD_MS;
	}
	if (ms > VAYU_AWDL_HB_MAX_BACKOFF_MS) {
		return VAYU_AWDL_HB_MAX_BACKOFF_MS;
	}
	return ms;
}

VAYU_F44_07_INLINE void
vayu_awdl_hb_init(vayu_awdl_hb_state_t *st, bool airdrop_enabled, uint32_t period_ms)
{
	uint32_t prev_gen;

	if (st == NULL) {
		return;
	}
	prev_gen = st->gen;
	memset(st, 0, sizeof(*st));
	st->enabled = airdrop_enabled;
	st->running = false;
	st->gen = prev_gen + 1U;
	st->base_period_ms = vayu_awdl_clamp_period(period_ms);
	st->cur_period_ms = st->base_period_ms;
}

/*
 * Attempt to arm the heartbeat state machine.
 * Returns true if the caller should schedule the thread_call timer (transitioned stopped -> running),
 * and writes the armed generation into *out_gen (if non-NULL).
 */
VAYU_F44_07_INLINE bool
vayu_awdl_hb_start(vayu_awdl_hb_state_t *st, bool awdl_on, bool awdl_up, bool attached,
    bool has_ops, uint32_t *out_gen, uint32_t *out_delay_ms)
{
	if (st == NULL || !st->enabled || !awdl_on || !awdl_up || !attached || !has_ops) {
		return false;
	}
	if (st->running) {
		if (out_gen != NULL) {
			*out_gen = st->gen;
		}
		if (out_delay_ms != NULL) {
			*out_delay_ms = st->cur_period_ms;
		}
		return false; /* Already armed */
	}
	st->running = true;
	st->gen++;
	st->consec_tx_err = 0;
	st->cur_period_ms = st->base_period_ms;
	if (out_gen != NULL) {
		*out_gen = st->gen;
	}
	if (out_delay_ms != NULL) {
		*out_delay_ms = st->cur_period_ms;
	}
	return true;
}

/*
 * Quiesce/stop the heartbeat state machine. Always increments generation so any
 * concurrent callback in flight sees a stale generation and refuses to re-arm.
 */
VAYU_F44_07_INLINE void
vayu_awdl_hb_stop(vayu_awdl_hb_state_t *st)
{
	if (st == NULL) {
		return;
	}
	st->running = false;
	st->gen++;
	st->consec_tx_err = 0;
	st->cur_period_ms = st->base_period_ms;
}

/*
 * Decide what a fired heartbeat callback should do (caller holds awdl_lock).
 * Enforces:
 *   - Opt-in gate & interface-up / attached / ops / sync_enabled preconditions
 *   - Rate limit against shared `last_psf_ms` so `vayu_awdl_poll()` and heartbeat never double-TX
 *   - Master MIF every VAYU_AWDL_HB_MIF_EVERY ticks, PSF otherwise
 */
VAYU_F44_07_INLINE vayu_awdl_hb_action_t
vayu_awdl_hb_decide(vayu_awdl_hb_state_t *st, bool awdl_on, bool awdl_up, bool attached,
    bool has_ops, uint32_t sync_enabled, bool is_master, uint64_t now_ms,
    uint64_t *io_last_psf_ms, uint32_t *io_tick_count, uint32_t *out_gen)
{
	if (st == NULL || !st->enabled || !st->running || !awdl_on || !awdl_up ||
	    !attached || !has_ops) {
		if (st != NULL) {
			st->running = false;
		}
		return VAYU_AWDL_HB_ACT_STOP;
	}
	st->hb_ticks++;
	if (out_gen != NULL) {
		*out_gen = st->gen;
	}
	if (sync_enabled == 0) {
		st->hb_deferred++;
		return VAYU_AWDL_HB_ACT_DEFER;
	}
	if (io_last_psf_ms != NULL && *io_last_psf_ms != 0 &&
	    now_ms >= *io_last_psf_ms &&
	    (now_ms - *io_last_psf_ms) < VAYU_AWDL_HB_MIN_PERIOD_MS) {
		st->hb_deferred++;
		return VAYU_AWDL_HB_ACT_DEFER;
	}
	if (io_last_psf_ms != NULL) {
		*io_last_psf_ms = now_ms;
	}
	if (io_tick_count != NULL) {
		(*io_tick_count)++;
		if (is_master && ((*io_tick_count % VAYU_AWDL_HB_MIF_EVERY) == 0)) {
			return VAYU_AWDL_HB_ACT_TX_MIF;
		}
	}
	return VAYU_AWDL_HB_ACT_TX_PSF;
}

/*
 * Record TX outcome and decide whether the callback should re-arm the timer (caller holds awdl_lock).
 * Returns true iff generation still matches and state is still running+up+attached+has_ops.
 * On TX error, applies bounded exponential backoff (220 -> 440 -> 880 -> 1760 -> 2000ms).
 * Sets *out_log_transition = true only on first error or first recovery (zero log spam).
 */
VAYU_F44_07_INLINE bool
vayu_awdl_hb_finish_tx(vayu_awdl_hb_state_t *st, uint32_t armed_gen, bool did_tx, bool tx_ok,
    bool awdl_on, bool awdl_up, bool attached, bool has_ops,
    uint32_t *out_next_delay_ms, bool *out_log_transition)
{
	bool transition = false;

	if (out_log_transition != NULL) {
		*out_log_transition = false;
	}
	if (st == NULL) {
		return false;
	}
	if (did_tx) {
		if (tx_ok) {
			st->hb_tx_ok++;
			if (st->consec_tx_err > 0) {
				transition = true;
			}
			st->consec_tx_err = 0;
			st->cur_period_ms = st->base_period_ms;
		} else {
			st->hb_tx_fail++;
			if (st->consec_tx_err == 0) {
				transition = true;
			}
			if (st->consec_tx_err < 16U) {
				st->consec_tx_err++;
			}
			uint32_t doubled = st->cur_period_ms * 2U;
			if (doubled > VAYU_AWDL_HB_MAX_BACKOFF_MS || doubled < st->cur_period_ms) {
				doubled = VAYU_AWDL_HB_MAX_BACKOFF_MS;
			}
			st->cur_period_ms = doubled;
		}
	}
	if (out_log_transition != NULL) {
		*out_log_transition = transition;
	}
	if (!st->enabled || !st->running || st->gen != armed_gen ||
	    !awdl_on || !awdl_up || !attached || !has_ops) {
		return false;
	}
	if (out_next_delay_ms != NULL) {
		*out_next_delay_ms = st->cur_period_ms;
	}
	return true;
}

#ifndef KERNEL
/* ============================================================================
 * 2. Zero-Secret Wi-Fi Config / PMK / Boot-Arg Parsers (vayu-wifi-up)
 * ============================================================================ */

#define VAYU_WIFI_UP_SSID_MAX   32U
#define VAYU_WIFI_UP_PASS_MIN   8U
#define VAYU_WIFI_UP_PASS_MAX   63U
#define VAYU_WIFI_UP_PMK_BYTES  32U
#define VAYU_WIFI_UP_PMK_HEX    64U

typedef struct {
	uint8_t  ssid[VAYU_WIFI_UP_SSID_MAX + 1U];
	uint32_t ssid_len;
	uint8_t  key[VAYU_WIFI_UP_PASS_MAX + 1U];
	uint32_t key_len;
	bool     have_key;
	bool     key_is_pmk;
	bool     open;
} vayu_wifi_up_conf_t;

typedef struct {
	bool     macos_wifi_native;
	bool     vayu_wifi_pmk_file;
	bool     macos_wifi_conf;
	bool     sweetd_enabled;
	bool     vayu_mac_airdrop;
	char     vayu_wifi_ssid[VAYU_WIFI_UP_SSID_MAX + 1U];
	uint32_t vayu_wifi_ssid_len;
} vayu_mac13_bootargs_t;

/* Volatile byte-by-byte zeroing so optimizing compilers never elide key wipes. */
VAYU_F44_07_INLINE void
vayu_wifi_up_secure_zero(void *ptr, size_t len)
{
	volatile uint8_t *p = (volatile uint8_t *)ptr;

	if (p == NULL) {
		return;
	}
	while (len-- > 0) {
		*p++ = 0;
	}
}

VAYU_F44_07_INLINE bool
vayu_wifi_up_parse_pmk_hex(const char *text, size_t len, uint8_t out[VAYU_WIFI_UP_PMK_BYTES])
{
	size_t i;

	if (text == NULL || out == NULL) {
		return false;
	}
	while (len > 0 && (text[0] == ' ' || text[0] == '\t' || text[0] == '\r' || text[0] == '\n')) {
		text++;
		len--;
	}
	while (len > 0 && (text[len - 1U] == ' ' || text[len - 1U] == '\t' ||
	    text[len - 1U] == '\r' || text[len - 1U] == '\n')) {
		len--;
	}
	if (len != VAYU_WIFI_UP_PMK_HEX) {
		return false;
	}
	for (i = 0; i < VAYU_WIFI_UP_PMK_BYTES; i++) {
		uint8_t hi = (uint8_t)text[2U * i];
		uint8_t lo = (uint8_t)text[2U * i + 1U];
		uint32_t vh = (hi >= '0' && hi <= '9') ? (uint32_t)(hi - '0') :
		    ((hi | 0x20U) >= 'a' && (hi | 0x20U) <= 'f') ? (uint32_t)((hi | 0x20U) - 'a' + 10U) : 0xffU;
		uint32_t vl = (lo >= '0' && lo <= '9') ? (uint32_t)(lo - '0') :
		    ((lo | 0x20U) >= 'a' && (lo | 0x20U) <= 'f') ? (uint32_t)((lo | 0x20U) - 'a' + 10U) : 0xffU;
		if (vh == 0xffU || vl == 0xffU) {
			vayu_wifi_up_secure_zero(out, VAYU_WIFI_UP_PMK_BYTES);
			return false;
		}
		out[i] = (uint8_t)((vh << 4) | vl);
	}
	return true;
}

VAYU_F44_07_INLINE void
vayu_wifi_up_trim(const char **p, size_t *len)
{
	const char *s = *p;
	size_t n = *len;

	while (n > 0 && (s[0] == ' ' || s[0] == '\t' || s[0] == '\r')) {
		s++;
		n--;
	}
	while (n > 0 && (s[n - 1U] == ' ' || s[n - 1U] == '\t' || s[n - 1U] == '\r')) {
		n--;
	}
	*p = s;
	*len = n;
}

VAYU_F44_07_INLINE bool
vayu_wifi_up_key_eq(const char *k, size_t klen, const char *lit)
{
	size_t i;

	for (i = 0; i < klen; i++) {
		if (lit[i] == '\0' || k[i] != lit[i]) {
			return false;
		}
	}
	return lit[klen] == '\0';
}

/*
 * Parse wifi.conf matching kernel vayu_wifi_rsn.c:503-641 semantics:
 *   key = value (supports `#` comments, quotes around values, CRLF/LF,
 *   ssid, psk/passphrase, pmk (64 hex), open=1/true/yes/on).
 * On failure, wipes `conf` completely and writes diagnostic reason to `*why`.
 */
VAYU_F44_07_INLINE bool
vayu_wifi_up_parse_conf(vayu_wifi_up_conf_t *conf, const char *text, size_t len, const char **why)
{
	size_t at = 0;

	if (why != NULL) {
		*why = "ok";
	}
	if (conf == NULL || text == NULL) {
		if (why != NULL) {
			*why = "null argument";
		}
		return false;
	}
	vayu_wifi_up_secure_zero(conf, sizeof(*conf));

	while (at < len) {
		const char *line = text + at;
		size_t llen = 0, i;
		bool has_eq = false;
		size_t eq_pos = 0;

		while (at + llen < len && line[llen] != '\n') {
			llen++;
		}
		at += llen + (at + llen < len ? 1U : 0U);
		for (i = 0; i < llen; i++) {
			if (line[i] == '#') {
				llen = i;
				break;
			}
		}
		vayu_wifi_up_trim(&line, &llen);
		if (llen == 0) {
			continue;
		}
		for (i = 0; i < llen; i++) {
			if (line[i] == '=') {
				has_eq = true;
				eq_pos = i;
				break;
			}
		}
		if (!has_eq) {
			if (why != NULL) {
				*why = "line without '='";
			}
			goto fail;
		}
		const char *k = line;
		size_t klen = eq_pos;
		const char *v = line + eq_pos + 1U;
		size_t vlen = llen - eq_pos - 1U;

		vayu_wifi_up_trim(&k, &klen);
		vayu_wifi_up_trim(&v, &vlen);
		if (vlen >= 2U && v[0] == '"' && v[vlen - 1U] == '"') {
			v++;
			vlen -= 2U;
		}
		if (klen == 0) {
			if (why != NULL) {
				*why = "empty key";
			}
			goto fail;
		}
		if (vayu_wifi_up_key_eq(k, klen, "ssid")) {
			if (vlen == 0 || vlen > VAYU_WIFI_UP_SSID_MAX) {
				if (why != NULL) {
					*why = "invalid ssid length";
				}
				goto fail;
			}
			vayu_wifi_up_secure_zero(conf->ssid, sizeof(conf->ssid));
			memcpy(conf->ssid, v, vlen);
			conf->ssid[vlen] = '\0';
			conf->ssid_len = (uint32_t)vlen;
		} else if (vayu_wifi_up_key_eq(k, klen, "psk") ||
		    vayu_wifi_up_key_eq(k, klen, "passphrase")) {
			if (vlen < VAYU_WIFI_UP_PASS_MIN || vlen > VAYU_WIFI_UP_PASS_MAX) {
				if (why != NULL) {
					*why = "invalid passphrase length";
				}
				goto fail;
			}
			vayu_wifi_up_secure_zero(conf->key, sizeof(conf->key));
			memcpy(conf->key, v, vlen);
			conf->key[vlen] = '\0';
			conf->key_len = (uint32_t)vlen;
			conf->have_key = true;
			conf->key_is_pmk = false;
		} else if (vayu_wifi_up_key_eq(k, klen, "pmk")) {
			uint8_t pmk[VAYU_WIFI_UP_PMK_BYTES];
			if (!vayu_wifi_up_parse_pmk_hex(v, vlen, pmk)) {
				vayu_wifi_up_secure_zero(pmk, sizeof(pmk));
				if (why != NULL) {
					*why = "pmk is not 64 hex digits";
				}
				goto fail;
			}
			vayu_wifi_up_secure_zero(conf->key, sizeof(conf->key));
			memcpy(conf->key, pmk, sizeof(pmk));
			vayu_wifi_up_secure_zero(pmk, sizeof(pmk));
			conf->key_len = VAYU_WIFI_UP_PMK_BYTES;
			conf->have_key = true;
			conf->key_is_pmk = true;
		} else if (vayu_wifi_up_key_eq(k, klen, "open")) {
			conf->open = (vlen == 1U && (v[0] == '1' || v[0] == 'y' || v[0] == 'Y')) ||
			    vayu_wifi_up_key_eq(v, vlen, "true") ||
			    vayu_wifi_up_key_eq(v, vlen, "yes") ||
			    vayu_wifi_up_key_eq(v, vlen, "on");
		}
	}

	if (conf->ssid_len == 0) {
		if (why != NULL) {
			*why = "missing ssid";
		}
		goto fail;
	}
	if (conf->open && conf->have_key) {
		if (why != NULL) {
			*why = "open=1 conflicts with key";
		}
		goto fail;
	}
	if (!conf->open && !conf->have_key) {
		if (why != NULL) {
			*why = "missing key or open=1";
		}
		goto fail;
	}
	return true;

fail:
	vayu_wifi_up_secure_zero(conf, sizeof(*conf));
	return false;
}

VAYU_F44_07_INLINE bool
vayu_bootarg_val_nonzero(const char *val, size_t vlen)
{
	bool nz = false;
	size_t i;

	if (val == NULL || vlen == 0) {
		return false;
	}
	for (i = 0; i < vlen; i++) {
		if (val[i] < '0' || val[i] > '9') {
			return false;
		}
		if (val[i] != '0') {
			nz = true;
		}
	}
	return nz;
}

/* Word-exact boot-arg parser matching macos_root.h & sweetd.c conventions. */
VAYU_F44_07_INLINE void
vayu_mac13_parse_bootargs(const char *bootargs, vayu_mac13_bootargs_t *out)
{
	const char *p = bootargs;

	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	if (p == NULL) {
		return;
	}
	while (*p != '\0') {
		const char *tok;
		size_t tlen = 0, eq = 0;
		bool has_eq = false;

		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		tok = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
			if (!has_eq && *p == '=') {
				has_eq = true;
				eq = tlen;
			}
			tlen++;
			p++;
		}
		if (!has_eq) {
			continue;
		}
		const char *k = tok;
		size_t klen = eq;
		const char *v = tok + eq + 1U;
		size_t vlen = tlen - eq - 1U;

		if (vayu_wifi_up_key_eq(k, klen, "macos_wifi_native")) {
			out->macos_wifi_native = vayu_bootarg_val_nonzero(v, vlen);
		} else if (vayu_wifi_up_key_eq(k, klen, "vayu_wifi_pmk_file")) {
			out->vayu_wifi_pmk_file = vayu_bootarg_val_nonzero(v, vlen);
		} else if (vayu_wifi_up_key_eq(k, klen, "macos_wifi_conf")) {
			out->macos_wifi_conf = vayu_bootarg_val_nonzero(v, vlen);
		} else if (vayu_wifi_up_key_eq(k, klen, "sweetd")) {
			/* sweetd.c:470 checks exact "sweetd=1" */
			out->sweetd_enabled = (vlen == 1U && v[0] == '1');
		} else if (vayu_wifi_up_key_eq(k, klen, "vayu_mac_airdrop")) {
			out->vayu_mac_airdrop = vayu_bootarg_val_nonzero(v, vlen);
		} else if (vayu_wifi_up_key_eq(k, klen, "vayu_wifi_ssid")) {
			if (vlen > 0 && vlen <= VAYU_WIFI_UP_SSID_MAX) {
				memcpy(out->vayu_wifi_ssid, v, vlen);
				out->vayu_wifi_ssid[vlen] = '\0';
				out->vayu_wifi_ssid_len = (uint32_t)vlen;
			}
		}
	}
}

/* Filter `/Users/<name>` entries before creating `Library/Preferences/ByHost`. */
VAYU_F44_07_INLINE bool
vayu_wifi_up_valid_username(const char *name)
{
	size_t i;

	if (name == NULL || name[0] == '\0' || name[0] == '.') {
		return false;
	}
	if (strcmp(name, "Shared") == 0 || strcmp(name, "Guest") == 0) {
		return false;
	}
	for (i = 0; name[i] != '\0'; i++) {
		unsigned char c = (unsigned char)name[i];
		if (c == '/' || c < 0x20U || c == 0x7fU) {
			return false;
		}
	}
	return i <= 64U;
}

/* ============================================================================
 * 3. sweetd Compatibility Helpers (matching sweetd.c & gunwest eyes.py)
 * ============================================================================ */

#define VAYU_SWEETD_PORT            5143U
#define VAYU_SWEETD_TOKEN_MIN_LEN   16U
#define VAYU_SWEETD_TOKEN_MAX_LEN   64U
#define VAYU_SWEETD_USB_SUBNET_BE   0x0a0b00U  /* 10.11.0.0/24 */
#define VAYU_SWEETD_END_MARKER      "__SWEETD_END__"

VAYU_F44_07_INLINE bool
vayu_sweetd_token_valid(const char *tok)
{
	size_t n = 0;

	if (tok == NULL) {
		return false;
	}
	while (tok[n] != '\0') {
		unsigned char c = (unsigned char)tok[n];
		if (c <= 0x20U || c >= 0x7fU) {
			return false; /* No whitespace or control characters */
		}
		n++;
		if (n > VAYU_SWEETD_TOKEN_MAX_LEN) {
			return false;
		}
	}
	return n >= VAYU_SWEETD_TOKEN_MIN_LEN;
}

/* Constant-time comparison matching sweetd.c:108-119 */
VAYU_F44_07_INLINE bool
vayu_sweetd_consttime_eq(const char *got, const char *want)
{
	size_t nw, ng, i;
	uint8_t diff = 0;

	if (got == NULL || want == NULL) {
		return false;
	}
	nw = strlen(want);
	ng = strlen(got);
	if (nw < VAYU_SWEETD_TOKEN_MIN_LEN || ng != nw) {
		return false;
	}
	for (i = 0; i < nw; i++) {
		diff |= (uint8_t)((uint8_t)got[i] ^ (uint8_t)want[i]);
	}
	return diff == 0;
}

/* Matches sweetd.c:521-522: host-order IPv4 in 10.11.0.0/24 */
VAYU_F44_07_INLINE bool
vayu_sweetd_peer_allowed(uint32_t peer_ipv4_host_order)
{
	return (peer_ipv4_host_order >> 8) == VAYU_SWEETD_USB_SUBNET_BE;
}
#endif /* !KERNEL */

#endif /* VAYU_MAC13_NET_SWEETD_F44_LOGIC_H */
