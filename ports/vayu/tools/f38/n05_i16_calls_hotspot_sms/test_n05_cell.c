/*
 * test_n05_cell.c — Host C11 unit tests for f38 n05 (Calls, Personal Hotspot, LTE Data, SMS/BlastDoor).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 \
 *      -I/home/vlad/brawl2/f38-work/ctx/i16_k \
 *      -o test_n05_cell test_n05_cell.c && ./test_n05_cell
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vayu_bb_qmux.h"
#include "vayu_sandbox_blastdoor.h"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(expr) do { \
	g_checks++; \
	if (!(expr)) { \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #expr); \
		g_fails++; \
	} \
} while (0)

/* ============================================================================
 * 0. Boot-arg umbrella precedence (vayu_f38=1 + per-flag explicit =0 override)
 * ========================================================================== */
static int
bootarg_resolve(const char *cmdline, const char *flag, const char *umbrella)
{
	char needle0[64], needle1[64], umb1[64];

	snprintf(needle0, sizeof(needle0), "%s=0", flag);
	snprintf(needle1, sizeof(needle1), "%s=1", flag);
	snprintf(umb1, sizeof(umb1), "%s=1", umbrella);

	if (cmdline == NULL) {
		return 0;
	}
	if (strstr(cmdline, needle0) != NULL) {
		return 0;
	}
	if (strstr(cmdline, needle1) != NULL) {
		return 1;
	}
	if (strstr(cmdline, umb1) != NULL) {
		return 1;
	}
	return 0;
}

static void
test_bootargs(void)
{
	CHECK(bootarg_resolve("", "vayu_calls_fix", "vayu_f38") == 0);
	CHECK(bootarg_resolve("vayu_f37=1", "vayu_calls_fix", "vayu_f38") == 0);
	CHECK(bootarg_resolve("vayu_f38=1", "vayu_calls_fix", "vayu_f38") == 1);
	CHECK(bootarg_resolve("vayu_f38=1 vayu_calls_fix=0", "vayu_calls_fix", "vayu_f38") == 0);
	CHECK(bootarg_resolve("vayu_hotspot_fix=1", "vayu_hotspot_fix", "vayu_f38") == 1);
	CHECK(bootarg_resolve("vayu_f38=1 vayu_hotspot_fix=0", "vayu_hotspot_fix", "vayu_f38") == 0);
	CHECK(bootarg_resolve("vayu_f38=1 vayu_lte_fix=0", "vayu_lte_fix", "vayu_f38") == 0);
	CHECK(bootarg_resolve("vayu_f38=1 vayu_sms_fix=0", "vayu_sms_fix", "vayu_f38") == 0);
}

/* ============================================================================
 * 1. Calls: apphangd XPC selector filter, TUCallStatus mapping, q6voice stop
 * ========================================================================== */
static bool
tu_selector_looks_like_xpc_interface(const char *sel_name)
{
	if (sel_name == NULL || strchr(sel_name, ':') != NULL) {
		return false;
	}
	if (strstr(sel_name, "XPCInterface") != NULL) {
		return true;
	}
	if (strstr(sel_name, "Interface") != NULL &&
	    (strstr(sel_name, "callServices") != NULL || strstr(sel_name, "CallServices") != NULL ||
	     strstr(sel_name, "Daemon") != NULL || strstr(sel_name, "Server") != NULL ||
	     strstr(sel_name, "Client") != NULL || strstr(sel_name, "Conduit") != NULL ||
	     strstr(sel_name, "CallCenter") != NULL)) {
		return true;
	}
	return false;
}

enum {
	MOCK_VAYU_VOICE_ORIGINATION   = 1,
	MOCK_VAYU_VOICE_INCOMING      = 2,
	MOCK_VAYU_VOICE_CONVERSATION  = 3,
	MOCK_VAYU_VOICE_CC_IN_PROG    = 4,
	MOCK_VAYU_VOICE_ALERTING      = 5,
	MOCK_VAYU_VOICE_HOLD          = 6,
	MOCK_VAYU_VOICE_WAITING       = 7,
	MOCK_VAYU_VOICE_DISCONNECTING = 8,
	MOCK_VAYU_VOICE_END           = 9,
	MOCK_VAYU_VOICE_SETUP         = 10,
};

struct tu_status_map {
	int active, held, dialing, sending, ringing, incoming, disconnecting, disconnected;
};

static int
map_voice_state_to_tu(uint8_t state, const struct tu_status_map *m)
{
	switch (state) {
	case MOCK_VAYU_VOICE_ORIGINATION:
	case MOCK_VAYU_VOICE_SETUP:
		return m->dialing;
	case MOCK_VAYU_VOICE_CC_IN_PROG:
	case MOCK_VAYU_VOICE_ALERTING:
		return m->sending;
	case MOCK_VAYU_VOICE_INCOMING:
	case MOCK_VAYU_VOICE_WAITING:
		return m->incoming;
	case MOCK_VAYU_VOICE_CONVERSATION:
		return m->active;
	case MOCK_VAYU_VOICE_HOLD:
		return m->held;
	case MOCK_VAYU_VOICE_DISCONNECTING:
		return m->disconnecting;
	case MOCK_VAYU_VOICE_END:
		return m->disconnected;
	default:
		return m->dialing;
	}
}

/* Simulates vayu_audio.c call_audio_thread hangup latency during START VOICE retries. */
static unsigned
sim_call_audio_stop_latency_ms(bool fast_stop, unsigned hangup_at_ms, unsigned retry_budget_ms)
{
	unsigned elapsed = 0;
	bool pending_stop = false;
	bool voice_started = false;

	while (elapsed < retry_budget_ms + 5000) {
		if (elapsed >= hangup_at_ms) {
			pending_stop = true;
		}
		if (!(fast_stop && pending_stop) && !voice_started && elapsed < retry_budget_ms) {
			if (fast_stop) {
				for (unsigned w = 0; w < 20 && !pending_stop; w++) {
					elapsed += 100;
					if (elapsed >= hangup_at_ms) {
						pending_stop = true;
					}
				}
			} else {
				elapsed += 2000;
			}
			if (!(fast_stop && pending_stop)) {
				continue;
			}
		}
		if (pending_stop) {
			return elapsed - hangup_at_ms;
		}
		elapsed += 100;
	}
	return 999999;
}

static void
test_calls(void)
{
	/* XPC interface discovery filter */
	CHECK(tu_selector_looks_like_xpc_interface("callServicesServerXPCInterface"));
	CHECK(tu_selector_looks_like_xpc_interface("callServicesDaemonDelegateXPCInterface"));
	CHECK(tu_selector_looks_like_xpc_interface("callServicesClientXPCInterface"));
	CHECK(tu_selector_looks_like_xpc_interface("tu_callServicesDaemonObserverXPCInterface"));
	CHECK(tu_selector_looks_like_xpc_interface("callServicesDaemonInterface"));
	CHECK(tu_selector_looks_like_xpc_interface("callCapabilitiesServerXPCInterface"));
	CHECK(!tu_selector_looks_like_xpc_interface("interfaceWithProtocol:"));
	CHECK(!tu_selector_looks_like_xpc_interface("sharedInstance"));
	CHECK(!tu_selector_looks_like_xpc_interface("alloc"));
	CHECK(!tu_selector_looks_like_xpc_interface("userInterfaceLayoutDirection"));
	CHECK(!tu_selector_looks_like_xpc_interface(NULL));

	/* Apple TelephonyUtilities TUCallStatus values (vayu_calls_fix=1) */
	const struct tu_status_map apple = {
		.active = 1, .held = 2, .dialing = 3, .sending = 3,
		.ringing = 4, .incoming = 4, .disconnecting = 5, .disconnected = 6
	};
	CHECK(map_voice_state_to_tu(MOCK_VAYU_VOICE_ORIGINATION, &apple) == 3);
	CHECK(map_voice_state_to_tu(MOCK_VAYU_VOICE_ALERTING, &apple) == 3);
	CHECK(map_voice_state_to_tu(MOCK_VAYU_VOICE_INCOMING, &apple) == 4);
	CHECK(map_voice_state_to_tu(MOCK_VAYU_VOICE_CONVERSATION, &apple) == 1);
	CHECK(map_voice_state_to_tu(MOCK_VAYU_VOICE_HOLD, &apple) == 2);
	CHECK(map_voice_state_to_tu(MOCK_VAYU_VOICE_DISCONNECTING, &apple) == 5);
	CHECK(map_voice_state_to_tu(MOCK_VAYU_VOICE_END, &apple) == 6);

	/* q6voice hangup latency during ringing: old code stalled until 30 s budget expired! */
	unsigned old_lat = sim_call_audio_stop_latency_ms(false, 2500, 30000);
	unsigned new_lat = sim_call_audio_stop_latency_ms(true, 2500, 30000);
	CHECK(old_lat >= 27000);
	CHECK(new_lat <= 100);
}

/* ============================================================================
 * 2. Personal Hotspot: CTTetheringStatus + CTDataConnectionStatus + poll bitmask
 * ========================================================================== */
enum {
	TETHER_NO_ERROR     = 0,
	TETHER_NOT_ALLOWED  = 1,
	TETHER_AUTH_FAILURE = 2,
};

enum {
	CONN_INACTIVE     = 0,
	CONN_ACTIVATING   = 1,
	CONN_ACTIVE       = 2,
};

struct tether_eval {
	int carrier_enabled;
	int user_authenticated;
	int failure;
	int conn_state;
	int poll_bits;
};

static struct tether_eval
eval_tethering(bool hotspot_fix, bool sim_ready, bool registered,
               bool sysctl_data_up, bool pdp_if_ready, bool pdp_ifindex,
               bool asserted, bool bridge_up)
{
	struct tether_eval out;
	int data_up = sysctl_data_up ? 1 : (hotspot_fix && pdp_if_ready ? 1 : 0);
	int pdp_up = hotspot_fix ? (pdp_if_ready ? 1 : 0) : (pdp_ifindex ? 1 : 0);
	int carrier_en = (sim_ready && registered) ? 1 : 0;
	int auth = hotspot_fix ? ((carrier_en || sim_ready) ? 1 : 0) :
	    ((sim_ready && data_up && pdp_up) ? 1 : 0);
	int failure = auth ? TETHER_NO_ERROR :
	    (hotspot_fix ? TETHER_NOT_ALLOWED : TETHER_AUTH_FAILURE);
	int active = (data_up && (pdp_up || pdp_ifindex)) ? 1 : 0;
	int conn_state = active ? CONN_ACTIVE :
	    ((hotspot_fix && asserted) ? CONN_ACTIVATING : CONN_INACTIVE);

	out.carrier_enabled = carrier_en;
	out.user_authenticated = auth;
	out.failure = failure;
	out.conn_state = conn_state;
	out.poll_bits = (asserted ? 1 : 0) | (data_up ? 2 : 0) |
	    (pdp_ifindex ? 4 : 0) | (bridge_up ? 8 : 0) |
	    (hotspot_fix && pdp_if_ready ? 16 : 0);
	return out;
}

static void
test_hotspot(void)
{
	/* Repro of live log t=24s (misd[95] starts before WDS finishes):
	 * Legacy code returned userAuthenticated=0, failure=2 -> launchd disabled bootpd! */
	struct tether_eval legacy = eval_tethering(false, true, true, false, false, true, false, false);
	CHECK(legacy.user_authenticated == 0);
	CHECK(legacy.failure == TETHER_AUTH_FAILURE);

	/* Fixed (vayu_hotspot_fix=1): early boot before WDS returns userAuthenticated=1, failure=0! */
	struct tether_eval early = eval_tethering(true, true, true, false, false, true, false, false);
	CHECK(early.carrier_enabled == 1);
	CHECK(early.user_authenticated == 1);
	CHECK(early.failure == TETHER_NO_ERROR);
	CHECK(early.conn_state == CONN_INACTIVE);

	/* misd calls setPacketContextActiveByServiceType + setAssertionForConnectionType while WDS still starting */
	struct tether_eval asserting = eval_tethering(true, true, true, false, false, true, true, false);
	CHECK(asserting.user_authenticated == 1);
	CHECK(asserting.failure == TETHER_NO_ERROR);
	CHECK(asserting.conn_state == CONN_ACTIVATING);

	/* pdp_ip0 comes UP|RUNNING with IPv4 (even before or alongside sysctl=1) -> poll_bits MUST change! */
	struct tether_eval pdp_up = eval_tethering(true, true, true, true, true, true, true, false);
	CHECK(pdp_up.conn_state == CONN_ACTIVE);
	CHECK(pdp_up.poll_bits != asserting.poll_bits);

	/* Also works if sysctl lags behind ifnet IPv4 configuration */
	struct tether_eval ifnet_only = eval_tethering(true, true, true, false, true, true, true, false);
	CHECK(ifnet_only.conn_state == CONN_ACTIVE);
	CHECK(ifnet_only.poll_bits != asserting.poll_bits);

	/* No SIM -> carrierEnabled=0, userAuthenticated=0, failure=NOT_ALLOWED */
	struct tether_eval nosim = eval_tethering(true, false, false, false, false, true, false, false);
	CHECK(nosim.carrier_enabled == 0);
	CHECK(nosim.user_authenticated == 0);
	CHECK(nosim.failure == TETHER_NOT_ALLOWED);
}

/* ============================================================================
 * 3. LTE Data: WDA 0x0020 raw hex decode (from live log), RX MRU, route/DNS
 * ========================================================================== */
static bool
lte_rx_accept(size_t pkt_len, size_t if_mtu, bool lte_fix)
{
	size_t limit = if_mtu;
	if (lte_fix && limit < 1500u) {
		limit = 1500u;
	}
	return pkt_len >= 20u && pkt_len <= limit;
}

static bool
lte_tx_accept(size_t pkt_len, size_t if_mtu)
{
	return pkt_len >= 20u && pkt_len <= if_mtu && pkt_len <= 1500u;
}

struct net_failover_state {
	bool use_rank_last;
	bool should_republish;
};

static struct net_failover_state
eval_net_failover(bool lte_fix, bool use_rank_last, const char *prim,
                  bool en0_active, bool en0_has_ip, unsigned global_dns_count)
{
	struct net_failover_state st = { .use_rank_last = use_rank_last, .should_republish = false };
	bool en0_lost = lte_fix ? (!en0_active || !en0_has_ip) : !en0_active;

	if (st.use_rank_last && (prim == NULL || (strcmp(prim, "en0") == 0 && en0_lost))) {
		st.use_rank_last = false;
		st.should_republish = true;
	} else if (!st.use_rank_last && en0_active && en0_has_ip) {
		st.use_rank_last = true;
		st.should_republish = true;
	} else if (lte_fix && prim != NULL && strcmp(prim, "pdp_ip0") == 0 && global_dns_count == 0) {
		st.should_republish = true;
	}
	return st;
}

static void
test_lte(void)
{
	/* Exact WDA rx bytes from cell_calls_hotspot_log.txt */
	static const uint8_t live_wda_rx[] = {
		0x02, 0x02, 0x00, 0x20, 0x00, 0x4e, 0x00,
		0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x10, 0x01, 0x00, 0x00,
		0x11, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00,
		0x12, 0x04, 0x00, 0x05, 0x00, 0x00, 0x00,
		0x13, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x14, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x15, 0x04, 0x00, 0x10, 0x00, 0x00, 0x00,
		0x16, 0x04, 0x00, 0x3f, 0x00, 0x00, 0x00,
		0x17, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
		0x18, 0x04, 0x00, 0x00, 0x7c, 0x00, 0x00,
		0x1a, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x1b, 0x01, 0x00, 0x00,
	};
	CHECK(sizeof(live_wda_rx) == 7u + 0x4eu);
	CHECK(vayu_bbq_tlv_scan(live_wda_rx + 7, 0x4e) == 1);

	uint32_t vlen = 0;
	const uint8_t *v_llp = vayu_bbq_tlv_find(live_wda_rx + 7, 0x4e, 0x11, &vlen);
	CHECK(v_llp != NULL && vlen == 4 && vayu_bbq_rd32(v_llp) == 2u); /* Raw IP */
	const uint8_t *v_ul = vayu_bbq_tlv_find(live_wda_rx + 7, 0x4e, 0x12, &vlen);
	CHECK(v_ul != NULL && vlen == 4 && vayu_bbq_rd32(v_ul) == 5u); /* UL QMAP */
	const uint8_t *v_dl = vayu_bbq_tlv_find(live_wda_rx + 7, 0x4e, 0x13, &vlen);
	CHECK(v_dl != NULL && vlen == 4 && vayu_bbq_rd32(v_dl) == 0u); /* DL agg DISABLED */
	const uint8_t *v_dlsz = vayu_bbq_tlv_find(live_wda_rx + 7, 0x4e, 0x16, &vlen);
	CHECK(v_dlsz != NULL && vlen == 4 && vayu_bbq_rd32(v_dlsz) == 0x3fu);
	const uint8_t *v_ulsz = vayu_bbq_tlv_find(live_wda_rx + 7, 0x4e, 0x18, &vlen);
	CHECK(v_ulsz != NULL && vlen == 4 && vayu_bbq_rd32(v_ulsz) == 0x7c00u);

	/* RX MRU vs TX MTU: 1410 passes both; 1420..1500 inbound TLS passes ONLY with lte_fix=1 */
	CHECK(lte_tx_accept(1410, 1410));
	CHECK(!lte_tx_accept(1420, 1410));
	CHECK(lte_rx_accept(178, 1410, false));
	CHECK(lte_rx_accept(1410, 1410, false));
	CHECK(!lte_rx_accept(1420, 1410, false));
	CHECK(!lte_rx_accept(1500, 1410, false));
	CHECK(lte_rx_accept(1420, 1410, true));
	CHECK(lte_rx_accept(1500, 1410, true));
	CHECK(!lte_rx_accept(1501, 1410, true));

	/* Wi-Fi <-> LTE failover & DNS watch */
	struct net_failover_state f1 = eval_net_failover(true, true, "en0", true, false, 2);
	CHECK(!f1.use_rank_last && f1.should_republish); /* en0 active but no IP -> promote pdp_ip0 */

	struct net_failover_state f2 = eval_net_failover(true, false, "pdp_ip0", true, true, 2);
	CHECK(f2.use_rank_last && f2.should_republish); /* en0 back with IP -> restore Last */

	struct net_failover_state f3 = eval_net_failover(true, false, "pdp_ip0", false, false, 0);
	CHECK(!f3.use_rank_last && f3.should_republish); /* Global/DNS empty on pdp_ip0 -> republish */

	struct net_failover_state f4 = eval_net_failover(true, false, "pdp_ip0", false, false, 2);
	CHECK(!f4.use_rank_last && !f4.should_republish); /* Steady state -> no churn */
}

/* ============================================================================
 * 4. SMS (error-47 retry, quiet dedupe) + vayu_sandbox_blastdoor.h predicates
 * ========================================================================== */
static uint64_t
sms_next_refresh_delay_ms(bool sms_fix, bool store_not_ready, uint32_t *retries, uint32_t refresh_s)
{
	if (sms_fix && store_not_ready && *retries < 6) {
		(*retries)++;
		return 5000u;
	}
	return (uint64_t)refresh_s * 1000u;
}

static bool
sms_should_log_list(bool sms_fix, bool quiet, bool *logged, uint32_t *last_count, uint32_t count)
{
	if (!sms_fix || !quiet || !(*logged) || count != 0 || *last_count != count) {
		*last_count = count;
		*logged = true;
		return true;
	}
	return false;
}

static void
test_sms_and_blastdoor(void)
{
	/* Error-47 early retry scheduling */
	uint32_t retries = 0;
	for (int i = 0; i < 6; i++) {
		CHECK(sms_next_refresh_delay_ms(true, true, &retries, 60) == 5000u);
	}
	CHECK(retries == 6);
	/* Bounded: after 6 retries falls back to refresh_s */
	CHECK(sms_next_refresh_delay_ms(true, true, &retries, 60) == 60000u);
	/* Legacy (sms_fix=0) waits 60s immediately */
	retries = 0;
	CHECK(sms_next_refresh_delay_ms(false, true, &retries, 60) == 60000u);

	/* Quiet refresh 0-message log spam suppression */
	bool logged = false;
	uint32_t last_cnt = 0;
	CHECK(sms_should_log_list(true, true, &logged, &last_cnt, 0) == true);   /* first 0 logged */
	CHECK(sms_should_log_list(true, true, &logged, &last_cnt, 0) == false);  /* repeated 0 suppressed */
	CHECK(sms_should_log_list(true, true, &logged, &last_cnt, 1) == true);   /* new msg logged */
	CHECK(sms_should_log_list(true, true, &logged, &last_cnt, 0) == true);   /* transition 1->0 logged */
	CHECK(sms_should_log_list(true, true, &logged, &last_cnt, 0) == false);  /* repeated 0 suppressed */

	/* vayu_sandbox_blastdoor.h real header predicates */
	struct vayu_sandbox_check_args ok_args = { .result = 0x16f000100ULL, .pid = 412, .operation = 0 };
	struct vayu_sandbox_check_args op_args = { .result = 0x16f000100ULL, .pid = 412, .operation = 0x1000 };
	struct vayu_sandbox_check_args null_res = { .result = 0, .pid = 412, .operation = 0 };

	CHECK(vayu_sandbox_blastdoor_answer(&ok_args, "MessagesBlastDoo", 1) == 1);
	CHECK(vayu_sandbox_blastdoor_answer(&ok_args, "MessagesBlastDoorService", 1) == 1);
	CHECK(vayu_sandbox_blastdoor_answer(&ok_args, "MessagesBlastDoo", 0) == 0);
	CHECK(vayu_sandbox_blastdoor_answer(&ok_args, "MobileSMS", 1) == 0);
	CHECK(vayu_sandbox_blastdoor_answer(&ok_args, "blastdoor", 1) == 0);
	CHECK(vayu_sandbox_blastdoor_answer(&op_args, "MessagesBlastDoo", 1) == 0);
	CHECK(vayu_sandbox_blastdoor_answer(&null_res, "MessagesBlastDoo", 1) == 0);
}

int
main(void)
{
	test_bootargs();
	test_calls();
	test_hotspot();
	test_lte();
	test_sms_and_blastdoor();

	printf("test_n05_cell: %d checks, %d failure(s)\n", g_checks, g_fails);
	return g_fails == 0 ? 0 : 1;
}
