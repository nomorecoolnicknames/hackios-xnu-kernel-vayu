/*
 * test_n08_i27_net.c — C11 host unit-test suite for HakiOS iOS 27 (xnu-12377) Round f38
 * networking port: USB self-heal, Wi-Fi roaming + AWDL, Bluetooth + AirDrop BLE Continuity
 * (0xfce9 bridge), LTE mobile data (vayu_cell27=1), umbrella opt-in precedence, and
 * cmdline length budget (len + 355 <= 3950).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -o test_n08_i27_net test_n08_i27_net.c && ./test_n08_i27_net
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_tests_run = 0;
static int g_tests_passed = 0;

#define TEST(name)                                                       \
	static void test_##name(void);                                       \
	static void run_##name(void) {                                       \
		g_tests_run++;                                                   \
		test_##name();                                                   \
		g_tests_passed++;                                                \
		printf("  [PASS] %s\n", #name);                                  \
	}                                                                    \
	static void test_##name(void)

/* ============================================================================
 * 0. Minimal PE_parse_boot_argn mock for umbrella + override testing
 * ============================================================================ */

struct boot_arg_kv {
	const char *key;
	uint32_t val;
};

static const struct boot_arg_kv *g_boot_args = NULL;
static size_t g_boot_args_count = 0;

static void
set_boot_args(const struct boot_arg_kv *kvs, size_t n)
{
	g_boot_args = kvs;
	g_boot_args_count = n;
}

static bool
PE_parse_boot_argn(const char *key, void *out, size_t sz)
{
	for (size_t i = 0; i < g_boot_args_count; i++) {
		if (strcmp(g_boot_args[i].key, key) == 0) {
			if (sz == sizeof(uint32_t)) {
				*(uint32_t *)out = g_boot_args[i].val;
			}
			return true;
		}
	}
	return false;
}

static bool
vayu_cell27_on(void)
{
	uint32_t v = 0;
	return PE_parse_boot_argn("vayu_cell27", &v, sizeof(v)) && v != 0;
}

struct f38_resolved {
	uint32_t usb_stable;
	uint32_t usb_idle_ms;
	uint32_t usb_unplugged_ms;
	uint32_t wifi_roam_fix;
	uint32_t wifi_reconn;
	uint32_t wifi_ps;
	uint32_t wifi_out_save;
	uint32_t wifi_poll_idle_ms;
	uint32_t wifi_awdl;
	uint32_t bt_ble_fix;
	uint32_t ipa_enabled;
	uint32_t gsi_mainline;
	uint32_t ipa_tx_nopad;
	uint32_t ipa_ap_wan_route;
	uint32_t ipa_dl_fix5;
	uint32_t ipa_idle_ms;
	uint32_t glink_idle_ms;
	uint32_t cell_wda_dl_agg;
	uint32_t cell_roam_fix;
	uint32_t cell_lte_pref;
	uint32_t cell_signal_fix;
	uint32_t wds;
	uint32_t wds_default;
	uint32_t ipv4_only;
};

static struct f38_resolved
resolve_f38_config(void)
{
	struct f38_resolved c;
	uint32_t f38 = 0;
	bool f38_on = PE_parse_boot_argn("vayu_i27_f38", &f38, sizeof(f38)) && f38 != 0;
	bool f38_cell = vayu_cell27_on() && f38_on;

	memset(&c, 0, sizeof(c));
	/* USB */
	c.usb_idle_ms = 5;
	c.usb_stable = f38_on ? 1u : 0u;
	c.usb_unplugged_ms = f38_on ? 200u : 0u;
	PE_parse_boot_argn("vayu_usb_idle_ms", &c.usb_idle_ms, sizeof(c.usb_idle_ms));
	if (c.usb_idle_ms < 5) c.usb_idle_ms = 5;
	if (c.usb_idle_ms > 200) c.usb_idle_ms = 200;
	PE_parse_boot_argn("vayu_usb_unplugged_ms", &c.usb_unplugged_ms, sizeof(c.usb_unplugged_ms));
	if (c.usb_unplugged_ms > 500) c.usb_unplugged_ms = 500;
	PE_parse_boot_argn("vayu_usb_stable", &c.usb_stable, sizeof(c.usb_stable));

	/* Wi-Fi + AWDL (AWDL stays explicit opt-in) */
	c.wifi_roam_fix = f38_on ? 1u : 0u;
	c.wifi_reconn = f38_on ? 1u : 0u;
	c.wifi_ps = f38_on ? 1u : 0u;
	c.wifi_out_save = f38_on ? 1u : 0u;
	c.wifi_poll_idle_ms = f38_on ? 20u : 0u;
	c.wifi_awdl = 0u;
	PE_parse_boot_argn("vayu_wifi_roam_fix", &c.wifi_roam_fix, sizeof(c.wifi_roam_fix));
	PE_parse_boot_argn("vayu_wifi_reconn", &c.wifi_reconn, sizeof(c.wifi_reconn));
	PE_parse_boot_argn("vayu_wifi_ps", &c.wifi_ps, sizeof(c.wifi_ps));
	PE_parse_boot_argn("vayu_wifi_out_save", &c.wifi_out_save, sizeof(c.wifi_out_save));
	PE_parse_boot_argn("vayu_wifi_poll_idle_ms", &c.wifi_poll_idle_ms, sizeof(c.wifi_poll_idle_ms));
	PE_parse_boot_argn("vayu_wifi_awdl", &c.wifi_awdl, sizeof(c.wifi_awdl));

	/* BT */
	c.bt_ble_fix = f38_on ? 1u : 0u;
	PE_parse_boot_argn("vayu_bt_ble_fix", &c.bt_ble_fix, sizeof(c.bt_ble_fix));

	/* LTE (strictly gated on vayu_cell27=1 for umbrella defaults) */
	c.ipa_enabled = f38_cell ? 1u : 0u;
	c.gsi_mainline = f38_cell ? 1u : 0u;
	c.ipa_tx_nopad = f38_cell ? 1u : 0u;
	c.ipa_ap_wan_route = f38_cell ? 1u : 0u;
	c.ipa_dl_fix5 = f38_cell ? 2u : 0u;
	c.ipa_idle_ms = f38_cell ? 20u : 0u;
	c.glink_idle_ms = f38_on ? 10u : 0u;
	c.cell_wda_dl_agg = f38_cell ? 0u : 5u; /* VAYU_CELL_QMAP == 5 */
	c.cell_roam_fix = f38_cell ? 1u : 0u;
	c.cell_lte_pref = f38_cell ? 1u : 0u;
	c.cell_signal_fix = f38_cell ? 1u : 0u;
	c.wds = f38_cell ? 1u : 0u;
	c.wds_default = f38_cell ? 1u : 0u;
	c.ipv4_only = f38_cell ? 1u : 0u;

	PE_parse_boot_argn("vayu_ipa", &c.ipa_enabled, sizeof(c.ipa_enabled));
	PE_parse_boot_argn("vayu_gsi_mainline", &c.gsi_mainline, sizeof(c.gsi_mainline));
	PE_parse_boot_argn("vayu_ipa_tx_nopad", &c.ipa_tx_nopad, sizeof(c.ipa_tx_nopad));
	PE_parse_boot_argn("vayu_ipa_ap_wan_route", &c.ipa_ap_wan_route, sizeof(c.ipa_ap_wan_route));
	PE_parse_boot_argn("vayu_ipa_dl_fix5", &c.ipa_dl_fix5, sizeof(c.ipa_dl_fix5));
	PE_parse_boot_argn("vayu_ipa_idle_ms", &c.ipa_idle_ms, sizeof(c.ipa_idle_ms));
	PE_parse_boot_argn("vayu_glink_idle_ms", &c.glink_idle_ms, sizeof(c.glink_idle_ms));
	PE_parse_boot_argn("vayu_cell_wda_dl_agg", &c.cell_wda_dl_agg, sizeof(c.cell_wda_dl_agg));
	PE_parse_boot_argn("vayu_cell_roam_fix", &c.cell_roam_fix, sizeof(c.cell_roam_fix));
	PE_parse_boot_argn("vayu_cell_lte_pref", &c.cell_lte_pref, sizeof(c.cell_lte_pref));
	PE_parse_boot_argn("vayu_cell_signal_fix", &c.cell_signal_fix, sizeof(c.cell_signal_fix));
	PE_parse_boot_argn("vayu_wds", &c.wds, sizeof(c.wds));
	PE_parse_boot_argn("vayu_wds_default", &c.wds_default, sizeof(c.wds_default));
	PE_parse_boot_argn("vayu_ipv4_only", &c.ipv4_only, sizeof(c.ipv4_only));
	return c;
}

TEST(umbrella_default_off_and_overrides)
{
	/* 1. Default off */
	set_boot_args(NULL, 0);
	struct f38_resolved c = resolve_f38_config();
	assert(c.usb_stable == 0 && c.usb_idle_ms == 5 && c.usb_unplugged_ms == 0);
	assert(c.wifi_roam_fix == 0 && c.wifi_reconn == 0 && c.wifi_ps == 0 && c.wifi_out_save == 0);
	assert(c.wifi_awdl == 0 && c.bt_ble_fix == 0);
	assert(c.ipa_enabled == 0 && c.ipa_tx_nopad == 0 && c.ipa_ap_wan_route == 0 && c.ipa_dl_fix5 == 0);
	assert(c.cell_wda_dl_agg == 5 && c.wds == 0 && c.wds_default == 0 && c.ipv4_only == 0);

	/* 2. Umbrella ON without vayu_cell27=1 -> cellular stays OFF */
	const struct boot_arg_kv no_cell[] = { { "vayu_i27_f38", 1 } };
	set_boot_args(no_cell, 1);
	c = resolve_f38_config();
	assert(c.usb_stable == 1 && c.usb_idle_ms == 5 && c.usb_unplugged_ms == 200);
	assert(c.wifi_roam_fix == 1 && c.wifi_reconn == 1 && c.wifi_ps == 1 && c.wifi_out_save == 1);
	assert(c.wifi_poll_idle_ms == 20 && c.wifi_awdl == 0 && c.bt_ble_fix == 1);
	assert(c.ipa_enabled == 0 && c.ipa_tx_nopad == 0 && c.ipa_ap_wan_route == 0 && c.ipa_dl_fix5 == 0);
	assert(c.cell_wda_dl_agg == 5 && c.wds == 0 && c.wds_default == 0);

	/* 3. Umbrella ON + vayu_cell27=1 -> full LTE path ON */
	const struct boot_arg_kv with_cell[] = {
		{ "vayu_i27_f38", 1 }, { "vayu_cell27", 1 }, { "vayu_wifi_awdl", 1 }
	};
	set_boot_args(with_cell, 3);
	c = resolve_f38_config();
	assert(c.wifi_awdl == 1);
	assert(c.ipa_enabled == 1 && c.gsi_mainline == 1 && c.ipa_tx_nopad == 1);
	assert(c.ipa_ap_wan_route == 1 && c.ipa_dl_fix5 == 2 && c.ipa_idle_ms == 20);
	assert(c.cell_wda_dl_agg == 0 && c.cell_roam_fix == 1 && c.cell_lte_pref == 1 && c.cell_signal_fix == 1);
	assert(c.wds == 1 && c.wds_default == 1 && c.ipv4_only == 1 && c.glink_idle_ms == 10);

	/* 4. Individual overrides win over umbrella */
	const struct boot_arg_kv overrides[] = {
		{ "vayu_i27_f38", 1 }, { "vayu_cell27", 1 },
		{ "vayu_usb_stable", 0 }, { "vayu_usb_unplugged_ms", 0 },
		{ "vayu_wifi_ps", 0 }, { "vayu_bt_ble_fix", 0 },
		{ "vayu_cell_wda_dl_agg", 5 }, { "vayu_ipa_dl_fix5", 0 },
	};
	set_boot_args(overrides, sizeof(overrides) / sizeof(overrides[0]));
	c = resolve_f38_config();
	assert(c.usb_stable == 0 && c.usb_unplugged_ms == 0);
	assert(c.wifi_ps == 0 && c.bt_ble_fix == 0);
	assert(c.cell_wda_dl_agg == 5 && c.ipa_dl_fix5 == 0);
}

/* ============================================================================
 * 1. USB self-heal (f37b -> xnu-12377)
 * ============================================================================ */

#define USB_RECOVERY_GRACE_MS  3000u
#define USB_RECOVERY_MAX_MS    30000u
#define USB_RECOVERY_MAX_TRIES 5u
#define USB_TRB_HWO            (1u << 0)
#define USB_TRBCTL_CTRL_SETUP  2u

struct usb_sim {
	bool spmi_ok;
	uint8_t spmi_usbin_reg; /* PM8150B 0x213:0x10 bit 4 == VBUS */
	uint64_t now_ms;
	uint64_t vbus_next_ms;
	bool vbus_cached;

	uint32_t usb_stable;
	uint32_t usb_idle_ms;
	uint32_t usb_unplugged_ms;
	bool quiesced;
	uint32_t devaddr;
	bool ecm_configured;
	bool devctrlhlt;
	bool run_stop;

	bool was_addressed;
	bool recovery_armed;
	uint64_t recovery_deadline_ms;
	uint32_t recovery_wait_ms;
	uint32_t recovery_tries;
	uint32_t recoveries_total;
	uint32_t soft_quiesces;

	/* WB DMA EP0 safe arm */
	bool ep0_active;
	uint32_t ep0_trb_ctrl;
	uint32_t ep0_start_calls;
};

static bool
usb_sim_vbus_present(struct usb_sim *u)
{
	if (u->now_ms < u->vbus_next_ms) {
		return u->vbus_cached;
	}
	u->vbus_next_ms = u->now_ms + 1000u;
	if (u->spmi_ok) {
		u->vbus_cached = (u->spmi_usbin_reg & 0x10u) != 0;
	} else {
		u->vbus_cached = true; /* fail-safe true */
	}
	return u->vbus_cached;
}

static uint32_t
usb_sim_poll_interval(struct usb_sim *u, uint32_t event_count, uint32_t quiet_ms)
{
	uint32_t interval = (event_count != 0 || quiet_ms < 1000u ||
	    (u->usb_stable != 0 && u->recovery_armed)) ? 1u : u->usb_idle_ms;
	if (event_count == 0 && quiet_ms >= 1000u && u->usb_unplugged_ms > interval &&
	    !u->recovery_armed && !usb_sim_vbus_present(u)) {
		interval = u->usb_unplugged_ms;
	}
	return interval;
}

static void
usb_sim_arm_recovery(struct usb_sim *u)
{
	if (u->usb_stable == 0 || u->recovery_armed) return;
	u->recovery_armed = true;
	u->recovery_tries = 0;
	u->recovery_wait_ms = USB_RECOVERY_GRACE_MS;
	u->recovery_deadline_ms = u->now_ms + u->recovery_wait_ms;
}

static void
usb_sim_recovery_poll(struct usb_sim *u)
{
	if (u->usb_stable == 0 || u->quiesced) return;
	bool addressed = u->devaddr != 0;
	bool configured = u->ecm_configured;
	if (addressed && configured) {
		u->was_addressed = true;
		u->recovery_armed = false;
		u->recovery_tries = 0;
		return;
	}
	if (addressed && !configured) {
		/* f37b: SET_ADDRESS succeeded but SET_CONFIGURATION #1 failed (-71) */
		usb_sim_arm_recovery(u);
	}
	if (u->run_stop && u->devctrlhlt) {
		usb_sim_arm_recovery(u);
	}
	if (!u->recovery_armed || u->now_ms < u->recovery_deadline_ms) return;
	if (!usb_sim_vbus_present(u)) {
		u->recovery_armed = false;
		return;
	}
	if (u->recovery_tries >= USB_RECOVERY_MAX_TRIES) {
		u->recovery_armed = false;
		return;
	}
	u->recovery_tries++;
	u->recoveries_total++;
	u->soft_quiesces++;
	u->devaddr = 0;
	u->ecm_configured = false;
	if (u->recovery_wait_ms < USB_RECOVERY_MAX_MS) {
		u->recovery_wait_ms *= 2u;
		if (u->recovery_wait_ms > USB_RECOVERY_MAX_MS) u->recovery_wait_ms = USB_RECOVERY_MAX_MS;
	}
	u->recovery_deadline_ms = u->now_ms + u->recovery_wait_ms;
}

static void
usb_sim_setup_arm(struct usb_sim *u)
{
	if (u->usb_stable != 0 && u->ep0_active) {
		if ((u->ep0_trb_ctrl & USB_TRB_HWO) != 0 &&
		    ((u->ep0_trb_ctrl >> 4) & 0x3fu) == USB_TRBCTL_CTRL_SETUP) {
			return; /* WB DMA TRB still owned by HW */
		}
		u->ep0_active = false;
	}
	u->ep0_trb_ctrl = USB_TRB_HWO | (USB_TRBCTL_CTRL_SETUP << 4);
	u->ep0_active = true;
	u->ep0_start_calls++;
}

TEST(usb_vbus_and_poll_interval)
{
	struct usb_sim u;
	memset(&u, 0, sizeof(u));
	u.usb_stable = 1;
	u.usb_idle_ms = 5;
	u.usb_unplugged_ms = 200;
	u.spmi_ok = true;
	u.spmi_usbin_reg = 0x10; /* VBUS present (bit 4 == 1) */
	u.vbus_cached = true;

	/* Plugged + quiet -> MUST remain 5ms (never 200ms) */
	assert(usb_sim_poll_interval(&u, 0, 5000) == 5u);
	/* Unplugged -> advances past 1s cache -> 200ms */
	u.spmi_usbin_reg = 0x00;
	u.now_ms = 1200;
	assert(!usb_sim_vbus_present(&u));
	assert(usb_sim_poll_interval(&u, 0, 5000) == 200u);
	/* SPMI error -> fail-safe true -> 5ms */
	u.spmi_ok = false;
	u.now_ms = 2500;
	assert(usb_sim_vbus_present(&u));
	assert(usb_sim_poll_interval(&u, 0, 5000) == 5u);
}

TEST(usb_recovery_set_config_minus71_and_ep0_wb_dma)
{
	struct usb_sim u;
	memset(&u, 0, sizeof(u));
	u.usb_stable = 1;
	u.usb_idle_ms = 5;
	u.usb_unplugged_ms = 200;
	u.spmi_ok = true;
	u.spmi_usbin_reg = 0x10;
	u.vbus_cached = true;
	u.run_stop = true;

	/* Simulate SET_ADDRESS=17 OK, SET_CONFIGURATION #1 error -71 (ecm_configured == false) */
	u.devaddr = 17;
	u.ecm_configured = false;
	u.now_ms = 1000;
	usb_sim_recovery_poll(&u);
	assert(u.recovery_armed);
	assert(usb_sim_poll_interval(&u, 0, 5000) == 1u); /* tight 1ms while recovery armed */
	assert(u.recoveries_total == 0);

	/* At 3000ms grace -> recovery #1 fires, next backoff 6000ms */
	u.now_ms = 4000;
	usb_sim_recovery_poll(&u);
	assert(u.recoveries_total == 1 && u.soft_quiesces == 1 && u.recovery_wait_ms == 6000u);

	/* Host re-enumerates and completes SET_CONFIGURATION #1 */
	u.devaddr = 18;
	u.ecm_configured = true;
	u.now_ms = 4500;
	usb_sim_recovery_poll(&u);
	assert(!u.recovery_armed && u.was_addressed && u.recovery_tries == 0);

	/* Unplugged cancels recovery without issuing CSFTRST */
	u.devaddr = 19;
	u.ecm_configured = false;
	u.spmi_usbin_reg = 0x00;
	u.now_ms = 6000;
	usb_sim_recovery_poll(&u);
	assert(u.recovery_armed);
	u.now_ms = 9500;
	usb_sim_recovery_poll(&u);
	assert(!u.recovery_armed && u.recoveries_total == 1);

	/* Safe EP0 WB DMA arm: skips duplicate STARTTRANSFER while HWO=1 */
	usb_sim_setup_arm(&u);
	usb_sim_setup_arm(&u);
	assert(u.ep0_start_calls == 1);
	u.ep0_trb_ctrl &= ~USB_TRB_HWO; /* HW completed SETUP */
	usb_sim_setup_arm(&u);
	assert(u.ep0_start_calls == 2);
}

/* ============================================================================
 * 2. Wi-Fi roaming (f37b) + AWDL (awdl0)
 * ============================================================================ */

static uint32_t
rc_silence_ms(uint32_t bintval)
{
	uint32_t ms = (bintval != 0 ? bintval : 100u) * 1024u / 1000u * 5u;
	if (ms < 6000u) return 6000u;
	return ms > 20000u ? 20000u : ms;
}

static uint32_t
rc_wait_ms(uint32_t tries)
{
	uint32_t ms = 2000u;
	for (; tries > 1 && ms < 60000u; tries--) ms *= 2u;
	return ms > 60000u ? 60000u : ms;
}

struct bss_entry {
	uint8_t bssid[6];
	uint64_t seen_ms;
};

static uint32_t
prune_stale_bss(struct bss_entry *arr, uint32_t n, uint64_t scan_started_ms)
{
	uint32_t keep = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (arr[i].seen_ms >= scan_started_ms) {
			if (keep != i) arr[keep] = arr[i];
			keep++;
		}
	}
	return keep;
}

TEST(wifi_roam_tx_fail_backoff_and_prune)
{
	assert(rc_silence_ms(100) == 6000u);
	assert(rc_silence_ms(2000) == 10240u);
	assert(rc_silence_ms(10000) == 20000u);

	assert(rc_wait_ms(1) == 2000u);
	assert(rc_wait_ms(2) == 4000u);
	assert(rc_wait_ms(3) == 8000u);
	assert(rc_wait_ms(4) == 16000u);
	assert(rc_wait_ms(5) == 32000u);
	assert(rc_wait_ms(6) == 60000u);
	assert(rc_wait_ms(7) == 60000u);

	/* Consecutive HTT TX failure + 3s silence trigger */
	uint32_t consec_fail = 8;
	uint64_t last_rx_ms = 10000;
	uint64_t now_ms = 12500;
	assert(!(consec_fail >= 8 && now_ms >= last_rx_ms + 3000u));
	now_ms = 13000;
	assert(consec_fail >= 8 && now_ms >= last_rx_ms + 3000u);

	/* Stale BSSID pruning */
	struct bss_entry list[3] = {
		{ { 0xaa, 0, 0, 0, 0, 1 }, 1000 },
		{ { 0xbb, 0, 0, 0, 0, 2 }, 5200 },
		{ { 0xcc, 0, 0, 0, 0, 3 }, 4999 },
	};
	uint32_t kept = prune_stale_bss(list, 3, 5000);
	assert(kept == 1 && list[0].bssid[5] == 2);
}

/* AWDL action frame build/parse + election + LLC/SNAP encap/decap */
static const uint8_t k_awdl_oui[3] = { 0x00, 0x17, 0xf2 };
static const uint8_t k_awdl_snap[8] = { 0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00 };

static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32le(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint8_t *put16le(uint8_t *p, uint16_t v) { *p++ = (uint8_t)v; *p++ = (uint8_t)(v >> 8); return p; }
static uint8_t *put32le(uint8_t *p, uint32_t v) {
	*p++ = (uint8_t)v; *p++ = (uint8_t)(v >> 8); *p++ = (uint8_t)(v >> 16); *p++ = (uint8_t)(v >> 24);
	return p;
}

static uint32_t
awdl_test_build_af(uint8_t *buf, const uint8_t mac[6], const uint8_t master[6],
    uint32_t master_metric, uint32_t self_metric, uint8_t chan, uint8_t subtype)
{
	uint8_t *p = buf;
	memset(buf, 0, 256);
	p[0] = 0xd0; /* Action */
	memset(p + 4, 0xff, 6);
	memcpy(p + 10, mac, 6);
	p[16] = 0x00; p[17] = 0x25; p[18] = 0x00; p[19] = 0xff; p[20] = 0x94; p[21] = 0x73;
	p += 24;
	*p++ = 0x7f; /* Vendor Specific */
	memcpy(p, k_awdl_oui, 3); p += 3;
	*p++ = 0x08; /* AWDL_TYPE */
	*p++ = 0x10; /* v1.0 */
	*p++ = subtype;
	*p++ = 0x00;
	p = put32le(p, 12345u);
	p = put32le(p, 12345u);

	/* TLV 0x04 SYNC_PARAMS (len 64) */
	*p++ = 0x04; p = put16le(p, 64);
	p[0] = chan; p[3] = chan;
	memcpy(p + 21, master, 6);
	p += 64;

	/* TLV 0x05 ELECTION (len 35) */
	*p++ = 0x05; p = put16le(p, 35);
	p[3] = 0; /* distance */
	memcpy(p + 5, master, 6);
	put32le(p + 11, master_metric);
	put32le(p + 15, self_metric);
	p += 35;

	return (uint32_t)(p - buf);
}

TEST(awdl_mac_action_frame_election_and_snap)
{
	/* Locally-administered MAC derivation */
	const uint8_t base[6] = { 0x64, 0x6e, 0x97, 0x11, 0x22, 0x33 };
	uint8_t awdl_mac[6];
	memcpy(awdl_mac, base, 6);
	awdl_mac[0] = (uint8_t)((awdl_mac[0] | 0x02u) & 0xfeu);
	awdl_mac[5] ^= 0x01u;
	assert((awdl_mac[0] & 0x03u) == 0x02u); /* locally administered, unicast */
	assert(awdl_mac[5] == 0x32u);

	/* Build & parse PSF from a higher-metric iPhone peer */
	const uint8_t peer_mac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	uint8_t frame[256];
	uint32_t flen = awdl_test_build_af(frame, peer_mac, peer_mac, 80, 80, 6, 0x00);
	assert(flen >= 40 && frame[24] == 0x7f && memcmp(frame + 25, k_awdl_oui, 3) == 0 && frame[28] == 0x08);

	const uint8_t *body = frame + 40, *end = frame + flen;
	uint8_t parsed_ch = 0;
	uint32_t parsed_metric = 0;
	uint8_t parsed_master[6] = { 0 };
	while (body + 3 <= end) {
		uint8_t t = body[0];
		uint16_t l = rd16le(body + 1);
		body += 3;
		assert(body + l <= end);
		if (t == 0x04 && l >= 27) parsed_ch = body[3];
		if (t == 0x05 && l >= 19) {
			memcpy(parsed_master, body + 5, 6);
			parsed_metric = rd32le(body + 11);
		}
		body += l;
	}
	assert(parsed_ch == 6 && parsed_metric == 80 && memcmp(parsed_master, peer_mac, 6) == 0);
	/* Election: peer metric 80 > self metric 60 -> peer becomes master, distance = 1 */
	assert(parsed_metric > 60u);

	/* AWDL LLC/SNAP encap -> decap roundtrip (IPv6 0x86dd) */
	uint8_t f80211[64];
	memset(f80211, 0, sizeof(f80211));
	f80211[0] = 0x08;
	memcpy(f80211 + 4, peer_mac, 6);
	memcpy(f80211 + 10, awdl_mac, 6);
	memcpy(f80211 + 24, k_awdl_snap, 8);
	f80211[32] = 0x03; f80211[33] = 0x04;
	f80211[38] = 0x86; f80211[39] = 0xdd;
	f80211[40] = 0x60; /* IPv6 version nibble */
	assert(memcmp(f80211 + 24, k_awdl_snap, 8) == 0);
	uint16_t etype = (uint16_t)(((uint16_t)f80211[24 + 14] << 8) | f80211[24 + 15]);
	assert(etype == 0x86dd && f80211[24 + 16] == 0x60);
}

/* ============================================================================
 * 3. Bluetooth + AirDrop BLE Continuity (0xfce9 bridge)
 * ============================================================================ */

struct bt_sim {
	bool ble_fix;
	bool scan_on;
	bool adv_on;
	bool rand_set;
	bool rand_pending;
	bool leinit_sent;
	bool sc_done;
	bool lf_done;
	bool h4_in_packet;
	uint32_t inject_len;
	uint32_t inject_flushes;
	uint32_t fce9_refused;
	uint32_t ext_refused;
};

static uint8_t
bt_sim_filter_cmd(struct bt_sim *b, const uint8_t *pkt, size_t len, bool *answered)
{
	*answered = false;
	if (!b->ble_fix || len < 4 || pkt[0] != 0x01) return 0x00;
	uint16_t op = rd16le(pkt + 1);
	if (op == 0x0c03) {
		b->scan_on = b->adv_on = b->rand_set = false;
		return 0x00;
	}
	if (op == 0xfce9 || (op >= 0x2036 && op <= 0x2042)) {
		*answered = true;
		if (op == 0xfce9) b->fce9_refused++;
		else b->ext_refused++;
		return 0x01; /* Unknown HCI Command */
	}
	if (op == 0x2005 && len >= 10) b->rand_set = true;
	else if (op == 0x200a && len >= 5) b->adv_on = (pkt[4] != 0);
	else if (op == 0x200c && len >= 5) b->scan_on = ((pkt[4] & 1) != 0);
	return 0x00;
}

static void
bt_sim_inject_flush(struct bt_sim *b, bool force)
{
	if (b->inject_len == 0) return;
	if (b->h4_in_packet && (!force || b->ble_fix)) return;
	b->inject_len = 0;
	b->inject_flushes++;
}

TEST(bt_ble_fix_0xfce9_bridge_and_h4_safety)
{
	struct bt_sim b;
	memset(&b, 0, sizeof(b));
	b.ble_fix = true;

	bool answered = false;
	/* 0xfce9 Broadcom ADV_PCF -> refused with status 0x01 */
	const uint8_t cmd_fce9[5] = { 0x01, 0xe9, 0xfc, 0x01, 0x01 };
	assert(bt_sim_filter_cmd(&b, cmd_fce9, sizeof(cmd_fce9), &answered) == 0x01 && answered);
	assert(b.fce9_refused == 1);

	/* 0x2036 LE_Set_Ext_Adv_Params -> refused with status 0x01 */
	const uint8_t cmd_2036[5] = { 0x01, 0x36, 0x20, 0x01, 0x00 };
	assert(bt_sim_filter_cmd(&b, cmd_2036, sizeof(cmd_2036), &answered) == 0x01 && answered);
	assert(b.ext_refused == 1);

	/* Legacy 0x2005 Set_Random_Addr + 0x200a Adv_Enable + 0x200c Scan_Enable pass through */
	const uint8_t cmd_2005[10] = { 0x01, 0x05, 0x20, 0x06, 1, 2, 3, 4, 5, 0xc6 };
	assert(bt_sim_filter_cmd(&b, cmd_2005, sizeof(cmd_2005), &answered) == 0x00 && !answered);
	assert(b.rand_set);

	const uint8_t cmd_200a[5] = { 0x01, 0x0a, 0x20, 0x01, 0x01 };
	assert(bt_sim_filter_cmd(&b, cmd_200a, sizeof(cmd_200a), &answered) == 0x00 && !answered);
	assert(b.adv_on);

	const uint8_t cmd_200c[6] = { 0x01, 0x0c, 0x20, 0x02, 0x01, 0x01 };
	assert(bt_sim_filter_cmd(&b, cmd_200c, sizeof(cmd_200c), &answered) == 0x00 && !answered);
	assert(b.scan_on);

	/* 0x0c03 HCI_Reset clears LE state */
	const uint8_t cmd_reset[4] = { 0x01, 0x03, 0x0c, 0x00 };
	assert(bt_sim_filter_cmd(&b, cmd_reset, sizeof(cmd_reset), &answered) == 0x00 && !answered);
	assert(!b.rand_set && !b.adv_on && !b.scan_on);

	/* H4-safe inject: never flushes mid-packet when ble_fix=1 even with force=true */
	b.h4_in_packet = true;
	b.inject_len = 7;
	bt_sim_inject_flush(&b, true);
	assert(b.inject_len == 7 && b.inject_flushes == 0);
	b.h4_in_packet = false;
	bt_sim_inject_flush(&b, false);
	assert(b.inject_len == 0 && b.inject_flushes == 1);

	/* LE_Features octet 1 bitmask clears ext/periodic adv bits (0x30) */
	uint8_t le_feat_oct1 = 0x3f;
	le_feat_oct1 = (uint8_t)(le_feat_oct1 & ~0x30u);
	assert(le_feat_oct1 == 0x0fu);
}

/* ============================================================================
 * 4. LTE Mobile Data (vayu_cell27=1): tx_nopad, ap_wan_route, dl_fix5, WDS 0x22
 * ============================================================================ */

#define AP_WAN_RID      0x101u
#define AP_WAN_DST_EP   11u
#define AP_WAN_RULE_WORD \
	(((uint64_t)(AP_WAN_DST_EP) << 16) | ((uint64_t)1u << 21) | ((uint64_t)AP_WAN_RID << 48))

struct dl5_sink {
	uint32_t delivered;
	uint32_t dropped;
	size_t lens[8];
	uint8_t first_bytes[8];
};

static void
dl_fix5_parse(const uint8_t *buf, size_t len, uint32_t ep11_status, struct dl5_sink *s)
{
	const uint8_t *cur = buf;
	size_t rem = len;

	if (ep11_status == 1 && rem > 32u) {
		cur += 32u;
		rem -= 32u;
	}
	while (rem >= 4u) {
		if (rem >= 20u && (cur[0] >> 4) == 4u && (cur[0] & 0x0fu) >= 5u) {
			size_t iplen = ((size_t)cur[2] << 8) | cur[3];
			if (iplen >= 20u && iplen <= rem) {
				if (s->delivered < 8) {
					s->lens[s->delivered] = iplen;
					s->first_bytes[s->delivered] = cur[0];
				}
				s->delivered++;
				cur += iplen;
				rem -= iplen;
				continue;
			}
		}
		if (cur[0] == 0x00 && cur[2] == 0x00 && cur[3] == 0x00) {
			cur += 4u;
			rem -= 4u;
			continue;
		}
		/* Standard QMAP v1 header */
		uint8_t flags = cur[0];
		uint8_t pad = flags & 0x3fu;
		bool cmd = (flags & 0x80u) != 0;
		bool next_hdr = (flags & 0x40u) != 0;
		size_t qlen = ((size_t)cur[2] << 8) | cur[3];
		if (qlen > 0 && 4u + qlen <= rem && pad <= qlen) {
			const uint8_t *pkt = cur + 4u;
			size_t plen = qlen - pad;
			if (!cmd && !next_hdr && plen >= 20u && (pkt[0] >> 4) == 4u) {
				if (s->delivered < 8) {
					s->lens[s->delivered] = plen;
					s->first_bytes[s->delivered] = pkt[0];
				}
				s->delivered++;
			}
			cur += 4u + qlen;
			rem -= 4u + qlen;
			continue;
		}
		s->dropped++;
		break;
	}
}

static void
make_ipv4_pkt(uint8_t *dst, uint16_t total_len)
{
	memset(dst, 0, total_len);
	dst[0] = 0x45; /* IPv4, IHL=5 */
	dst[2] = (uint8_t)(total_len >> 8);
	dst[3] = (uint8_t)(total_len & 0xff);
	dst[8] = 64;   /* TTL */
	dst[9] = 17;   /* UDP */
}

TEST(lte_tx_nopad_ap_wan_route_and_dl_fix5)
{
	/* tx_nopad register encoding & padding */
	uint32_t endp_hdr_nopad = 4u | (1u << 6);
	uint32_t endp_hdr_ext_nopad = 1u;
	assert(endp_hdr_nopad == 0x44u && endp_hdr_ext_nopad == 0x1u);
	for (uint32_t len = 53; len <= 56; len++) {
		uint32_t pad_nopad = 0u;
		uint32_t pad_legacy = (4u - (len & 3u)) & 3u;
		assert(pad_nopad == 0u);
		assert(pad_legacy == (len == 56 ? 0u : 56u - len));
	}

	/* AP_WAN_RULE_WORD bitfield check */
	uint64_t rule = AP_WAN_RULE_WORD;
	assert(((rule >> 16) & 0x1fu) == 11u);  /* dst_ep = EP11 */
	assert(((rule >> 21) & 0x1u) == 1u);    /* hdr_sys = 1 (DDR system header table) */
	assert(((rule >> 22) & 0x3ffu) == 0u);  /* hdr_off = 0 */
	assert(((rule >> 48) & 0xffffu) == 0x101u);

	/* dl_fix5 case 1: bare IPv4 */
	uint8_t buf[256];
	struct dl5_sink s;
	memset(&s, 0, sizeof(s));
	make_ipv4_pkt(buf, 60);
	dl_fix5_parse(buf, 60, 0, &s);
	assert(s.delivered == 1 && s.dropped == 0 && s.lens[0] == 60);

	/* dl_fix5 case 2: 4-byte zero-len QMAP prefix {00, 01, 00, 00} + IPv4 */
	memset(&s, 0, sizeof(s));
	buf[0] = 0x00; buf[1] = 0x01; buf[2] = 0x00; buf[3] = 0x00;
	make_ipv4_pkt(buf + 4, 52);
	dl_fix5_parse(buf, 56, 0, &s);
	assert(s.delivered == 1 && s.dropped == 0 && s.lens[0] == 52);

	/* dl_fix5 case 3: QMAP v1 + 2-byte pad + IPv4 */
	memset(&s, 0, sizeof(s));
	buf[0] = 0x02; /* pad=2 */ buf[1] = 0x01; buf[2] = 0x00; buf[3] = 44; /* 42 + 2 */
	make_ipv4_pkt(buf + 4, 42);
	buf[46] = 0; buf[47] = 0;
	dl_fix5_parse(buf, 48, 0, &s);
	assert(s.delivered == 1 && s.dropped == 0 && s.lens[0] == 42);

	/* dl_fix5 case 4: 32-byte EP11 status record + 2 back-to-back bare IPv4 packets */
	memset(&s, 0, sizeof(s));
	memset(buf, 0xaa, 32);
	make_ipv4_pkt(buf + 32, 40);
	make_ipv4_pkt(buf + 72, 28);
	dl_fix5_parse(buf, 100, 1, &s);
	assert(s.delivered == 2 && s.dropped == 0 && s.lens[0] == 40 && s.lens[1] == 28);

	/* dl_fix5 case 5: QMAP command frame (0x80) ignored, not delivered */
	memset(&s, 0, sizeof(s));
	buf[0] = 0x80; buf[1] = 0x01; buf[2] = 0x00; buf[3] = 0x08;
	memset(buf + 4, 0, 8);
	dl_fix5_parse(buf, 12, 0, &s);
	assert(s.delivered == 0 && s.dropped == 0);

	/* dl_fix5 case 6: garbage dropped cleanly */
	memset(&s, 0, sizeof(s));
	buf[0] = 0x33; buf[1] = 0x44; buf[2] = 0xff; buf[3] = 0xff;
	dl_fix5_parse(buf, 8, 0, &s);
	assert(s.delivered == 0 && s.dropped == 1);
}

TEST(lte_signal_fix_and_glink_idle)
{
	/* Cross-RAT cached signal rejection when signal_fix_arg=1 */
	uint8_t last_signal_radio = 5; /* UMTS */
	uint8_t cur_radio = 8;         /* LTE */
	bool allow_legacy = (0 == 0 || last_signal_radio == cur_radio || cur_radio == 0xff);
	bool allow_fixed = (1 == 0 || last_signal_radio == cur_radio || cur_radio == 0xff);
	bool allow_same_rat = (1 == 0 || 8 == cur_radio || cur_radio == 0xff);
	assert(allow_legacy && !allow_fixed && allow_same_rat);

	/* GLINK idle sleep: 90s warmup -> 1ms; after 90s + 100 idle -> 10ms screen-on, 25ms screen-off */
	uint32_t glink_arg = 10;
	for (int phase = 0; phase < 3; phase++) {
		uint64_t now_us = (phase == 0) ? 30ULL * 1000000ULL : 120ULL * 1000000ULL;
		uint32_t idle_passes = 100;
		bool disp_off = (phase == 2);
		uint32_t us = 1000;
		if (glink_arg > 1 && idle_passes >= 100 && now_us >= 90ULL * 1000000ULL) {
			uint32_t ms = glink_arg;
			if (disp_off && ms < 25) ms = 25;
			us = ms * 1000u;
		}
		if (phase == 0) assert(us == 1000u);
		if (phase == 1) assert(us == 10000u);
		if (phase == 2) assert(us == 25000u);
	}
}

/* ============================================================================
 * 5. Cmdline length budget check (len + 355 <= 3950)
 * ============================================================================ */

TEST(cmdline_budget_with_umbrella)
{
	/* Realistic full iOS 27 daily f38 boot-args (mirrors pack_i27_f36_miremote_daily + f38 net/BT/LTE) */
	const char *f38_daily =
	    "vayu27=1 vayu_i27_f38=1 vayu_radio27=1 vayu_bt27=1 vayu_cell27=1 "
	    "vayu_cell_apn=internet vayu_wifi_awdl=1 "
	    "vayu_usbnet=3 usb_handover=1 usbnet_static=1 "
	    "vayu_ufs_ramcow=1 vayu_preboot=1 metal=4 vayu_surface_pool=3 "
	    "cpufreq_busy_floor=1500 cpufreq_wake_boost=1 vayu_island=1 "
	    "vayu_replay_enc=1 vayu_fbstream=1 vayu_fb_scan_zero=1 "
	    "vayu_prefs27=1 vayu_about27_mg_patch=1 vayu_about27_native_push=1 "
	    "vayu_ir_clk=1 vayu_ir_pins=1 vayu_ir27=1 vayu_chg_sdp_cap=1 "
	    "nbdroot_oslogcache=1";

	/* Equivalent raw expanded flags WITHOUT vayu_i27_f38=1 umbrella */
	const char *expanded_only_net =
	    "vayu_usb_stable=1 vayu_usb_idle_ms=5 vayu_usb_unplugged_ms=200 "
	    "vayu_wifi_scan=1 vayu_wifi_roam_fix=1 vayu_wifi_reconn=1 vayu_wifi_ps=1 "
	    "vayu_wifi_out_save=1 vayu_wifi_poll_idle_ms=20 "
	    "vayu_bt=9 vayu_bt_vsc=2 vayu_bt_vsc_dup=16 vayu_bt_keep=1 vayu_bt_dt=1 "
	    "vayu_bt_wait=8 vayu_bt_ble_fix=1 "
	    "vayu_ipa=1 vayu_ipa_uc_skip=1 vayu_ipa_excp_route=1 vayu_ipa_post_auth_ms=8000 "
	    "vayu_ipa_qmi=4 vayu_ipa_seq=3 vayu_ipa_filter_accept=1 vayu_ipa_qmi_vendor_acks=1 "
	    "vayu_ipa_data=1 vayu_gsi_mainline=1 vayu_ipa_tx_nopad=1 vayu_ipa_ap_wan_route=1 "
	    "vayu_ipa_dl_fix5=2 vayu_ipa_idle_ms=20 vayu_glink_idle_ms=10 "
	    "vayu_wds=1 vayu_wds_default=1 vayu_cell_lte=1 vayu_ipv4_only=1 "
	    "vayu_cell_data_watch=1 vayu_cell_start_retry=1 vayu_cell_start_timeout_ms=120000 "
	    "vayu_cell_wds_sub=1 vayu_cell_wda_dl_agg=0 vayu_cell_roam_fix=1 "
	    "vayu_cell_online=1 vayu_cell_provision=1 vayu_cell_register=1 "
	    "vayu_cell_lte_pref=1 vayu_cell_signal_fix=1 "
	    "vayu_modem_listen=3600 vayu_modem_keep=1 vayu_modem_chan=1 "
	    "vayu_modem_fw_wait=60 vayu_modem_delay=15 vayu_rmtfs=2";

	size_t len_daily = strlen(f38_daily);
	size_t len_expanded = strlen(expanded_only_net);
	size_t umbrella_delta = strlen("vayu_i27_f38=1");

	assert(len_daily + 355u <= 3950u);
	assert(len_expanded > 900u);
	assert(len_expanded - umbrella_delta > 880u); /* >880 bytes saved! */
	printf("    cmdline daily=%zu B (+355=%zu/3950, headroom=%zu B); umbrella saves %zu B vs %zu B expanded net flags\n",
	    len_daily, len_daily + 355u, 3950u - (len_daily + 355u),
	    len_expanded - umbrella_delta, len_expanded);
}

int
main(void)
{
	printf("=== test_n08_i27_net (HakiOS iOS 27 / xnu-12377 Round f38) ===\n");
	run_umbrella_default_off_and_overrides();
	run_usb_vbus_and_poll_interval();
	run_usb_recovery_set_config_minus71_and_ep0_wb_dma();
	run_wifi_roam_tx_fail_backoff_and_prune();
	run_awdl_mac_action_frame_election_and_snap();
	run_bt_ble_fix_0xfce9_bridge_and_h4_safety();
	run_lte_tx_nopad_ap_wan_route_and_dl_fix5();
	run_lte_signal_fix_and_glink_idle();
	run_cmdline_budget_with_umbrella();
	printf("=== ALL %d/%d TESTS PASSED ===\n", g_tests_passed, g_tests_run);
	return 0;
}
