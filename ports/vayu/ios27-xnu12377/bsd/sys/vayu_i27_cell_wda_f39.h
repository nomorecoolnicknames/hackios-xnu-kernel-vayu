/*
 * vayu_i27_cell_wda_f39.h -- pure C11 freestanding helpers for Round f39 iOS 27 (XNU 12377)
 * hardware parity across cellular control/data plane, SMS WMS error 47 backoff, and cmdline
 * budget enforcement.
 *
 * No kernel-only headers, no dynamic allocation, no global mutable state. Compiles cleanly both
 * inside XNU 12377 (bsd/dev/vayu_cell_data.c, vayu_cell_net.c, vayu_sms.c) and in standalone
 * C11 host tests (-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined).
 */
#ifndef _VAYU_I27_CELL_WDA_F39_H_
#define _VAYU_I27_CELL_WDA_F39_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------------- cmdline budget */

#define VAYU_I27_F39_CMDLINE_MAX        3950u
#define VAYU_I27_F39_CMDLINE_HEADROOM   355u
#define VAYU_I27_F39_CMDLINE_USABLE_MAX (VAYU_I27_F39_CMDLINE_MAX - VAYU_I27_F39_CMDLINE_HEADROOM)

struct vayu_i27_f39_gates {
	bool umbrella_f38;        /* vayu_i27_f38=1 */
	bool umbrella_f39_hw;     /* vayu_i27_f39_hw=1 */
	bool cell27;              /* vayu_cell27=1 */
	bool cam27;               /* vayu_cam27=1 */
	bool bio27;               /* vayu_bio27=1 */
	uint32_t torch27;         /* vayu_torch27=3 */
	bool ruca_scoped;         /* vayu_ruca_scoped=1 */
	bool blastdoor;           /* vayu_blastdoor=1 */
	bool nbdroot_oslogcache;  /* nbdroot_oslogcache=1 */

	/* Derived parity defaults (overridable by explicit per-fix boot-args). */
	uint32_t wda_dl_agg;      /* 0 under umbrella+cell27, else 5 (QMAP) */
	bool wda_norm;            /* 1 under umbrella+cell27 */
	uint32_t cam_idle_ms;     /* 3000 ms default */
	bool cam_uw_fix;          /* 1 under umbrella+cam27 */
	bool cam_imx582_ghold;    /* 1 under umbrella+cam27 */
	uint32_t fp_qual_retry;   /* 2 under umbrella+bio27 */
	uint32_t fp_auth_retry;   /* 1 under umbrella+bio27 */
	uint32_t fp_btn_guard;    /* 2 under umbrella+bio27 */
};

static inline bool
vayu_i27_f39_cmdline_budget_ok(const char *cmdline, size_t *out_len, size_t *out_total)
{
	size_t len = (cmdline != NULL) ? strlen(cmdline) : 0u;
	size_t total;

	if (len > SIZE_MAX - VAYU_I27_F39_CMDLINE_HEADROOM) {
		if (out_len != NULL) {
			*out_len = len;
		}
		if (out_total != NULL) {
			*out_total = SIZE_MAX;
		}
		return false;
	}
	total = len + VAYU_I27_F39_CMDLINE_HEADROOM;
	if (out_len != NULL) {
		*out_len = len;
	}
	if (out_total != NULL) {
		*out_total = total;
	}
	return total <= VAYU_I27_F39_CMDLINE_MAX;
}

static inline bool
vayu_i27_f39_find_u32_arg(const char *cmdline, const char *key, uint32_t *out_val)
{
	size_t klen;
	const char *p;

	if (cmdline == NULL || key == NULL) {
		return false;
	}
	klen = strlen(key);
	if (klen == 0u) {
		return false;
	}
	p = cmdline;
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
		size_t tlen = (size_t)(p - tok);
		if (tlen > klen + 1u && memcmp(tok, key, klen) == 0 && tok[klen] == '=') {
			uint64_t val = 0u;
			size_t i = klen + 1u;
			bool valid = true;

			for (; i < tlen; i++) {
				char c = tok[i];
				if (c < '0' || c > '9') {
					valid = false;
					break;
				}
				val = val * 10u + (uint64_t)(c - '0');
				if (val > 0xffffffffULL) {
					valid = false;
					break;
				}
			}
			if (valid) {
				if (out_val != NULL) {
					*out_val = (uint32_t)val;
				}
				return true;
			}
		}
	}
	return false;
}

static inline void
vayu_i27_f39_parse_cmdline(const char *cmdline, struct vayu_i27_f39_gates *out)
{
	uint32_t v = 0u;
	bool umb;

	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));

	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_i27_f38", &v) && v != 0u) {
		out->umbrella_f38 = true;
	}
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_i27_f39_hw", &v) && v != 0u) {
		out->umbrella_f39_hw = true;
	}
	umb = out->umbrella_f38 || out->umbrella_f39_hw;

	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_cell27", &v) && v == 1u) {
		out->cell27 = true;
	}
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_cam27", &v) && v == 1u) {
		out->cam27 = true;
	}
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_bio27", &v) && v == 1u) {
		out->bio27 = true;
	}
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_torch27", &v)) {
		out->torch27 = v;
	}
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_ruca_scoped", &v) && v == 1u) {
		out->ruca_scoped = true;
	}
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_blastdoor", &v)) {
		out->blastdoor = (v == 1u);
	} else {
		out->blastdoor = umb;
	}
	if (vayu_i27_f39_find_u32_arg(cmdline, "nbdroot_oslogcache", &v) && v == 1u) {
		out->nbdroot_oslogcache = true;
	}

	/* Cellular defaults */
	out->wda_dl_agg = (umb && out->cell27) ? 0u : 5u;
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_cell_wda_dl_agg", &v) && v <= 0x11u) {
		out->wda_dl_agg = v;
	}
	out->wda_norm = (umb && out->cell27);
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_cell_wda_norm", &v)) {
		out->wda_norm = (v == 1u);
	}

	/* Camera defaults */
	out->cam_idle_ms = 3000u;
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_cam_idle_ms", &v)) {
		if (v < 500u) {
			v = 500u;
		} else if (v > 60000u) {
			v = 60000u;
		}
		out->cam_idle_ms = v;
	}
	out->cam_uw_fix = (umb && out->cam27);
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_cam_uw_fix", &v)) {
		out->cam_uw_fix = (v != 0u);
	}
	out->cam_imx582_ghold = (umb && out->cam27);
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_cam_imx582_ghold", &v)) {
		out->cam_imx582_ghold = (v != 0u);
	}

	/* Biometrics defaults */
	out->fp_qual_retry = (umb && out->bio27) ? 2u : 0u;
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_fp_qual_retry", &v) && v <= 2u) {
		out->fp_qual_retry = v;
	}
	out->fp_auth_retry = (umb && out->bio27) ? 1u : 0u;
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_fp_auth_retry", &v)) {
		out->fp_auth_retry = (v != 0u) ? 1u : 0u;
	}
	out->fp_btn_guard = (umb && out->bio27) ? 2u : 0u;
	if (vayu_i27_f39_find_u32_arg(cmdline, "vayu_fp_btn_guard", &v) && v <= 2u) {
		out->fp_btn_guard = v;
	}
}

/* -------------------------------------------------------------- WDA 0x0020 normalize policy */

#define VAYU_I27_WDA_MTU_FLOOR          1500u
#define VAYU_I27_WDA_DL_SIZE_FIX        2048u

enum vayu_i27_wda_action {
	VAYU_WDA_ACT_ACCEPT = 0,          /* reply is usable or normalization already ran/off */
	VAYU_WDA_ACT_ACCEPT_BENIGN_DL0,   /* DL agg=0 already: small 0x3f TLV 0x16 is benign, no retry */
	VAYU_WDA_ACT_RESEND_DL0_2048      /* DL agg!=0 with 0 < dl_size < 1500: 1-shot resend (0, 1 x 2048) */
};

struct vayu_i27_wda_state {
	uint32_t wda_dl_agg;
	bool wda_norm;
	bool wda_norm_done;
};

static inline void
vayu_i27_wda_state_init(struct vayu_i27_wda_state *st, bool umbrella_on, bool explicit_dl_agg,
    uint32_t dl_agg_val, bool explicit_norm, bool norm_val)
{
	if (st == NULL) {
		return;
	}
	st->wda_dl_agg = umbrella_on ? 0u : 5u;
	if (explicit_dl_agg && dl_agg_val <= 0x11u) {
		st->wda_dl_agg = dl_agg_val;
	}
	st->wda_norm = umbrella_on;
	if (explicit_norm) {
		st->wda_norm = norm_val;
	}
	st->wda_norm_done = false;
}

/*
 * Decide what to do after receiving a WDA Set Data Format (0x0020) reply.
 * Strictly 1-shot: once wda_norm_done is true, never asks for another resend.
 * Critically: when DL aggregation is already 0 (either requested as 0 or applied as 0 by the
 * modem), a small TLV 0x16 such as 0x3f is benign (the modem ignores DL aggregation sizing when
 * aggregation is disabled) and must NOT trigger a retry loop.
 */
static inline enum vayu_i27_wda_action
vayu_i27_wda_decide(struct vayu_i27_wda_state *st, uint32_t req_dl_agg, bool resp_dl_valid,
    uint32_t resp_dl_agg, bool resp_dl_size_valid, uint32_t resp_dl_size)
{
	bool dl_size_bad;

	if (st == NULL || !st->wda_norm || st->wda_norm_done) {
		return VAYU_WDA_ACT_ACCEPT;
	}
	st->wda_norm_done = true; /* strict 1-shot latch regardless of outcome */
	if (!resp_dl_size_valid) {
		return VAYU_WDA_ACT_ACCEPT;
	}
	dl_size_bad = (resp_dl_size > 0u && resp_dl_size < VAYU_I27_WDA_MTU_FLOOR);
	if (!dl_size_bad) {
		return VAYU_WDA_ACT_ACCEPT;
	}
	if (req_dl_agg == 0u || (resp_dl_valid && resp_dl_agg == 0u)) {
		return VAYU_WDA_ACT_ACCEPT_BENIGN_DL0;
	}
	return VAYU_WDA_ACT_RESEND_DL0_2048;
}

/* ----------------------------------------------------- cellular RX MRU / TX MTU & route guard */

#define VAYU_I27_CELL_RX_MRU_FLOOR      1500u

/* RX accepts up to max(ifnet_mtu(ifp), 1500u) so carriers sending 1500B frames on a 1280/1420 MTU
 * PDP context are not dropped on receive. */
static inline uint32_t
vayu_i27_cell_rx_limit(uint32_t mtu_val)
{
	return (mtu_val > VAYU_I27_CELL_RX_MRU_FLOOR) ? mtu_val : VAYU_I27_CELL_RX_MRU_FLOOR;
}

/* TX stays strictly at ifnet_mtu(ifp). */
static inline uint32_t
vayu_i27_cell_tx_limit(uint32_t mtu_val)
{
	return mtu_val;
}

static inline bool
vayu_i27_cell_rx_accept(size_t pkt_len, uint32_t mtu_val)
{
	return pkt_len > 0u && pkt_len <= (size_t)vayu_i27_cell_rx_limit(mtu_val);
}

static inline bool
vayu_i27_cell_tx_accept(size_t pkt_len, uint32_t mtu_val)
{
	return pkt_len > 0u && pkt_len <= (size_t)vayu_i27_cell_tx_limit(mtu_val);
}

enum vayu_i27_route_action {
	VAYU_ROUTE_ACT_NONE = 0,          /* session not eligible for default route */
	VAYU_ROUTE_ACT_SKIP_OTHER_IF,     /* default route belongs to another iface (e.g. en0): keep it */
	VAYU_ROUTE_ACT_ADD_ONLY,          /* no existing default route: add via pdp_ip0 gateway */
	VAYU_ROUTE_ACT_DELETE_AND_ADD     /* existing default route is ours (pdp_ip0/en1): replace stale */
};

/*
 * Plan a default-route reassert for pdp_ip0/en1.
 * Note: intentionally does NOT gate on `!applied_route_set`, because a stale route_set=true after
 * configd/network transitions was what prevented pdp_ip0 from recovering. Instead it inspects the
 * current default route's owning interface and refuses to delete routes owned by another interface
 * (such as en0 Wi-Fi).
 */
static inline enum vayu_i27_route_action
vayu_i27_route_reassert_plan(bool default_route_enabled, bool session_up, bool fully_configured,
    uint32_t gateway, bool has_existing_default, const char *existing_ifname,
    const char *our_ifname)
{
	if (!default_route_enabled || !session_up || !fully_configured || gateway == 0u ||
	    our_ifname == NULL || our_ifname[0] == '\0') {
		return VAYU_ROUTE_ACT_NONE;
	}
	if (!has_existing_default) {
		return VAYU_ROUTE_ACT_ADD_ONLY;
	}
	if (existing_ifname == NULL || strcmp(existing_ifname, our_ifname) != 0) {
		return VAYU_ROUTE_ACT_SKIP_OTHER_IF;
	}
	return VAYU_ROUTE_ACT_DELETE_AND_ADD;
}

/* ----------------------------------------------------- SMS WMS error 47 & quiet log dedup */

#define VAYU_SMS_QMI_ERR_DEVICE_NOT_READY   47u
#define VAYU_SMS_NOT_READY_RETRY_MS         5000u
#define VAYU_SMS_NOT_READY_MAX_RETRIES      6u

struct vayu_i27_sms_refresh_state {
	bool store_not_ready;
	uint32_t not_ready_retries;
	uint64_t retry_at_ms;
	bool quiet_zero_logged;
	uint32_t quiet_last_count;
	bool quiet_have_last;
};

static inline void
vayu_i27_sms_refresh_init(struct vayu_i27_sms_refresh_state *st)
{
	if (st == NULL) {
		return;
	}
	memset(st, 0, sizeof(*st));
}

/*
 * Evaluate a WMS List Messages reply.
 * Returns true if the caller must break out of the tag loop and skip the 20-slot sms_raw_read()
 * sweep (QMI error 47 DEVICE_NOT_READY). Schedules a bounded 5s retry (up to 6 retries).
 */
static inline bool
vayu_i27_sms_on_list_reply(struct vayu_i27_sms_refresh_state *st, int qmi_ret, uint32_t qmi_err,
    uint64_t now_ms, bool *out_schedule_retry, uint64_t *out_next_refresh_ms)
{
	if (out_schedule_retry != NULL) {
		*out_schedule_retry = false;
	}
	if (st == NULL) {
		return false;
	}
	if (qmi_ret == 0) {
		st->store_not_ready = false;
		st->not_ready_retries = 0u;
		st->retry_at_ms = 0u;
		return false;
	}
	if (qmi_err == VAYU_SMS_QMI_ERR_DEVICE_NOT_READY) {
		st->store_not_ready = true;
		if (st->not_ready_retries < VAYU_SMS_NOT_READY_MAX_RETRIES) {
			st->not_ready_retries++;
			st->retry_at_ms = now_ms + (uint64_t)VAYU_SMS_NOT_READY_RETRY_MS;
			if (out_schedule_retry != NULL) {
				*out_schedule_retry = true;
			}
			if (out_next_refresh_ms != NULL) {
				*out_next_refresh_ms = st->retry_at_ms;
			}
		}
		return true;
	}
	return false;
}

/*
 * Dedup quiet 0-message log lines from periodic sms_refresh_store(..., quiet=true) sweeps.
 * Non-quiet calls always log. Quiet calls log non-zero counts or the first 0-message observation,
 * and suppress repeated quiet 0-message lines until a non-zero count is seen.
 */
static inline bool
vayu_i27_sms_should_log_count(struct vayu_i27_sms_refresh_state *st, bool quiet, uint32_t count)
{
	if (!quiet || st == NULL) {
		if (st != NULL) {
			st->quiet_have_last = true;
			st->quiet_last_count = count;
			st->quiet_zero_logged = (count == 0u);
		}
		return true;
	}
	if (count == 0u) {
		if (st->quiet_zero_logged) {
			return false;
		}
		st->quiet_zero_logged = true;
		st->quiet_have_last = true;
		st->quiet_last_count = 0u;
		return true;
	}
	st->quiet_zero_logged = false;
	st->quiet_have_last = true;
	st->quiet_last_count = count;
	return true;
}

#endif /* _VAYU_I27_CELL_WDA_F39_H_ */
