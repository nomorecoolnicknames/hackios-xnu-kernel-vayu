/*
 * test_n04_airdrop.c -- C11 host unit tests for HakiOS iOS 16.5 AirDrop (round f38):
 *   1. BLE Continuity bridge (0xfce9 / 0xfd54 -> 0x2006 / 0x2008 / 0x2009 / 0x200a,
 *      state machine, 0x2005 pause, H4-boundary-safe RX CC filter, scan preservation).
 *   2. AWDL Action Frame builder/parser (71B Sync Params TLV, Election v1/v2, OPCLASS
 *      chanseq, Sync Tree), Master Election, 16-peer table with LRU & expiration, and
 *      IPv6 (0x86dd) AWDL LLC/SNAP encap/decap across RAW / NATIVE_WIFI / 802.3.
 *   3. LaunchDaemon XML plist sanitizer (sharingd vs rapportd nearby-idswake ownership,
 *      mDNSResponder KeepAlive / EnablePressuredExit / ThrottleInterval, bplist refusal).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -o test_n04_airdrop test_n04_airdrop.c && ./test_n04_airdrop
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "vayu_bt_adv_bridge.h"
#include "vayu_wifi_awdl_proto.h"
#include "vayu_airdrop_plist.h"

static uint32_t g_checks = 0;
static uint32_t g_fails = 0;

#define CHECK(cond, msg) do { \
	g_checks++; \
	if (!(cond)) { \
		g_fails++; \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
	} \
} while (0)

/* Helper: locate a specific H4 HCI command opcode in an emitted command stream. */
static const uint8_t *
find_hci_cmd(const uint8_t *buf, uint32_t len, uint16_t want_opcode, uint32_t *cmd_len_out, uint32_t nth)
{
	uint32_t off = 0, seen = 0;
	while (off + 4U <= len) {
		if (buf[off] != 0x01U) return NULL;
		uint16_t op = (uint16_t)((uint16_t)buf[off + 1] | ((uint16_t)buf[off + 2] << 8));
		uint32_t plen = buf[off + 3];
		if (off + 4U + plen > len) return NULL;
		if (op == want_opcode) {
			if (seen == nth) {
				if (cmd_len_out) *cmd_len_out = 4U + plen;
				return buf + off;
			}
			seen++;
		}
		off += 4U + plen;
	}
	return NULL;
}

/* ============================================================================================
 * TEST SUITE 1: BLE Continuity 0xfce9 / 0xfd54 -> 0x2006 / 0x2008 / 0x2009 / 0x200a Bridge
 * ============================================================================================ */
static void
test_ble_adv_bridge(void)
{
	struct vayu_bt_adv_bridge br;
	uint8_t out[VAYU_BT_ADV_OUT_MAX];
	uint32_t olen = 0;
	uint8_t res;

	/* 1. Default mode=0 must pass everything untouched */
	vayu_bt_adv_bridge_reset(&br, 0);
	{
		const uint8_t fce9_ena[] = { 0x01, 0xe9, 0xfc, 0x05, 0x01, 0x27, 0x10, 0x10, 0x00 };
		res = vayu_bt_adv_bridge_handle_cmd(&br, fce9_ena, sizeof(fce9_ena), out, &olen, sizeof(out));
		CHECK(res == VAYU_BT_ADV_RES_PASS && olen == 0, "mode=0 passes 0xfce9 untouched");
	}

	/* 2. Live-log 0xfce9 sequence: 01 27 10 10 00, 0xfd48 -> 0x2005, all-zero 0x32, 0x05 len 14, 0x1e, 0x35 */
	vayu_bt_adv_bridge_reset(&br, 1);
	{
		const uint8_t rand_addr[6] = { 0x47, 0x3b, 0xc3, 0x78, 0x68, 0x5a };
		bool paused = vayu_bt_adv_bridge_before_randaddr(&br, rand_addr, out, &olen, sizeof(out));
		CHECK(!paused && olen == 0 && br.rand_addr_set && br.own_addr_type == 1,
		    "0xfd48/0x2005 records random addr without spurious pause when adv off");

		const uint8_t fce9_ena1[] = { 0x01, 0xe9, 0xfc, 0x05, 0x01, 0x27, 0x10, 0x11, 0x00 };
		res = vayu_bt_adv_bridge_handle_cmd(&br, fce9_ena1, sizeof(fce9_ena1), out, &olen, sizeof(out));
		CHECK(res == VAYU_BT_ADV_RES_ACK_OK && olen == 0 && !br.hw_adv_on,
		    "0xfce9/0x01 before any payload acks OK and does not emit empty adv");

		/* Exact all-zero 54-byte 0x32 from live log must NOT transmit garbage */
		uint8_t fce9_32_zero[4 + 54];
		memset(fce9_32_zero, 0, sizeof(fce9_32_zero));
		fce9_32_zero[0] = 0x01; fce9_32_zero[1] = 0xe9; fce9_32_zero[2] = 0xfc; fce9_32_zero[3] = 54;
		fce9_32_zero[4] = 0x32; fce9_32_zero[5] = 0x02;
		res = vayu_bt_adv_bridge_handle_cmd(&br, fce9_32_zero, sizeof(fce9_32_zero), out, &olen, sizeof(out));
		CHECK(res == VAYU_BT_ADV_RES_ACK_OK && olen == 0 && !br.hw_adv_on,
		    "all-zero 0xfce9/0x32 acks OK without transmitting garbage");

		/* 0xfce9/0x05 len 14 (ADV_PCF_FEATURE_SEL) must NOT break scan or touch adv */
		const uint8_t fce9_pcf[] = {
			0x01, 0xe9, 0xfc, 0x0e,
			0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x02, 0x04, 0x00, 0x00, 0x00, 0x00
		};
		res = vayu_bt_adv_bridge_handle_cmd(&br, fce9_pcf, sizeof(fce9_pcf), out, &olen, sizeof(out));
		CHECK(res == VAYU_BT_ADV_RES_ACK_OK && olen == 0,
		    "0xfce9/0x05 len 14 (ADV_PCF_FEATURE_SEL) acks OK cleanly");

		/* 0xfce9/0x1e clear */
		const uint8_t fce9_1e[] = { 0x01, 0xe9, 0xfc, 0x01, 0x1e };
		res = vayu_bt_adv_bridge_handle_cmd(&br, fce9_1e, sizeof(fce9_1e), out, &olen, sizeof(out));
		CHECK(res == VAYU_BT_ADV_RES_ACK_OK && olen == 0, "0xfce9/0x1e acks OK cleanly");
	}

	/* 3. Real Apple AirDrop Continuity beacon inside 0xfce9/0x32 (54B) -> 0x2006 + 0x2008 + 0x200a(1) */
	{
		/* Synthetic test-only AirDrop beacon (no real hashes):
		 * Flags: 02 01 1a (3B) + Apple Mfg 0xFF 0x004C AirDrop(0x05) len=18 (23B) = 26B total */
		const uint8_t airdrop_ad[26] = {
			0x02, 0x01, 0x1a,
			0x16, 0xff, 0x4c, 0x00, 0x05, 0x12,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x01, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x11, 0x00
		};
		uint8_t fce9_32[4 + 54];
		memset(fce9_32, 0, sizeof(fce9_32));
		fce9_32[0] = 0x01; fce9_32[1] = 0xe9; fce9_32[2] = 0xfc; fce9_32[3] = 54;
		fce9_32[4] = 0x32; fce9_32[5] = 0x02;
		/* Place AD block after 16-byte header inside 52B body (offset 18 in payload) */
		fce9_32[4 + 2 + 16] = sizeof(airdrop_ad);
		memcpy(fce9_32 + 4 + 2 + 17, airdrop_ad, sizeof(airdrop_ad));

		res = vayu_bt_adv_bridge_handle_cmd(&br, fce9_32, sizeof(fce9_32), out, &olen, sizeof(out));
		CHECK((res & VAYU_BT_ADV_RES_ACK_OK) != 0, "0xfce9/0x32 AirDrop acks OK");
		CHECK((res & VAYU_BT_ADV_RES_EMITTED) != 0, "0xfce9/0x32 AirDrop emits legacy HCI cmds");
		CHECK((res & VAYU_BT_ADV_RES_CONTINUITY) != 0, "0xfce9/0x32 AirDrop flagged as Continuity");
		CHECK(br.last_continuity_type == 0x05, "Continuity type is 0x05 (AirDrop)");
		CHECK(br.hw_adv_on, "hw_adv_on is now true");

		uint32_t l2006 = 0, l2008 = 0, l200a = 0;
		const uint8_t *c2006 = find_hci_cmd(out, olen, 0x2006, &l2006, 0);
		const uint8_t *c2008 = find_hci_cmd(out, olen, 0x2008, &l2008, 0);
		const uint8_t *c200a = find_hci_cmd(out, olen, 0x200a, &l200a, 0);
		CHECK(c2006 != NULL && l2006 == 19, "emitted 19-byte 0x2006 LE Set Adv Params");
		CHECK(c2006 != NULL && c2006[9] == 0x01 && c2006[17] == 0x07,
		    "0x2006 uses Own_Address_Type=1 (random) and ch_map=0x07");
		CHECK(c2008 != NULL && l2008 == 36, "emitted spec-compliant 36-byte 0x2008 LE Set Adv Data");
		CHECK(c2008 != NULL && c2008[4] == sizeof(airdrop_ad) &&
		    memcmp(c2008 + 5, airdrop_ad, sizeof(airdrop_ad)) == 0 &&
		    c2008[5 + sizeof(airdrop_ad)] == 0x00,
		    "0x2008 carries exact 26B AirDrop AD + zero padding");
		CHECK(c200a != NULL && l200a == 5 && c200a[4] == 0x01, "emitted 0x200a(1) Enable");
		CHECK(c2006 < c2008 && c2008 < c200a, "strict Core 5.x order: 0x2006 -> 0x2008 -> 0x200a(1)");
		CHECK(br.pending_2006 == 1 && br.pending_2008 == 1 && br.pending_200a == 1,
		    "pending CC counters match emitted commands");
	}

	/* 4. RX CC filter hides bridge 0x2006/0x2008/0x200a CCs (even byte-by-byte!) and preserves scan + reports */
	{
		const uint8_t rx_stream[] = {
			/* Bridge CC 0x2006 status 0 (7B) -> HIDDEN */
			0x04, 0x0e, 0x04, 0x01, 0x06, 0x20, 0x00,
			/* Real LE Scan Enable CC 0x200c status 0 (7B) -> KEPT */
			0x04, 0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00,
			/* Bridge CC 0x2008 status 0 (7B) -> HIDDEN */
			0x04, 0x0e, 0x04, 0x01, 0x08, 0x20, 0x00,
			/* Real LE Advertising Report 0x3e/0x02 (16B) -> KEPT */
			0x04, 0x3e, 0x0d, 0x02, 0x01, 0x03, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x01, 0x00, 0xc0,
			/* Bridge CC 0x200a status 0 (7B) -> HIDDEN */
			0x04, 0x0e, 0x04, 0x01, 0x0a, 0x20, 0x00,
			/* Host-originated CC 0x200a after pending==0 (7B) -> KEPT */
			0x04, 0x0e, 0x04, 0x01, 0x0a, 0x20, 0x00
		};
		uint8_t filtered[128];
		size_t total_kept = 0;
		uint8_t all_evts = 0;

		/* Feed 1 byte at a time to stress packet-split boundary handling */
		for (size_t i = 0; i < sizeof(rx_stream); i++) {
			uint8_t ev = 0;
			size_t k = vayu_bt_adv_bridge_rx_filter(&br, rx_stream + i, 1,
			    filtered + total_kept, sizeof(filtered) - total_kept, &ev);
			total_kept += k;
			all_evts |= ev;
		}
		CHECK(total_kept == 7 + 16 + 7, "RX filter hid 3 bridge CCs and kept scan CC + adv report + host CC");
		CHECK((all_evts & (VAYU_BT_ADV_RX_EVT_2006 | VAYU_BT_ADV_RX_EVT_2008 | VAYU_BT_ADV_RX_EVT_200A)) ==
		    (VAYU_BT_ADV_RX_EVT_2006 | VAYU_BT_ADV_RX_EVT_2008 | VAYU_BT_ADV_RX_EVT_200A),
		    "all 3 bridge CC events reported");
		CHECK(!vayu_bt_adv_bridge_has_pending(&br), "zero pending bridge CCs remaining");
		CHECK(br.rx_cc_hidden == 3 && br.rx_cc_ok == 3 && br.rx_cc_err == 0, "RX CC stats exact");
		CHECK(filtered[4] == 0x0c && filtered[5] == 0x20, "0x200c scan CC preserved intact");
		CHECK(filtered[7] == 0x04 && filtered[8] == 0x3e, "0x3e LE Adv Report preserved intact");
		CHECK(filtered[23 + 4] == 0x0a && filtered[23 + 5] == 0x20, "host 0x200a CC preserved when pending==0");
	}

	/* 5. In-place Nearby Info update (non-connectable, changes adv_type -> disables first, then 0x2006/0x2008/0x200a) */
	{
		const uint8_t nearby_ad[10] = {
			0x09, 0xff, 0x4c, 0x00, 0x10, 0x05, 0x01, 0x18, 0x00, 0x00
		};
		uint8_t fce9_02[4 + 2 + sizeof(nearby_ad)];
		fce9_02[0] = 0x01; fce9_02[1] = 0xe9; fce9_02[2] = 0xfc; fce9_02[3] = 2 + sizeof(nearby_ad);
		fce9_02[4] = 0x02; fce9_02[5] = sizeof(nearby_ad);
		memcpy(fce9_02 + 6, nearby_ad, sizeof(nearby_ad));

		res = vayu_bt_adv_bridge_handle_cmd(&br, fce9_02, sizeof(fce9_02), out, &olen, sizeof(out));
		CHECK((res & VAYU_BT_ADV_RES_EMITTED) != 0 && br.last_continuity_type == 0x10,
		    "0xfce9/0x02 Nearby Info emitted");
		uint32_t l0 = 0, l1 = 0, l2 = 0, l3 = 0;
		const uint8_t *dis = find_hci_cmd(out, olen, 0x200a, &l0, 0);
		const uint8_t *prm = find_hci_cmd(out, olen, 0x2006, &l1, 0);
		const uint8_t *dat = find_hci_cmd(out, olen, 0x2008, &l2, 0);
		const uint8_t *ena = find_hci_cmd(out, olen, 0x200a, &l3, 1);
		CHECK(dis != NULL && dis[4] == 0x00, "adv_type change disables adv with 0x200a(0) first");
		CHECK(prm != NULL && prm[8] == VAYU_BT_ADV_TYPE_NONCONN_IND, "0x2006 switches to ADV_NONCONN_IND");
		CHECK(dat != NULL && dat[4] == sizeof(nearby_ad), "0x2008 updated to Nearby Info");
		CHECK(ena != NULL && ena[4] == 0x01, "0x200a(1) re-enables adv");
		CHECK(dis < prm && prm < dat && dat < ena, "exact order: 0x200a(0)->0x2006->0x2008->0x200a(1)");
	}

	/* 6. 0x2005 random address rotation while advertising must pause adv first */
	{
		const uint8_t new_addr[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
		olen = 0;
		bool paused = vayu_bt_adv_bridge_before_randaddr(&br, new_addr, out, &olen, sizeof(out));
		CHECK(paused && olen == 5 && out[1] == 0x0a && out[2] == 0x20 && out[4] == 0x00 && !br.hw_adv_on,
		    "0x2005 while advertising prepends 0x200a(0)");
	}

	/* 7. 0xfce9/0x35 disables active slot cleanly; 0x0c03 HCI_Reset clears state */
	{
		br.hw_adv_on = true;
		br.active_slot = 0x02;
		const uint8_t fce9_35[] = { 0x01, 0xe9, 0xfc, 0x02, 0x35, 0x02 };
		res = vayu_bt_adv_bridge_handle_cmd(&br, fce9_35, sizeof(fce9_35), out, &olen, sizeof(out));
		CHECK((res & VAYU_BT_ADV_RES_EMITTED) != 0 && olen == 5 && out[4] == 0x00 && !br.hw_adv_on,
		    "0xfce9/0x35 disables active slot via 0x200a(0)");

		const uint8_t hci_reset[] = { 0x01, 0x03, 0x0c, 0x00 };
		vayu_bt_adv_bridge_note_host_cmd(&br, hci_reset, sizeof(hci_reset));
		CHECK(br.mode == 1 && !br.hw_adv_on && !br.rand_addr_set && !vayu_bt_adv_bridge_has_pending(&br),
		    "0x0c03 HCI_Reset clears bridge state while keeping mode=1");
	}
}

/* ============================================================================================
 * TEST SUITE 2: AWDL Action Frames, Peer Table, Master Election & IPv6 LLC/SNAP Data Plane
 * ============================================================================================ */
static void
test_awdl_proto(void)
{
	struct awdl_proto_state local, peer_iphone;
	const uint8_t mac_local[6]  = { 0x02, 0x11, 0x22, 0x33, 0x45, 0x4e };
	const uint8_t mac_iphone[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	uint8_t af[384];
	uint32_t af_len;
	struct awdl_proto_parsed_af parsed;

	/* 1. Build PSF & MIF on social ch 6, 44, 149 and round-trip parse */
	awdl_proto_state_init(&local, mac_local, 6);
	local.election_id = 0x1234;
	af_len = awdl_proto_build_af(&local, af, sizeof(af), AWDL_PROTO_SUBTYPE_PSF, 123456U);
	CHECK(af_len > 200 && af_len <= 320, "PSF Action Frame built within MTU/WMI bounds");
	CHECK(af[0] == 0xd0 && af[24] == 0x7f && memcmp(af + 25, awdl_proto_oui, 3) == 0,
	    "PSF carries 802.11 Action + Vendor 00:17:f2");
	CHECK(af[28] == 0x08 && af[29] == 0x10 && af[30] == AWDL_PROTO_SUBTYPE_PSF,
	    "PSF fixed header type=0x08 ver=0x10 subtype=PSF");
	CHECK(memcmp(af + 16, awdl_proto_bssid, 6) == 0, "PSF BSSID is 00:25:00:ff:94:73");

	/* Verify 71-byte Sync Params TLV (0x04) layout */
	CHECK(af[40] == AWDL_PROTO_TLV_SYNC_PARAMS && awdl_proto_rd16(af + 41) == 71U,
	    "Sync Params TLV (0x04) is spec-compliant 71 bytes (fixes old 64B bug)");
	CHECK(af[43 + 33] == 15U && af[43 + 34] == AWDL_PROTO_CHAN_ENC_OPCLASS,
	    "Sync Params embeds 6B chanseq header at offset 33 (OPCLASS encoding)");
	CHECK(af[43 + 39] == 6U && af[43 + 40] == 81U,
	    "Sync Params slot 0 encodes ch 6 / opclass 81");

	CHECK(awdl_proto_parse_af(af, af_len, 6, &parsed), "PSF round-trip parses cleanly");
	CHECK(parsed.has_sync && parsed.has_elec_v1 && parsed.has_elec_v2 &&
	      parsed.has_chanseq && parsed.has_datapath && parsed.has_version,
	    "PSF contains all 6 core AWDL TLVs (including Election v2 0x17)");
	CHECK(parsed.channel == 6 && parsed.election_id == 0x1234 && parsed.phy_tx_time == 123456U,
	    "PSF fields match");

	/* Verify MIF on social ch 149 (opclass 124) */
	awdl_proto_state_init(&peer_iphone, mac_iphone, 149);
	peer_iphone.self_metric = 440;
	peer_iphone.master_metric = 440;
	peer_iphone.master_counter = 9;
	af_len = awdl_proto_build_af(&peer_iphone, af, sizeof(af), AWDL_PROTO_SUBTYPE_MIF, 777777U);
	CHECK(awdl_proto_parse_af(af, af_len, 149, &parsed), "MIF ch 149 parses cleanly");
	CHECK(parsed.subtype == AWDL_PROTO_SUBTYPE_MIF && parsed.channel == 149 &&
	      parsed.master_metric == 440 && parsed.master_counter == 9,
	    "MIF ch 149 Election v2 metrics extracted");

	/* 2. Reject malformed / wrong-OUI frames */
	CHECK(!awdl_proto_parse_af(af, 39, 6, &parsed), "reject truncated <40B frame");
	af[26] = 0x99;
	CHECK(!awdl_proto_parse_af(af, af_len, 6, &parsed), "reject wrong OUI");
	af[26] = 0x17;

	/* 3. Peer table + Master Election (higher metric wins, tie-break by MAC, expiration) */
	uint32_t active = 0;
	CHECK(awdl_proto_parse_af(af, af_len, 149, &parsed), "re-parse valid iPhone MIF");
	bool is_new = awdl_proto_peer_update(&local, &parsed, -42, 1000, &active);
	CHECK(is_new && active == 1, "iPhone peer added (active=1)");
	CHECK(!local.is_master && memcmp(local.master_addr, mac_iphone, 6) == 0 &&
	      local.master_metric == 440 && local.distance == 1,
	    "iPhone (metric 440) wins election over local (metric 60)");

	/* Self frame must be ignored */
	struct awdl_proto_parsed_af self_af = parsed;
	memcpy(self_af.sa, mac_local, 6);
	CHECK(!awdl_proto_peer_update(&local, &self_af, -20, 1100, &active) && active == 1,
	    "self-MAC frame ignored");

	/* Equal metric tie-break: higher MAC wins */
	struct awdl_proto_parsed_af tie_af = parsed;
	const uint8_t mac_higher[6] = { 0xfe, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	memcpy(tie_af.sa, mac_higher, 6);
	memcpy(tie_af.master_addr, mac_higher, 6);
	tie_af.master_metric = 440;
	CHECK(awdl_proto_peer_update(&local, &tie_af, -50, 1200, &active) && active == 2,
	    "second peer added");
	CHECK(memcmp(local.master_addr, mac_higher, 6) == 0,
	    "equal metric tie-break selects higher MAC");

	/* Fill all 16 slots + verify LRU eviction */
	for (unsigned k = 0; k < 20; k++) {
		struct awdl_proto_parsed_af p = parsed;
		p.sa[5] = (uint8_t)(0x10 + k);
		memcpy(p.master_addr, p.sa, 6);
		p.master_metric = 50;
		(void)awdl_proto_peer_update(&local, &p, -60, 2000 + k * 10, &active);
	}
	CHECK(active == AWDL_PROTO_MAX_PEERS, "peer table stays bounded at 16 with LRU eviction");

	/* Expire all peers after >6000ms -> local reverts to master */
	active = awdl_proto_run_election(&local, 20000);
	CHECK(active == 0 && local.is_master && memcmp(local.master_addr, mac_local, 6) == 0 &&
	      local.distance == 0,
	    "expired peers purged and local resumes master role");

	/* 4. IPv6 (0x86dd) AWDL LLC/SNAP Encap & Decap across RAW (0), NATIVE_WIFI (1), 802.3 (3) */
	{
		uint8_t eth_in[14 + 48], f80211[1600], eth_out[1600];
		const uint8_t mcast_mdns[6] = { 0x33, 0x33, 0x00, 0x00, 0x00, 0xfb };
		memcpy(eth_in, mcast_mdns, 6);
		memcpy(eth_in + 6, mac_local, 6);
		eth_in[12] = 0x86; eth_in[13] = 0xdd;   /* IPv6 */
		memset(eth_in + 14, 0, 48);
		eth_in[14] = 0x60;                      /* IPv6 version 6 */
		eth_in[14 + 6] = 17;                    /* UDP (mDNS) */

		uint32_t flen = awdl_proto_encap_eth(&local, eth_in, sizeof(eth_in), f80211, sizeof(f80211));
		CHECK(flen == 40 + 48, "AWDL 802.11 IPv6 frame length = 24+8+8+48");
		CHECK(memcmp(f80211 + 16, awdl_proto_bssid, 6) == 0, "Data frame BSSID = AWDL BSSID");
		CHECK(memcmp(f80211 + 24, awdl_proto_snap, 8) == 0, "Data frame LLC/SNAP = Apple AWDL");
		CHECK(f80211[32] == 0x03 && f80211[33] == 0x04 && f80211[38] == 0x86 && f80211[39] == 0xdd,
		    "AWDL Data header carries magic 03 04 + ethertype 0x86dd");

		uint16_t etype = 0, dseq = 0;
		/* DECAP_RAW (0) */
		uint32_t elen = awdl_proto_decap_80211(f80211, flen, AWDL_PROTO_DECAP_RAW, 24,
		    eth_out, sizeof(eth_out), &etype, &dseq);
		CHECK(elen == sizeof(eth_in) && etype == 0x86dd && memcmp(eth_out, eth_in, sizeof(eth_in)) == 0,
		    "DECAP_RAW (0) round-trip exact");

		/* DECAP_NATIVE_WIFI (1) -- THE WCN3990 BUG FIX! */
		memset(eth_out, 0, sizeof(eth_out));
		elen = awdl_proto_decap_80211(f80211, flen, AWDL_PROTO_DECAP_NATIVE_WIFI, 24,
		    eth_out, sizeof(eth_out), &etype, &dseq);
		CHECK(elen == sizeof(eth_in) && etype == 0x86dd && memcmp(eth_out, eth_in, sizeof(eth_in)) == 0,
		    "DECAP_NATIVE_WIFI (1) round-trip exact (WCN3990 default decap mode)");

		/* DECAP_8023 (3) */
		uint8_t f8023[14 + 16 + 48];
		memcpy(f8023, mcast_mdns, 6);
		memcpy(f8023 + 6, mac_local, 6);
		f8023[12] = 0x00; f8023[13] = 64;
		memcpy(f8023 + 14, f80211 + 24, 16 + 48);
		elen = awdl_proto_decap_80211(f8023, sizeof(f8023), AWDL_PROTO_DECAP_8023, 14,
		    eth_out, sizeof(eth_out), &etype, &dseq);
		CHECK(elen == sizeof(eth_in) && etype == 0x86dd, "DECAP_8023 (3) decap exact");

		/* Non-AWDL standard Wi-Fi IPv4 LLC/SNAP must return 0 (never steal en0 frames!) */
		f80211[27] = 0x00; f80211[28] = 0x00; f80211[29] = 0x00;
		elen = awdl_proto_decap_80211(f80211, flen, AWDL_PROTO_DECAP_NATIVE_WIFI, 24,
		    eth_out, sizeof(eth_out), &etype, &dseq);
		CHECK(elen == 0, "standard en0 LLC/SNAP returns 0 (never stolen by AWDL)");
	}
}

/* ============================================================================================
 * TEST SUITE 3: LaunchDaemons XML Plist Sanitizer (sharingd vs rapportd + mDNSResponder)
 * ============================================================================================ */
static void
test_plist_sanitizer(void)
{
	char buf1[4096], buf2[4096];
	bool changed = false;

	/* 1. rapportd plist: strip conflicting com.apple.private.alloy.nearby-idswake */
	const char *rapportd_xml =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<plist version=\"1.0\">\n"
		"<dict>\n"
		"\t<key>Label</key>\n"
		"\t<string>com.apple.rapportd</string>\n"
		"\t<key>MachServices</key>\n"
		"\t<dict>\n"
		"\t\t<key>com.apple.CompanionLink</key>\n"
		"\t\t<true/>\n"
		"\t\t<key>com.apple.private.alloy.nearby-idswake</key>\n"
		"\t\t<dict>\n"
		"\t\t\t<key>HideUntilCheckIn</key>\n"
		"\t\t\t<true/>\n"
		"\t\t</dict>\n"
		"\t\t<key>com.apple.rapport.people</key>\n"
		"\t\t<true/>\n"
		"\t</dict>\n"
		"</dict>\n"
		"</plist>\n";

	size_t n1 = vayu_plist_remove_dict_key(rapportd_xml, strlen(rapportd_xml),
	    "com.apple.private.alloy.nearby-idswake", buf1, sizeof(buf1), &changed);
	CHECK(n1 > 0 && changed, "removed nested dict nearby-idswake from rapportd.plist");
	CHECK(strstr(buf1, "nearby-idswake") == NULL, "nearby-idswake gone from rapportd.plist");
	CHECK(strstr(buf1, "com.apple.CompanionLink") != NULL &&
	      strstr(buf1, "com.apple.rapport.people") != NULL,
	    "rapportd sibling MachServices preserved");

	/* Idempotency check */
	size_t n2 = vayu_plist_remove_dict_key(buf1, n1,
	    "com.apple.private.alloy.nearby-idswake", buf2, sizeof(buf2), &changed);
	CHECK(n2 == n1 && !changed, "rapportd strip is idempotent");

	/* 2. sharingd plist: ensure com.apple.private.alloy.nearby-idswake is present in MachServices */
	const char *sharingd_xml =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<plist version=\"1.0\">\n"
		"<dict>\n"
		"\t<key>Label</key>\n"
		"\t<string>com.apple.sharingd</string>\n"
		"\t<key>MachServices</key>\n"
		"\t<dict>\n"
		"\t\t<key>com.apple.sharingd.nsxpc</key>\n"
		"\t\t<true/>\n"
		"\t</dict>\n"
		"</dict>\n"
		"</plist>\n";

	n1 = vayu_plist_ensure_mach_service(sharingd_xml, strlen(sharingd_xml),
	    "com.apple.private.alloy.nearby-idswake", buf1, sizeof(buf1), &changed);
	CHECK(n1 > 0 && changed && strstr(buf1, "com.apple.private.alloy.nearby-idswake") != NULL,
	    "added nearby-idswake to sharingd.plist MachServices");
	n2 = vayu_plist_ensure_mach_service(buf1, n1,
	    "com.apple.private.alloy.nearby-idswake", buf2, sizeof(buf2), &changed);
	CHECK(n2 == n1 && !changed, "sharingd ensure_mach_service is idempotent");

	/* 3. mDNSResponder.reloaded plist: KeepAlive=true, EnablePressuredExit=false, no EnableTransactions, Throttle=2 */
	const char *mdns_xml =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<plist version=\"1.0\">\n"
		"<dict>\n"
		"\t<key>Label</key>\n"
		"\t<string>com.apple.mDNSResponder.reloaded</string>\n"
		"\t<key>EnablePressuredExit</key>\n"
		"\t<true/>\n"
		"\t<key>EnableTransactions</key>\n"
		"\t<true/>\n"
		"</dict>\n"
		"</plist>\n";

	n1 = vayu_plist_set_root_key(mdns_xml, strlen(mdns_xml), "KeepAlive", "<true/>", buf1, sizeof(buf1), &changed);
	CHECK(n1 > 0 && changed, "added KeepAlive=<true/> to mDNSResponder");
	n2 = vayu_plist_set_root_key(buf1, n1, "EnablePressuredExit", "<false/>", buf2, sizeof(buf2), &changed);
	CHECK(n2 > 0 && changed, "flipped EnablePressuredExit to <false/>");
	n1 = vayu_plist_remove_dict_key(buf2, n2, "EnableTransactions", buf1, sizeof(buf1), &changed);
	CHECK(n1 > 0 && changed && strstr(buf1, "EnableTransactions") == NULL, "removed EnableTransactions");
	n2 = vayu_plist_set_root_key(buf1, n1, "ThrottleInterval", "<integer>2</integer>", buf2, sizeof(buf2), &changed);
	CHECK(n2 > 0 && changed && strstr(buf2, "<integer>2</integer>") != NULL, "set ThrottleInterval=2");

	/* 4. Binary plist must be refused cleanly without corruption */
	const char bplist[] = "bplist00\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b";
	n1 = vayu_plist_remove_dict_key(bplist, sizeof(bplist), "Label", buf1, sizeof(buf1), &changed);
	CHECK(n1 == 0 && !changed, "binary bplist00 safely refused");
}

int
main(void)
{
	test_ble_adv_bridge();
	test_awdl_proto();
	test_plist_sanitizer();

	printf("test_n04_airdrop: %u checks, %u failures\n", g_checks, g_fails);
	return g_fails == 0 ? 0 : 1;
}
