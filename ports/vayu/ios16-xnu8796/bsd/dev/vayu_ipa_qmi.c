/*
 * vayu IPA QMI service 0x31: the modem-facing IPA 4.1 handshake, in stages.
 *
 * 0641 proved the ordering requirement: WDS Start crashes the modem at
 * ipa_ipfltr.init_done when this handshake has not happened. This client sends the exact
 * vayu-r-oss INIT_MODEM_DRIVER layout, waits for its answer and then sends INIT_COMPLETE.
 * Only then vayu_ipa_ready() may become true (once the firmware/PAS stage is also ready).
 *
 * vayu_ipa_qmi=N (absent: 2, the old behaviour) picks how far it goes; every stage prints one
 * line "vayu-ipa-qmi: S<n> <step>: OK|ERROR|TIMEOUT ...":
 *   0  nothing
 *   1  SMP2P "ipa" (ours 428 = 3, the modem's 435 if it asked) + lookup of the modem's 0x31/2; no request
 *   2  + host 0x31/1 published, INIT_MODEM_DRIVER, INDICATION_REGISTER, INIT_COMPLETE, 0x35
 *   3  + read-only WDS Get Packet Service Status (0x22)
 *   4  + WDS Start allowed in vayu_cell_data.c (needs vayu_cell_data=1 vayu_cell_net=1 vayu_ipa_data=1)
 * vayu_ipa_qmi_wait=MS (60000) for the lookup, vayu_ipa_qmi_timeout=MS (30000) for INIT_MODEM_DRIVER.
 *
 * Stock (vayu-r-oss ipa_qmi_service.c): one INIT_MODEM_DRIVER, 60 s timeout (:39, :677);
 * MASTER_DRIVER_INIT_COMPLETE_IND once both INIT_MODEM_DRIVER answered and INDICATION_REGISTER came
 * (:132, :1621), sent from the A5 server handle; 0x35 (INIT_MODEM_DRIVER_CMPLT) is not waited for (:285).
 *
 * vayu_ipa_try=BITS (absent: 0, the old behaviour, nothing new happens) adds experiments for a modem
 * that never answers INIT_MODEM_DRIVER:
 *   bit 0 (1)   send INDICATION_REGISTER 0x20 to the modem's IPA service first: a message with a
 *               trivial handler whose answer proves the service dispatches (2 s wait, "S2 VERIFY").
 *   bit 1 (2)   INIT carries is_ssr_bootup=1 (TLV 0x18). Stock sends 0/absent on a cold boot and 1
 *               after an SSR; on the SSR path the modem need not wait for the AP's uC before it
 *               answers, so this is the cheapest test of "the modem's handler waits for the uC".
 *   bit 2 (4)   INIT carries platform_type=2 instead of 3 (the generated enum's values are not in
 *               any source on the stand; both values are logged so the answer, if any, decides).
 *   bit 3 (8)   also send INSTALL_FILTER_RULE 0x23 with no rules: the message the AP's data path
 *               always sends and the modem's service always serves, so any answer proves dispatch.
 *   bit 4 (16)  send the same INIT_MODEM_DRIVER once more, but from the port we published as
 *               0x31/1 (vayu_qrtr_ops.send(host_port, ...)) instead of the client socket's own
 *               port: the address the modem's client already knows as the AP's IPA service. If
 *               the silence is about *who* asks, this answers where the client-port one does not.
 * Bits combine. Every line printed for them begins "S2 VERIFY", "S2 HOST 0x21" or "S2 SUMMARY",
 * or names the variant in the attempt line, so a run without the argument is byte-for-byte the
 * run of k16.
 *
 * k18 keeps what the probes found in globals and repeats it: one "S2 SUMMARY" line after the
 * attempts, after every late INIT, and every two minutes while the thread idles. r20 (k17,
 * vayu_ipa_try=9) lost the whole handshake block: the kernel's message buffer is 1 MB and the
 * capture kept only its first 512 KB and last 6.5 MB, so the lines were written and never read.
 * A summary repeated later cannot be lost that way. With no vayu_ipa_try, none of this prints.
 *
 * k19 continues where the k18 run (VAYU_IPA_TRY=bits 0,3,4) left the question: the modem's IPA
 * service answered 0x20 (result 1 error 3 INTERNAL), 0x23 (1, 94 NOT_SUPPORTED) and even an
 * unknown message id in 1 ms, but never 0x21, not from the client port and not from the published
 * host port; and its own SMP2P "ipa" entry never appeared. Five more opt-in bits ask, in this
 * order of decisiveness:
 *   bit 5 (0x20)  after the attempts: 0x20 and 0x7fff again. Alive: only the 0x21 handler is
 *                 pending. Silent: the 0x21 request wedged the modem's IPA task.
 *   bit 6 (0x40)  a 0x21 with no TLV at all (7-byte header).
 *   bit 7 (0x80)  a 0x21 with only platform_type (TLV 0x10).
 *   bit 8 (0x100) survey the modem's SMP2P items for its "ipa" (clock query) entry. Read only.
 *   bit 9 (0x200) clear our own "ipa" entry to 0 and set it back to 3 with an APCS ring: a
 *                 notification the modem sees after it booted, not the one it missed before MPSS.
 *                 The only write, and only when asked for; the survey does not do it.
 *   bit 10 (0x400) read the modem's crash-reason item (SMEM 421) before, between and after the
 *                 attempts: its text is the modem's own last words (the k18 run's census found an
 *                 "ipa_qmi_server.c:559: IPA Assert" there that was not at boot). Read only.
 *
 * vayu_ipa_seq=BITS (absent: 0, the old behaviour, nothing new happens) is the clean 0x21 sequence
 * this file was asked for after the k18 run: one client connection, no second source port, and the
 * two things the modem's IPA server needs before it can answer INIT_MODEM_DRIVER.
 *   bit 0 (1)  NEW_LOOKUP: before the QMI client's first request, send the QRTR NEW_LOOKUP control
 *              packet the client side of Linux sends through the name service, naming service 0x31
 *              and instance 2 and this client's own port (vayu_pas.c: vayu_qrtr_lookup_announce);
 *              send it a second time once the service has been found, so a name service that does
 *              not remember an early lookup still sees one naming the live service.
 *              The modem's QMI framework calls the IPA service's connect callback for a client the
 *              name service has seen; its connect callback is what stores ipa_qmi_server.client_handle,
 *              the value the 0x21 handler checks (firmware strings: "ipa_qmi_server.c:559: IPA Assert:
 *              connection_handle == ipa_qmi_server.client_handle failed !\"Invalid Connection Handle\"").
 *   bit 1 (2)  SMP2P CLOCK: survey the modem's "ipa" entry; if the modem has one, answer it with a
 *              fresh edge on our own entry (0 -> 3, an APCS ring at each step) before 0x21. The k18
 *              AP wrote 3 once before MPSS existed, so the modem may never have seen the event.
 *   bit 2 (4)  NO HOST PORT: a marker only. Any nonzero vayu_ipa_seq refuses vayu_ipa_try
 *              bit 4 (0x10) and never sends 0x21 from the published 0x31/1 port. The published
 *              port is a *different* connection handle from the client socket; the k18 host-port
 *              0x21 is the request that preceded the modem's assert by 60 s. Set the bit if the
 *              SUMMARY should name it (+no-host); the refusal itself does not depend on it.
 * The 0x20/0x23 probes are not part of the sequence: the modem's IPA server has no
 * INDICATION_REGISTER handler (only its client side sends that message) and answers 0x23 with
 * NOT_SUPPORTED ("Use QMI_IPA_INSTALL_FILTER_RULE_EX_REQ_V01 instead"). They are still available
 * through vayu_ipa_try, but a sequence run leaves them off.
 *
 * a11-qmi (after Q3, against mainline drivers/net/ipa ipa_qmi.c/ipa_smp2p.c/ipa_uc.c and vayu-r-oss
 * ipa_v3 ipa_qmi_service.c): every switch below is default 0/absent, and absent keeps the f6 run.
 *   vayu_ipa_ready_mainline=1  vayu_ipa_ready() also wants the modem's DRIVER_INIT_COMPLETE (0x35)
 *                 answered with a successful send: mainline ipa_qmi_ready() needs uc_ready (the modem
 *                 loads the IPA uC on a first boot and says so with 0x35). The old gate was
 *                 INIT_MODEM_DRIVER + INIT_COMPLETE only (vendor: :97-145, :1587-1638, no 0x35).
 *                 =2: the same, and INIT_COMPLETE_IND (0x22) is held until 0x35 as well (mainline
 *                 order: 0x22 only once modem_ready && uc_ready); vendor sends 0x22 without 0x35.
 *   vayu_ipa_skip_uc_load=V    TLV 0x18 (mainline skip_uc_load = vendor is_ssr_bootup) present with
 *                 value V (0 or 1). Absent: the TLV is absent (vendor first boot, !ipa3_uc_loaded_check()).
 *                 Mainline always sends it: 0 on a first boot. =0 is the mainline cold-boot message;
 *                 =1 tells the modem the uC is already loaded (what vayu_ipa_try bit 1 sends).
 *   vayu_ipa_qmi_order=1       the mainline ipa_qmi_setup() order: our 0x31/1 server is published
 *                 *before* the client lookup, and INIT_MODEM_DRIVER is the first message the client
 *                 sends once the modem's 0x31/2 appears: no NEW_LOOKUP to the modem (Linux's name
 *                 service keeps lookups local), no INDICATION_REGISTER wait, no 0x7fff probe, no
 *                 SMP2P survey or dance, none of the vayu_ipa_try requests before it.
 *   vayu_ipa_qmi_dump=1        print the encoded INIT_MODEM_DRIVER (header + TLVs) once, before the
 *                 first attempt: the bytes that go to the modem. Logging only.
 * a11 g-series: g4 (vayu_ipa_skip_uc_load=1) got INIT_MODEM_DRIVER answered in 6 ms (ctrl ep 13,
 * default ep 13, init pending 1); with the TLV absent or 0 the modem never answers (its first-boot
 * path loads the IPA uC, and that stalls). With skip_uc_load=1 the modem was told the uC is loaded
 * and sends no 0x35, so vayu_ipa_ready_mainline does not wait for one then (mainline: uc_ready
 * survives a modem restart; skip_uc_load=1 is that state). Right after INIT the modem sent
 * CONFIG_REQ (0x27), which was answered NOT_SUPPORTED and closed the data path:
 *   vayu_ipa_qmi_vendor_acks=1  answer the modem's CONFIG_REQ (0x27) and FILTER_INSTALLED_NOTIF (0x24)
 *                 with success, as vayu-r-oss does: handle_ipa_config_req() calls
 *                 ipa_mhi_handle_ipa_config_req(), which on a GSI transport changes nothing and returns
 *                 0 (ipa_mhi_client.c:2998-3013); ipa3_handle_filter_installed_notify_req() only
 *                 answers (ipa_qmi_service.c). The request is printed. INSTALL_FILTER_RULE (0x23) still
 *                 fails closed here: vendor caches those rules, which this file does not do.
 *   vayu_ipa_flt_ack=1  (from snatch 640c7df) also answer the modem's INSTALL_FILTER_RULE (0x23) on our
 *                 host port with SUCCESS, programming nothing, as Linux ipa3 handle_install_filter_rule_req
 *                 does (ipa_qmi_service.c:156-213: it caches the uplink rules, answers success and echoes
 *                 each filter_spec_ex rule_id in TLV 0x11). The encoding, from msm-4.14
 *                 ipa_qmi_service_v01.c: TLV 0x15 filter_spec_ex_list = a 1-byte count, then per entry
 *                 ipa_filter_spec_ex_type_v01 packed: ip_type 4, filter_rule 150 (ipa_filter_rule_type_v01:
 *                 the fixed arrays all sent), filter_action 4, is_routing_table_index_valid 1,
 *                 route_table_index 4, is_mux_id_valid 1, mux_id 4, rule_id 4 at +168, is_rule_hashable 1:
 *                 173 bytes. The reply's TLV 0x11 rule_id = a 1-byte count, then the ids (u32), at most
 *                 MAX_NUM_Q6_RULE (35) as Linux. A request of another shape: success with no ids. The
 *                 request is printed (its first 96 bytes) as 0x27/0x24 are.
 * c-cell, after hackios-raphael (same SM8150: 0x22 only once 0x21 answered, 0x20 and 0x35 came):
 *   vayu_ipa_strict_uc_ready=N (default 0: the gate above). The old ipa_uc_ready() is true on a 0x35 *or*
 *                 when the AP itself asked skip_uc_load=1 -- a request, not a state, and on vayu nobody
 *                 loaded the uC then (o-series). N keeps "asked", "0x35" and "uC hardware" apart and makes
 *                 vayu_ipa_ready(), the gate of WDS Start, want: 1 the modem's 0x35 answered, 2 the uC's
 *                 own INIT_COMPLETED read from its shared area (needs vayu_ipa_uc_watch=1 when
 *                 vayu_ipa_uc_skip=1), 3 both. Independent of vayu_ipa_ready_mainline, which still
 *                 decides when 0x22 is sent. One "S2 UC STATE" line names all three after the attempts,
 *                 when the gate opens and every 30 s while it holds a ready handshake back.
 *   vayu_ipa_uc_counter_notify=1 (default 0): once INIT_MODEM_DRIVER was answered with success and the
 *                 modem's 0x35 was answered, in either order, the IPA thread sends the uC DEBUG_GET_INFO
 *                 of stock ipa3_uc_map_cntr_reg_notify() (vayu_ipa.c has the details): what vayu-r-oss
 *                 does on IPA 4.1 at exactly that point (ipa_qmi_service.c:285-293, 1609-1616). Without
 *                 a 0x35 it never runs; with skip_uc_load=1 the modem sends none, so it does not either.
 * vayu_ipa_smp2p_watch / vayu_ipa_smp2p_mainline are in vayu_ipa.c. Lines say what they are:
 * "S1 SMP2P" now names item 428 as ours and 435 as the modem's.
 *
 * vayu_ipa_filter_accept=1 (default 0): decode/cache 0x23 in the downstream
 * modem-owned embedded-pipe model. ex2 omits response IDs; invalid requests
 * get no reply, like downstream. Logging runs on the IPA thread after send.
 *
 * It does not configure GSI rings or carry packets. Those belong to vayu_ipa_data.c.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/errno.h>
#include <sys/hakios.qmi.h>
#include <sys/hakios.qrtr.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/vayu_ipa.h>
#include <sys/vayu_ipa_data.h>
#include <sys/vayu_ipa_qmi.h>
#include <sys/vayu_ipa_modem_stats.h>
#include <sys/vayu_cell_net.h>
#include <sys/vayu_ipa_flt.h>
#include <sys/vayu_pas.h>

extern void loader_log_putc(char c);
extern bool vayu_ipa_firmware_ready(void);

static struct qmi_handle ipa_qmi, wds_qmi;
static bool ipa_qmi_up, wds_qmi_up, ipa_started, ipa_running;
static volatile bool ipa_stop, ipa_modem_there, wds_there;
static uint32_t ipa_node, ipa_port, ipa_version, wds_node, wds_port, wds_version;
static volatile bool indication_wanted, init_done, complete_sent, driver_complete;
static uint32_t client_node, client_port;
static struct hakios_qrtr_port *host_port;
static uint32_t qmi_wait_ms = 60000, qmi_timeout_ms = 30000;
static uint32_t qmi_regwait_ms = 5000, qmi_attempts = 3;
static bool qmi_trace;
/* vayu_ipa_try: opt-in experiments for a modem that does not answer INIT_MODEM_DRIVER (see the top
 * of this file). 0 or absent: nothing below changes anything. */
#define VAYU_IPA_TRY_HELLO      (1u << 0)
#define VAYU_IPA_TRY_SSR        (1u << 1)
#define VAYU_IPA_TRY_PLATFORM2  (1u << 2)
#define VAYU_IPA_TRY_FILTER     (1u << 3)
#define VAYU_IPA_TRY_HOST_INIT  (1u << 4)
/* k19's extra bits (all off by default, like the five above):
 *   bit 5 (32)   POST:  after the attempts, ask the service the two questions it answered before
 *                       (0x20 and an unknown id). Both answered: the task lives and only the 0x21
 *                       handler is pending. Both silent: our 0x21 wedged the modem's IPA task.
 *   bit 6 (64)   EMPTY: the same INIT_MODEM_DRIVER as a 7-byte header, no TLV at all. An answer
 *                       (any result/error) separates "the handler blocks on its body" from
 *                       "the handler blocks always"; silence here too settles it the other way.
 *   bit 7 (128)  MIN:   the same INIT with only platform_type (TLV 0x10, 4 bytes).
 *   bit 8 (256)  SMP2P: survey the modem's SMP2P items for an "ipa" entry (its clock query). Read
 *                       only: it says whether the modem ever asked the AP for the IPA clock.
 *   bit 9 (512)  DANCE:  clear our own "ipa" entry to 0 and set it back to 3 with an APCS ring: a
 *                       notification the modem can see *after* it booted, not one it missed. The
 *                       only write; separate from the survey so a run can have one without the
 *                       other. */
#define VAYU_IPA_TRY_POST       (1u << 5)
#define VAYU_IPA_TRY_EMPTY      (1u << 6)
#define VAYU_IPA_TRY_MIN        (1u << 7)
#define VAYU_IPA_TRY_SMP2P      (1u << 8)
#define VAYU_IPA_TRY_DANCE      (1u << 9)
/* bit 10 (1024) CRASH: read the modem's crash-reason item (SMEM 421) and print its text, before
 * the first request, after every 0x21 attempt and after the late ones. The k18 run's census at
 * shutdown found item 421 in the global partition carrying
 * "ipa_qmi_server.c:559:IPA Assert: connection_handle == ipa_qmi_server.client_handle" although it
 * was absent at boot; this dates that write to the interval between two reads. Read only. */
#define VAYU_IPA_TRY_CRASH      (1u << 10)
/* vayu_ipa_seq: the clean 0x21 sequence (see the top of this file). 0 or absent: nothing below
 * changes anything; the k25 behaviour is kept byte for byte. */
#define VAYU_IPA_SEQ_NEWLOOKUP  (1u << 0)
#define VAYU_IPA_SEQ_CLOCK      (1u << 1)
#define VAYU_IPA_SEQ_NO_HOST    (1u << 2)
static uint32_t qmi_try;
static uint32_t qmi_seq;
/* a11-qmi switches (see the top of this file). qmi_skip_uc < 0: TLV 0x18 absent. */
static uint32_t qmi_ready_mainline, qmi_order, qmi_dump, qmi_vendor_acks, qmi_filter_ack;
static uint32_t qmi_filter_accept;
static uint32_t qmi_init_diag;
static void ipa_probe(void);
static int32_t qmi_skip_uc = -1;
static volatile bool driver_complete_acked;    /* 0x35 answered and the answer sent without an error */
/* c-cell vayu_ipa_strict_uc_ready (see the top of this file): 0 the old gate, 1 0x35, 2 the uC's own
 * INIT_COMPLETED, 3 both. */
static uint32_t qmi_strict_uc;
/* Work the QRTR receive callback must not do itself (GSI commands, uC polls): the IPA thread does it. */
static volatile bool wan_due;
/* vayu_ipa_uc_counter_notify=1: once both the 0x21 answer and 0x35 are in (stock: either order). */
static uint32_t qmi_counter_notify;
static bool counter_notified;

/* The last 0x21 answer, so the sequence's SUMMARY can say answered/silent and with what result
 * even when the reply was an error (ipa_init_modem_driver() only keeps init_done on success). */
static volatile bool init_answered;
static volatile uint16_t init_result, init_error;

/* What the probes found, kept so that a later line can repeat it (see the top of this file):
 *   0 not asked, 1 asked but silent, 2 answered success, 3 answered with an error/failed to send. */
static volatile uint32_t probe_020, probe_023;
static uint32_t init_attempts_made;
/* The bit-4 request from the published port: its transaction id, what came back, and when it went. */
static volatile uint16_t host_init_id, host_init_result, host_init_error;
static volatile uint64_t host_init_started;
static volatile uint32_t host_init_state;   /* 0 not asked, 1 waiting, 2 answered ok, 3 answered error, 4 silent, 5 send error */

static int say(const char *format, ...) __printflike(1, 2);
static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;
	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) loader_log_putc(*c);
	printf("%s", line);
	return length;
}

static uint64_t
now_ms(void)
{
	uint64_t abs = mach_absolute_time(), ns = 0;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_MSEC;
}

uint32_t
vayu_ipa_qmi_stage(void)
{
	uint32_t stage = 2;

	PE_parse_boot_argn("vayu_ipa_qmi", &stage, sizeof(stage));
	return stage;
}

/* Wait until *flag or stop, at most ms; returns the time waited. */
static uint64_t
wait_for(volatile bool *flag, uint64_t ms)
{
	uint64_t waited = 0;

	while (!*flag && !ipa_stop && waited < ms) {
		delay_for_interval(50, NSEC_PER_MSEC);
		waited += 50;
	}
	return waited;
}

static int
ipa_result(const uint8_t *data, size_t length, uint16_t *result, uint16_t *error)
{
	if (length < 7) return -1;
	for (size_t at = 7; at + 3 <= length;) {
		uint16_t size = (uint16_t)(data[at + 1] | data[at + 2] << 8);
		if (size > length - at - 3) return -1;
		if (data[at] == 2 && size >= 4) {
			*result = (uint16_t)(data[at + 3] | data[at + 4] << 8);
			*error = (uint16_t)(data[at + 5] | data[at + 6] << 8);
			return 0;
		}
		at += 3 + size;
	}
	return -1;
}

/* The QMI error code in words (bsd/sys/hakios.qmi.h: the values the modem's IPA service uses in
 * its replies). The k18 run answered 0x20 with 3 and 0x23 with 94. */
static const char *
ipa_error_name(uint16_t error)
{
	switch (error) {
	case QMI_ERR_NONE_V01: return "NONE";
	case QMI_ERR_MALFORMED_MSG_V01: return "MALFORMED_MSG";
	case QMI_ERR_NO_MEMORY_V01: return "NO_MEMORY";
	case QMI_ERR_INTERNAL_V01: return "INTERNAL";
	case QMI_ERR_CLIENT_IDS_EXHAUSTED_V01: return "CLIENT_IDS_EXHAUSTED";
	case QMI_ERR_INVALID_ID_V01: return "INVALID_ID";
	case QMI_ERR_ENCODING_V01: return "ENCODING";
	case QMI_ERR_DISABLED_V01: return "DISABLED";
	case QMI_ERR_INCOMPATIBLE_STATE_V01: return "INCOMPATIBLE_STATE";
	case QMI_ERR_NOT_SUPPORTED_V01: return "NOT_SUPPORTED";
	default: return "other";
	}
}

/* Up to 24 bytes of a reply on one line: when a decode fails, the raw answer is the evidence. */
static void
ipa_say_hex(const char *what, const uint8_t *bytes, size_t length)
{
	char hex[3 * 24 + 4];
	size_t at = 0;

	if (length > 24) length = 24;
	for (size_t i = 0; i < length && at + 4 < sizeof(hex); i++) {
		at += (size_t)snprintf(hex + at, sizeof(hex) - at, "%02x ", bytes[i]);
	}
	hex[at] = 0;
	say("vayu-ipa-qmi: %s: raw %s\n", what, hex);
}

/* k19, vayu_ipa_try bit 10: the modem's crash-reason item (SMEM 421, qcom,crash_reason_smem) as
 * text. Empty at boot; whatever the modem writes into it later is its own last words. */
static void
ipa_crash_item(const char *when)
{
	uint32_t size = 0, at = vayu_smem_item(1, 421, &size);
	char text[129];
	uint32_t length;

	if (at == 0) {
		say("vayu-ipa-qmi: S2 CRASH 421 %s: absent\n", when);
		return;
	}
	memset(text, 0, sizeof(text));
	length = size < sizeof(text) - 1 ? size : sizeof(text) - 1;
	if (!vayu_smem_peek(at, text, length)) {
		say("vayu-ipa-qmi: S2 CRASH 421 %s: %u bytes at %#x, unreadable\n", when, size, at);
		return;
	}
	for (uint32_t i = 0; i < length; i++) {
		if (text[i] != 0 && (text[i] < 0x20 || text[i] > 0x7e)) text[i] = '.';
	}
	say("vayu-ipa-qmi: S2 CRASH 421 %s: %u bytes: \"%s\"\n", when, size, text);
}

/*
 * a11 (j1: after a WDS Start the modem answered no QMI request at all, then GLINK sends failed with
 * ENOBUFS): what the modem itself says, read only. Its crash-reason item 421 and every entry of its
 * outbound SMP2P item 435 by name ("slave-kernel" bit 0 is the error-fatal bit of Linux's
 * qcom_q6v5, bit 1 ready, bit 2 handover).
 */
void
vayu_ipa_modem_snapshot(const char *when)
{
	uint32_t size = 0, at = vayu_smem_item(1, 435, &size), entries;
	char line[200];
	size_t used = 0;

	ipa_crash_item(when);
	if (at == 0 || size < 40 || vayu_smem_word(at) != 0x504d5324U) {   /* "$SMP" */
		say("vayu-ipa-qmi: MODEM %s: its SMP2P item 435 is not readable\n", when);
		return;
	}
	entries = vayu_smem_word(at + 12) >> 16;
	if (entries > 16) entries = 16;
	line[0] = 0;
	for (uint32_t i = 0; i < entries && 40 + 20 * i <= size && used < sizeof(line); i++) {
		char name[17];

		for (uint32_t w = 0; w < 4; w++) {
			uint32_t word = vayu_smem_word(at + 20 + 20 * i + 4 * w);

			memcpy(name + 4 * w, &word, 4);
		}
		name[16] = 0;
		for (int c = 0; c < 16 && name[c]; c++) {
			if (name[c] < 0x20 || name[c] > 0x7e) name[c] = '.';
		}
		used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%s=%#x", i ? " " : "", name,
		    vayu_smem_word(at + 36 + 20 * i));
	}
	say("vayu-ipa-qmi: MODEM %s: SMP2P 435 flags %#x, %u entries: %s\n", when, vayu_smem_word(at + 16),
	    entries, line);
}

/* k19 (vayu_ipa_try bits 5..7): one request to the modem's IPA service with its own timeout,
 * decoded by the plain result/error table. The ordinary INIT keeps ipa_init_modem_driver(): this
 * is for questions whose shape is a decision (empty body, one TLV, a re-ask after a timeout). */
static void
ipa_ask(const char *what, uint16_t message, const struct qmi_elem_info *req_ei, const void *req,
    uint64_t timeout_ms)
{
	struct vayu_ipa_reg_resp resp = { 0 };
	struct sockaddr_qrtr to = { .sq_family = AF_QIPCRTR, .sq_node = ipa_node, .sq_port = ipa_port };
	struct qmi_txn txn;
	uint8_t raw[96];
	uint64_t started;
	int ret;

	ret = qmi_txn_init(&ipa_qmi, &txn, vayu_ipa_reg_resp_ei, &resp);
	if (ret < 0) {
		say("vayu-ipa-qmi: %s: ERROR no transaction (%d)\n", what, ret);
		return;
	}
	txn.raw = raw;
	txn.raw_size = sizeof(raw);
	txn.raw_length = 0;
	started = now_ms();
	ret = qmi_send_request(&ipa_qmi, &to, &txn, message, 256, req_ei, req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		say("vayu-ipa-qmi: %s: ERROR send %d\n", what, ret);
		return;
	}
	ret = hakios_qmi_txn_wait_ms(&txn, timeout_ms);
	if (ret == -ETIMEDOUT) {
		say("vayu-ipa-qmi: %s: TIMEOUT no reply in %llu ms to node %u port %u\n", what, timeout_ms,
		    ipa_node, ipa_port);
		return;
	}
	if (ret < 0) {
		say("vayu-ipa-qmi: %s: ERROR reply not decoded (%d) after %llu ms\n", what, ret,
		    now_ms() - started);
		if (txn.raw_length > 0) ipa_say_hex(what, txn.raw, txn.raw_length);
		return;
	}
	say("vayu-ipa-qmi: %s: answered after %llu ms (result %u %s, error %u %s, %zu bytes)\n", what,
	    now_ms() - started, (unsigned)resp.result.result,
	    resp.result.result == QMI_RESULT_SUCCESS_V01 ? "SUCCESS" : "FAILURE",
	    (unsigned)resp.result.error, ipa_error_name(resp.result.error), txn.raw_length);
}

/* vayu_ipa_try bit 7: the smallest INIT_MODEM_DRIVER that still says which platform this is. */
struct vayu_ipa_min_req {
	uint8_t platform_type_valid;
	uint32_t platform_type;
};
static const struct qmi_elem_info vayu_ipa_min_req_ei[] = {
	VAYU_IPA_OPT(struct vayu_ipa_min_req, platform_type_valid, 0x10),
	VAYU_IPA_EI(QMI_SIGNED_4_BYTE_ENUM, struct vayu_ipa_min_req, platform_type, 0x10),
	{ .data_type = QMI_EOTI },
};

/* The body of INIT_MODEM_DRIVER, byte-for-byte the vayu IPA 4.1 memory layout from downstream
 * (ipa_utils.c ipa_4_1_mem_part, ipa_qmi_service.c ipa3_qmi_init_modem_send_sync_msg). Shared by
 * the client-socket request and by vayu_ipa_try bit 4's send from the published host port, so the
 * two carry the same bytes and only the source port differs. */
static void
ipa_init_request(struct vayu_ipa_init_req *req)
{
	uint32_t o = vayu_ipa_restricted_bytes();

	memset(req, 0, sizeof(*req));
	req->platform_type_valid = 1;
	req->platform_type = (qmi_try & VAYU_IPA_TRY_PLATFORM2) ? 2 : VAYU_IPA_PLATFORM_MSM_ANDROID;
	req->hdr_tbl_info_valid = 1;
	req->hdr_tbl_info.start = 0x688 + o;
	req->hdr_tbl_info.end = 0x688 + o + 0x140 - 1;
	req->v4_route_tbl_info_valid = 1;
	req->v4_route_tbl_info.start = 0x508 + o;
	req->v4_route_tbl_info.num_indices = 7;
	req->v6_route_tbl_info_valid = 1;
	req->v6_route_tbl_info.start = 0x608 + o;
	req->v6_route_tbl_info.num_indices = 7;
	req->v4_filter_tbl_start_addr_valid = 1;
	req->v4_filter_tbl_start_addr = 0x308 + o;
	req->v6_filter_tbl_start_addr_valid = 1;
	req->v6_filter_tbl_start_addr = 0x408 + o;
	req->modem_mem_info_valid = 1;
	req->modem_mem_info.start = 0x13f0 + o;
	req->modem_mem_info.size = 0x100c;
	req->ctrl_comm_dest_end_pt_valid = 1;
	req->ctrl_comm_dest_end_pt = 11;       /* IPA_CLIENT_APPS_WAN_CONS */
	/* is_ssr_bootup absent: first boot (stock: !ipa3_uc_loaded_check()). vayu_ipa_try bit 1 asks
	 * for the post-SSR shape instead; that is the only difference in the message.
	 * vayu_ipa_skip_uc_load=V (a11) puts the TLV in with V; it wins over the try bit. */
	if (qmi_skip_uc >= 0) {
		req->is_ssr_bootup_valid = 1;
		req->is_ssr_bootup = (uint8_t)qmi_skip_uc;
	} else if (qmi_try & VAYU_IPA_TRY_SSR) {
		req->is_ssr_bootup_valid = 1;
		req->is_ssr_bootup = 1;
	}
	req->hdr_proc_ctx_tbl_info_valid = 1;
	req->hdr_proc_ctx_tbl_info.start = 0x7d0 + o;
	req->hdr_proc_ctx_tbl_info.end = 0x7d0 + o + 0x200 - 1;
	req->v4_hash_route_tbl_info_valid = 1;
	req->v4_hash_route_tbl_info.start = 0x488 + o;
	req->v4_hash_route_tbl_info.num_indices = 7;
	req->v6_hash_route_tbl_info_valid = 1;
	req->v6_hash_route_tbl_info.start = 0x588 + o;
	req->v6_hash_route_tbl_info.num_indices = 7;
	req->v4_hash_filter_tbl_start_addr_valid = 1;
	req->v4_hash_filter_tbl_start_addr = 0x288 + o;
	req->v6_hash_filter_tbl_start_addr_valid = 1;
	req->v6_hash_filter_tbl_start_addr = 0x388 + o;
	req->hw_stats_quota_base_addr_valid = 1;
	req->hw_stats_quota_base_addr = 0xc30 + o;
	req->hw_stats_quota_size_valid = 1;
	req->hw_stats_quota_size = 0x60;
	req->hw_drop_stats_base_addr_valid = 1;
	req->hw_drop_stats_base_addr = 0x13d0 + o;
	req->hw_drop_stats_table_size_valid = 1;
	req->hw_drop_stats_table_size = 0x20;
}

static char ipa_qmi_init_dump[8192];
static size_t ipa_qmi_init_dump_used;
static LCK_GRP_DECLARE(ipa_qmi_dump_group, "vayu-ipa-qmi-dump");
static LCK_MTX_DECLARE(ipa_qmi_dump_lock, &ipa_qmi_dump_group);

static void ipa_dump_say(const char *format, ...) __printflike(1, 2);
static void
ipa_dump_say(const char *format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	lck_mtx_lock(&ipa_qmi_dump_lock);
	if (strlen(line) < sizeof(ipa_qmi_init_dump) - ipa_qmi_init_dump_used) {
		memcpy(ipa_qmi_init_dump + ipa_qmi_init_dump_used, line, strlen(line) + 1);
		ipa_qmi_init_dump_used += strlen(line);
	}
	lck_mtx_unlock(&ipa_qmi_dump_lock);
	say("%s", line);
}

static int
ipa_qmi_init_dump_sysctl SYSCTL_HANDLER_ARGS
{
	int error;

	lck_mtx_lock(&ipa_qmi_dump_lock);
	error = sysctl_handle_string(oidp, ipa_qmi_init_dump, sizeof(ipa_qmi_init_dump), req);
	lck_mtx_unlock(&ipa_qmi_dump_lock);
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, vayu_ipa_qmi_init_dump, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, ipa_qmi_init_dump_sysctl, "A", "First encoded IPA INIT request and TLVs");

static uint32_t
ipa_dump_le(const uint8_t *bytes, unsigned n)
{
	uint32_t value = 0;

	for (unsigned i = 0; i < n; i++) value |= (uint32_t)bytes[i] << (8 * i);
	return value;
}

/* Decode the encoded packet, rather than the C request's padding and valid flags. */
static bool
ipa_dump_tlvs(const uint8_t *bytes, size_t length)
{
	static const struct {
		uint8_t type, size;
		const char *name;
	} fields[] = {
		{ 0x10, 4, "platform_type" }, { 0x11, 8, "hdr start/end" },
		{ 0x12, 8, "v4 route start/count" }, { 0x13, 8, "v6 route start/count" },
		{ 0x14, 4, "v4 filter start" }, { 0x15, 4, "v6 filter start" },
		{ 0x16, 8, "modem memory start/size" }, { 0x17, 4, "ctrl endpoint" },
		{ 0x18, 1, "skip_uc_load/is_ssr_bootup" }, { 0x19, 8, "hdr proc ctx start/end" },
		{ 0x1a, 8, "zip start/end" }, { 0x1b, 8, "v4 hash route start/count" },
		{ 0x1c, 8, "v6 hash route start/count" },
		{ 0x1d, 4, "v4 hash filter start" }, { 0x1e, 4, "v6 hash filter start" },
		{ 0x1f, 4, "quota base" }, { 0x20, 4, "quota size" },
		{ 0x21, 4, "drop base" }, { 0x22, 4, "drop size" },
	};
	uint32_t seen = 0;

	if (length < 7 || bytes[0] != QMI_REQUEST || ipa_dump_le(bytes + 3, 2) != VAYU_IPA_INIT_MODEM_DRIVER ||
	    ipa_dump_le(bytes + 5, 2) != length - 7) {
		ipa_dump_say("vayu-ipa-qmi: S2 TLV 0x21: INVALID header/length %lu\n", (unsigned long)length);
		return false;
	}
	for (size_t at = 7; at < length;) {
		if (length - at < 3) return false;
		unsigned type = bytes[at], size = ipa_dump_le(bytes + at + 1, 2), field;

		at += 3;
		if (size > length - at) {
			ipa_dump_say("vayu-ipa-qmi: S2 TLV 0x21: TRUNCATED type %#x size %u at %lu\n",
			    type, size, (unsigned long)at);
			return false;
		}
		for (field = 0; field < sizeof(fields) / sizeof(fields[0]); field++) {
			if (fields[field].type == type) break;
		}
		if (field == sizeof(fields) / sizeof(fields[0]) || fields[field].size != size || (seen & (1u << field))) {
			ipa_dump_say("vayu-ipa-qmi: S2 TLV 0x21: UNKNOWN/wrong size/duplicate type %#x size %u\n", type, size);
			return false;
		}
		seen |= 1u << field;
		ipa_dump_say("vayu-ipa-qmi: S2 TLV 0x21 +%lu type %#x size %u %s = %#x/%#x\n", (unsigned long)(at - 3),
		    type, size, fields[field].name, ipa_dump_le(bytes + at, size == 1 ? 1 : 4),
		    size == 8 ? ipa_dump_le(bytes + at + 4, 4) : 0);
		at += size;
	}
	ipa_dump_say("vayu-ipa-qmi: S2 TLV 0x21: END fields %#x TLV 0x18 %s\n", seen, seen & (1u << 8) ? "present" : "absent");
	return true;
}

/* Returns true when the modem answered success. */
static bool
ipa_init_modem_driver(void)
{
	struct vayu_ipa_init_req req;
	struct vayu_ipa_init_resp resp = { 0 };
	struct sockaddr_qrtr to = { .sq_family = AF_QIPCRTR, .sq_node = ipa_node, .sq_port = ipa_port };
	struct qmi_txn txn;
	uint32_t o = vayu_ipa_restricted_bytes();
	uint64_t started;
	int ret;

	ipa_init_request(&req);
	init_answered = false;
	init_result = init_error = 0xffff;

	ret = qmi_txn_init(&ipa_qmi, &txn, vayu_ipa_init_resp_ei, &resp);
	if (ret < 0) {
		say("vayu-ipa-qmi: S2 INIT_MODEM_DRIVER: ERROR no transaction (%d)\n", ret);
		return false;
	}
	if (qmi_dump) {
		static bool dumped;

		if (!dumped) {
			uint8_t bytes[256];
			int length = hakios_qmi_encode(QMI_REQUEST, VAYU_IPA_INIT_MODEM_DRIVER, (uint16_t)txn.id,
			    vayu_ipa_init_req_ei, &req, bytes, sizeof(bytes));

			dumped = true;
			ipa_dump_say("vayu-ipa-qmi: S2 DUMP 0x21: %d bytes (header 7 + TLVs), transaction %#x, to node %u port %u\n",
			    length, (unsigned)txn.id, ipa_node, ipa_port);
			if (length > 0 && length <= (int)sizeof(bytes)) {
				(void)ipa_dump_tlvs(bytes, (size_t)length);
				for (int at = 0; at < length; at += 32) {
					char hex[3 * 32 + 1];
					int used = 0;

					for (int i = at; i < length && i < at + 32; i++) {
						used += snprintf(hex + used, sizeof(hex) - (size_t)used, "%02x ", bytes[i]);
					}
					ipa_dump_say("vayu-ipa-qmi: S2 DUMP 0x21 +%03d: %s\n", at, hex);
				}
			}
		}
	}
	static bool diag5_timeout_taken;
	bool diag5 = vayu_ipa_diag5_enabled() && !diag5_timeout_taken;
	static bool snapshot_taken;
	static bool observe_taken;
	bool snapshot = qmi_init_diag != 0 && !snapshot_taken;
	bool observe = false;

	if (!observe_taken) {
		observe_taken = true;
		observe = vayu_ipa_init_observe_start(qmi_timeout_ms);
	}

	if (snapshot) {
		snapshot_taken = true;
		vayu_ipa_init_snapshot("before first 0x21");
	}
	if (diag5) vayu_ipa_diag5_snapshot("before first 0x21 timeout");
	started = now_ms();
	ret = qmi_send_request(&ipa_qmi, &to, &txn, VAYU_IPA_INIT_MODEM_DRIVER, 256, vayu_ipa_init_req_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		if (observe) vayu_ipa_init_observe_end(ret);
		say("vayu-ipa-qmi: S2 INIT_MODEM_DRIVER: ERROR send %d\n", ret);
		vayu_ipa_tl("0x21 INIT_MODEM_DRIVER: send ERROR %d", ret);
		return false;
	}
	vayu_ipa_tl("0x21 INIT_MODEM_DRIVER sent (TLV 0x18 %s)", req.is_ssr_bootup_valid ?
	    (req.is_ssr_bootup ? "= 1" : "= 0") : "absent");
	ret = hakios_qmi_txn_wait_ms(&txn, qmi_timeout_ms);
	if (observe) vayu_ipa_init_observe_end(ret);
	if (snapshot) {
		vayu_ipa_init_snapshot("after first 0x21 wait");
	}
	if (diag5) vayu_ipa_diag5_snapshot(ret == -ETIMEDOUT ? "after first 0x21 timeout" : "after 0x21 reply");
	if (ret == -ETIMEDOUT) {
		if (diag5) {
			diag5_timeout_taken = true;
			ipa_probe();
		}
		say("vayu-ipa-qmi: S2 INIT_MODEM_DRIVER: TIMEOUT no reply in %u ms (restricted %#x)\n", qmi_timeout_ms, o);
		vayu_ipa_tl("0x21 INIT_MODEM_DRIVER: TIMEOUT after %u ms", qmi_timeout_ms);
		return false;
	}
	if (ret < 0) {
		say("vayu-ipa-qmi: S2 INIT_MODEM_DRIVER: ERROR reply not decoded (%d)\n", ret);
		return false;
	}
	init_answered = true;
	init_result = resp.result.result;
	init_error = resp.result.error;
	vayu_ipa_tl("0x21 INIT_MODEM_DRIVER answered: result %u error %u after %llu ms, init pending %s%u",
	    (unsigned)resp.result.result, (unsigned)resp.result.error, now_ms() - started,
	    resp.modem_driver_init_pending_valid ? "" : "-", resp.modem_driver_init_pending);
	if (resp.result.result != 0 || resp.result.error != 0) {
		say("vayu-ipa-qmi: S2 INIT_MODEM_DRIVER: ERROR result %u error %u after %llu ms\n",
		    (unsigned)resp.result.result, (unsigned)resp.result.error, now_ms() - started);
		return false;
	}
	init_done = true;
	say("vayu-ipa-qmi: S2 INIT_MODEM_DRIVER: OK after %llu ms (restricted %#x; ctrl ep %s%u, default ep %s%u, "
	    "init pending %s%u)\n", now_ms() - started, o,
	    resp.ctrl_comm_dest_end_pt_valid ? "" : "-", resp.ctrl_comm_dest_end_pt,
	    resp.default_end_pt_valid ? "" : "-", resp.default_end_pt,
	    resp.modem_driver_init_pending_valid ? "" : "-", resp.modem_driver_init_pending);
	return true;
}

/*
 * A request the IPA service has no handler for (0x7fff). A service whose loop is running answers
 * an invalid message id with an error response at once; silence means the modem's IPA task has not
 * reached its command loop (the same probe idea as hakios.mpss.c, 24 October).
 */
static void
ipa_probe(void)
{
	struct vayu_ipa_reg_resp resp = { 0 };
	struct sockaddr_qrtr to = { .sq_family = AF_QIPCRTR, .sq_node = ipa_node, .sq_port = ipa_port };
	struct qmi_txn txn;
	uint8_t raw[96];
	int ret;

	ret = qmi_txn_init(&ipa_qmi, &txn, vayu_ipa_reg_resp_ei, &resp);
	if (ret < 0) return;
	txn.raw = raw;
	txn.raw_size = sizeof(raw);
	txn.raw_length = 0;
	ret = qmi_send_request(&ipa_qmi, &to, &txn, 0x7fff, 32, NULL, NULL);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		say("vayu-ipa-qmi: S2 PROBE 0x7fff: ERROR send %d\n", ret);
		return;
	}
	ret = hakios_qmi_txn_wait_ms(&txn, 1000);
	vayu_ipa_diag5_probe_result(ret, resp.result.result, resp.result.error);
	/*
	 * k18 printed "ERROR (nothing back ...)" here for every reply that came back: the wait
	 * returns the number of bytes decoded (hakios.qmi.h: "not negative: the bytes decoded"),
	 * which is never 0 for a reply, so the success branch could not be reached. The run's
	 * "ERROR" was therefore an answer. Say it as it is.
	 */
	if (ret > 0) {
		say("vayu-ipa-qmi: S2 PROBE 0x7fff: OK the service answered (result %u error %u, %zu bytes): "
		    "its loop runs\n", (unsigned)resp.result.result, (unsigned)resp.result.error, txn.raw_length);
	} else if (ret == -ETIMEDOUT) {
		say("vayu-ipa-qmi: S2 PROBE 0x7fff: TIMEOUT (nothing back to an unknown message id)\n");
	} else {
		say("vayu-ipa-qmi: S2 PROBE 0x7fff: ERROR reply not decoded (%d): something came back\n", ret);
		if (txn.raw_length > 0) ipa_say_hex("S2 PROBE 0x7fff", txn.raw, txn.raw_length);
	}
}

/* vayu_ipa_try bits 0 and 3: two messages addressed to the modem's IPA *service*, not to our own
 * server, each with a trivial or well-known handler:
 *   0x20 INDICATION_REGISTER — the mirror of our own handler (ipa_qmi_service.c:97-155); on vayu
 *        Linux sends it to the modem only on the APQ/MHI path (:2160, rmnet_ipa.c:1693), so the
 *        modem's service *may* not implement it: an answer is proof it dispatches, silence is not
 *        proof of the opposite.
 *   0x23 INSTALL_FILTER_RULE with no rules — the message the AP's data path always sends to the
 *        modem (ipa_qmi_service.c:696; stock tolerates filter_spec_list_len == 0: "IPACM pass
 *        zero rules to Q6"), so the modem's service does serve it. Any answer (success or an
 *        error) proves the service dispatched the request instead of sitting on it.
 * Both are 7-byte headers (all fields optional), harmless on a modem with no data session, and
 * each answer is logged with its result/error. */
static void
ipa_verify(uint16_t message, const char *name, uint32_t *state)
{
	struct vayu_ipa_reg_resp resp = { 0 };
	struct sockaddr_qrtr to = { .sq_family = AF_QIPCRTR, .sq_node = ipa_node, .sq_port = ipa_port };
	struct qmi_txn txn;
	uint64_t started;
	int ret;

	*state = 1;                    /* asked, nothing back so far */
	ret = qmi_txn_init(&ipa_qmi, &txn, vayu_ipa_reg_resp_ei, &resp);
	if (ret < 0) {
		say("vayu-ipa-qmi: S2 VERIFY %s: ERROR no transaction (%d)\n", name, ret);
		*state = 3;
		return;
	}
	started = now_ms();
	ret = qmi_send_request(&ipa_qmi, &to, &txn, message, 32, NULL, NULL);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		say("vayu-ipa-qmi: S2 VERIFY %s: ERROR send %d\n", name, ret);
		*state = 3;
		return;
	}
	ret = hakios_qmi_txn_wait_ms(&txn, 2000);
	if (ret == -ETIMEDOUT) {
		say("vayu-ipa-qmi: S2 VERIFY %s: TIMEOUT 2000 ms to node %u port %u: no answer at all\n", name,
		    ipa_node, ipa_port);
	} else if (ret < 0) {
		say("vayu-ipa-qmi: S2 VERIFY %s: ERROR reply not decoded (%d)\n", name, ret);
		*state = 3;
	} else {
		*state = 2;
		say("vayu-ipa-qmi: S2 VERIFY %s: OK after %llu ms (result %u error %u): the modem's IPA service "
		    "dispatched it\n", name, now_ms() - started, (unsigned)resp.result.result,
		    (unsigned)resp.result.error);
	}
}

static void
ipa_hello(void)
{
	if (qmi_try & VAYU_IPA_TRY_HELLO) ipa_verify(VAYU_IPA_INDICATION_REGISTER, "0x20 INDICATION_REGISTER", &probe_020);
	if (qmi_try & VAYU_IPA_TRY_FILTER) ipa_verify(VAYU_IPA_INSTALL_FILTER_RULE, "0x23 INSTALL_FILTER_RULE(empty)", &probe_023);
	say("vayu-ipa-qmi: S2 VERIFY RESULT: 0x20 %s, 0x23 %s (%s)\n",
	    (qmi_try & VAYU_IPA_TRY_HELLO) ? (probe_020 == 2 ? "answered" : "silent") : "notasked",
	    (qmi_try & VAYU_IPA_TRY_FILTER) ? (probe_023 == 2 ? "answered" : "silent") : "notasked",
	    probe_020 == 2 || probe_023 == 2 ? "the service dispatches; the silence is in 0x21 or its state" :
	    "nothing dispatched: the service or its whole task is not serving");
}

/*
 * k19, vayu_ipa_try bit 8: the SMP2P side. Read-only except for our own entry.
 *
 * Linux's AP writes its outgoing IPA entry (qcom,smp2p-map-ipa-1-out, one smem state, two bits:
 * 0 = clock response complete, 1 = clock voted -- ipa_i.h:269-271) *in answer* to the modem's
 * query on the in entry (ipa.c:8621-8626, ipa3_smp2p_modem_clk_query_isr), i.e. as an event while
 * the modem runs. vayu_pas.c:1386-1403 writes the same value 3 before MPSS starts and rings APCS
 * once, when there is no modem yet to hear it. If the modem's IPA task waits for that
 * notification after its own boot, it never gets one. The survey shows whether the modem ever
 * asked (its own item then carries an "ipa" entry); the dance gives it a fresh edge now.
 */
#define IPA_SMP2P_OURS  428
#define IPA_SMP2P_MAGIC 0x504d5324U

/* Returns how many "ipa" entries the *modem's* items carry; our own 428 is printed, never counted
 * (k19 counted it, so vayu_ipa_seq bit 1 always saw "found"). */
static unsigned
ipa_smp2p_survey(const char *when)
{
	unsigned found = 0, ours = 0;

	for (uint32_t item = 424; item <= 444; item++) {
		uint32_t size = 0, at = vayu_smem_item(1, item, &size);
		uint32_t entries;

		if (at == 0 || size < 40 || vayu_smem_word(at) != IPA_SMP2P_MAGIC) continue;
		entries = vayu_smem_word(at + 12) >> 16;
		if (entries > 16) entries = 16;
		for (uint32_t i = 0; i < entries && 40 + 20 * i <= size; i++) {
			if (vayu_smem_word(at + 20 + 20 * i) != 0x00617069) continue;   /* "ipa" */
			say("vayu-ipa-qmi: S2 SMP2P %s: item %u entry %u \"ipa\" = %#x%s\n", when, item, i,
			    vayu_smem_word(at + 36 + 20 * i), item == IPA_SMP2P_OURS ? " (ours, AP -> modem)" :
			    " (the modem's, modem -> AP)");
			if (item == IPA_SMP2P_OURS) ours++;
			else found++;
		}
	}
	if (found == 0) {
		say("vayu-ipa-qmi: S2 SMP2P %s: no modem item in 424..444 carries an \"ipa\" entry (%s)\n", when,
		    ours != 0 ? "only our own 428" : "not even our 428");
	}
	return found;
}

/* Our own "ipa" entry (item 428) to `value`; false: the item or the entry is not there. */
static bool
ipa_smp2p_write_ours(uint32_t value)
{
	uint32_t size = 0, at = vayu_smem_item(1, IPA_SMP2P_OURS, &size), entries;

	if (at == 0 || size < 40 || vayu_smem_word(at) != IPA_SMP2P_MAGIC) return false;
	entries = vayu_smem_word(at + 12) >> 16;
	if (entries > 16) entries = 16;
	for (uint32_t i = 0; i < entries && 40 + 20 * i <= size; i++) {
		if (vayu_smem_word(at + 20 + 20 * i) == 0x00617069) {
			vayu_smem_poke(at + 36 + 20 * i, value);
			return true;
		}
	}
	return false;
}

static void
ipa_smp2p_dance(void)
{
	if (!ipa_smp2p_write_ours(0)) {
		say("vayu-ipa-qmi: S2 SMP2P DANCE: ERROR our item %u carries no \"ipa\" entry\n", IPA_SMP2P_OURS);
		return;
	}
	vayu_apcs_ring(14);                    /* dt: the modem's APCS IPC bit (vayu_modem.c:136) */
	delay_for_interval(200, NSEC_PER_MSEC);
	(void)ipa_smp2p_write_ours(3);
	vayu_apcs_ring(14);
	say("vayu-ipa-qmi: S2 SMP2P DANCE: our \"ipa\" went 0 -> 3, an APCS ring at each step (answer valid + "
	    "clock on, this time while the modem runs)\n");
}

/*
 * vayu_ipa_try bit 4: one more INIT_MODEM_DRIVER, the same bytes, sent from the port published as
 * 0x31/1 (host_port) instead of the client socket's own port. The modem's IPA service then sees a
 * request from the address its own client uses as the AP's IPA service. An answer is read in
 * ipa_receive(); the wait here only keeps the thread from running on into the idle loop mute.
 */
static void
ipa_init_from_host(void)
{
	struct vayu_ipa_init_req req;
	uint8_t buffer[512];
	uint64_t waited = 0;
	int length, ret;

	if (host_port == NULL) {
		say("vayu-ipa-qmi: S2 HOST 0x21: ERROR no published port 0x31/1\n");
		return;
	}
	ipa_init_request(&req);
	memset(buffer, 0, sizeof(buffer));
	host_init_id = (uint16_t)(0x7100 + init_attempts_made);
	host_init_result = host_init_error = 0xffff;
	host_init_state = 1;
	host_init_started = now_ms();
	length = hakios_qmi_encode(QMI_REQUEST, VAYU_IPA_INIT_MODEM_DRIVER, host_init_id, vayu_ipa_init_req_ei,
	    &req, buffer, sizeof(buffer));
	if (length < 0) {
		say("vayu-ipa-qmi: S2 HOST 0x21: ERROR encode %d\n", length);
		host_init_state = 5;
		return;
	}
	say("vayu-ipa-qmi: S2 HOST 0x21: sending INIT_MODEM_DRIVER from the published port 0x31/1 to node %u "
	    "port %u: %d bytes, transaction %#x\n", ipa_node, ipa_port, length, host_init_id);
	ret = vayu_qrtr_ops.send(host_port, ipa_node, ipa_port, buffer, (size_t)length);
	if (ret != 0) {
		say("vayu-ipa-qmi: S2 HOST 0x21: ERROR send %d\n", ret);
		host_init_state = 5;
		return;
	}
	while (host_init_state == 1 && !ipa_stop && waited < qmi_timeout_ms) {
		delay_for_interval(100, NSEC_PER_MSEC);
		waited += 100;
	}
	if (host_init_state == 2 || host_init_state == 3) {
		return;                        /* the answer's line came from ipa_receive() */
	}
	host_init_state = 4;
	say("vayu-ipa-qmi: S2 HOST 0x21: TIMEOUT no reply in %llu ms to node %u port %u from the host port\n",
	    waited, ipa_node, ipa_port);
}

/* One line that repeats what the probes found (see the top of this file): it is printed after the
 * attempts, after every late INIT and every two minutes in the idle loop, so a capture that drops
 * the middle of the message buffer still shows the result later. */
static const char *
probe_name(uint32_t state, const char *asked)
{
	if (!asked[0]) return "notasked";

	switch (state) {
	case 2: return "answered";
	case 3: return "error";
	default: return "silent";
	}
}

static void
ipa_summary(const char *when)
{
	char host[48];
	char seq[48], answer[64];

	if (qmi_try == 0 && qmi_seq == 0) return;      /* the default run says nothing new */
	if (qmi_seq != 0) {
		snprintf(seq, sizeof(seq), "%s%s%s",
		    (qmi_seq & VAYU_IPA_SEQ_NEWLOOKUP) ? "newlookup" : "",
		    (qmi_seq & VAYU_IPA_SEQ_CLOCK) ? ((qmi_seq & VAYU_IPA_SEQ_NEWLOOKUP) ? "+clock" : "clock") : "",
		    (qmi_seq & VAYU_IPA_SEQ_NO_HOST) ? "+no-host" : "");
		if (init_done) {
			strlcpy(answer, "answered result 0 error 0", sizeof(answer));
		} else if (init_answered) {
			snprintf(answer, sizeof(answer), "answered result %u error %u", (unsigned)init_result,
			    (unsigned)init_error);
		} else {
			strlcpy(answer, "silent", sizeof(answer));
		}
		say("vayu-ipa-qmi: S2 SUMMARY %s: seq %s, 0x21 from the client port %s, INIT_MODEM_DRIVER %s after %u "
		    "attempt(s), IPA %s, host 0x21 disabled\n", when, seq[0] != 0 ? seq : "none", answer,
		    init_done ? "ok" : "no", init_attempts_made, vayu_ipa_ready() ? "ready" : "NOT ready");
		return;
	}
	switch (host_init_state) {
	case 2:
	case 3:
		snprintf(host, sizeof(host), "answered result %u error %u", (unsigned)host_init_result,
		    (unsigned)host_init_error);
		break;
	case 4: strlcpy(host, "silent", sizeof(host)); break;
	case 5: strlcpy(host, "error", sizeof(host)); break;
	default: strlcpy(host, (qmi_try & VAYU_IPA_TRY_HOST_INIT) ? "pending" : "notasked", sizeof(host)); break;
	}
	say("vayu-ipa-qmi: S2 SUMMARY %s: 0x20 %s, 0x23 %s, 0x21 from host 0x31/1 %s, INIT_MODEM_DRIVER %s after %u "
	    "attempt(s), IPA %s\n", when,
	    probe_name(probe_020, (qmi_try & VAYU_IPA_TRY_HELLO) ? "asked" : ""),
	    probe_name(probe_023, (qmi_try & VAYU_IPA_TRY_FILTER) ? "asked" : ""), host,
	    init_done ? "ok" : "no", init_attempts_made, vayu_ipa_ready() ? "ready" : "NOT ready");
}

/* The modem's client registers indications on our 0x31/1 first; in 115037 our INIT raced it.
 * Then up to vayu_ipa_qmi_attempts requests, each with the usual timeout. */
static void
stage_init(void)
{
	uint64_t waited;

	if ((qmi_try & VAYU_IPA_TRY_CRASH) || qmi_seq != 0) ipa_crash_item("before the first request");
	if (qmi_order) {
		/* Mainline: INIT_DRIVER is sent from the new_server callback, nothing before it. */
		say("vayu-ipa-qmi: S2 ORDER mainline: INIT_MODEM_DRIVER first (no SMP2P dance, indication wait, "
		    "probe or vayu_ipa_try requests before it; INDICATION_REGISTER %s so far)\n",
		    indication_wanted ? "seen" : "not seen");
		goto attempts;
	}
	if ((qmi_seq & VAYU_IPA_SEQ_CLOCK) && vayu_ipa_smp2p_is_mainline()) {
		(void)ipa_smp2p_survey("before the sequence");
		say("vayu-ipa-qmi: S2 SMP2P CLOCK: skipped: vayu_ipa_smp2p_mainline=1 answers the modem's query "
		    "instead of a 0 -> 3 dance\n");
	} else if (qmi_seq & VAYU_IPA_SEQ_CLOCK) {
		unsigned found = ipa_smp2p_survey("before the sequence");

		/* The k19 survey counted our own 428 entry, so the dance always ran; f5/f6 depend on that.
		 * Kept, but said as it is. */
		if (found == 0) {
			say("vayu-ipa-qmi: S2 SMP2P CLOCK: no modem \"ipa\" entry yet; the 0 -> 3 dance runs anyway "
			    "(the k19/f6 behaviour)\n");
		}
		ipa_smp2p_dance();
	} else if (qmi_try & VAYU_IPA_TRY_SMP2P) {
		ipa_smp2p_survey("before the INIT");
		if (qmi_try & VAYU_IPA_TRY_DANCE) ipa_smp2p_dance();
	}
	waited = wait_for(&indication_wanted, qmi_regwait_ms);
	say("vayu-ipa-qmi: S2 INDICATION_REGISTER: %s after %llu ms%s\n", indication_wanted ? "OK" : "TIMEOUT", waited,
	    indication_wanted ? "" : " (the INIT is still sent; see the probe)");
	ipa_probe();
	if (qmi_try & (VAYU_IPA_TRY_HELLO | VAYU_IPA_TRY_FILTER)) ipa_hello();
	if (qmi_try & VAYU_IPA_TRY_EMPTY) {
		ipa_ask("S2 EMPTY 0x21 (a header, no TLV)", VAYU_IPA_INIT_MODEM_DRIVER, NULL, NULL, 5000);
	}
	if (qmi_try & VAYU_IPA_TRY_MIN) {
		struct vayu_ipa_min_req min = { .platform_type_valid = 1,
			.platform_type = VAYU_IPA_PLATFORM_MSM_ANDROID };

		ipa_ask("S2 MIN 0x21 (only platform_type)", VAYU_IPA_INIT_MODEM_DRIVER, vayu_ipa_min_req_ei, &min, 5000);
	}
attempts:
	for (uint32_t attempt = 1; attempt <= qmi_attempts && !ipa_stop; attempt++) {
		(void)vayu_ipa_uc_look("qmi", 0);      /* the uC state at every attempt, no wait */
		init_attempts_made = attempt;
		say("vayu-ipa-qmi: S2 INIT_MODEM_DRIVER: attempt %u/%u to node %u port %u%s%s%s\n", attempt, qmi_attempts,
		    ipa_node, ipa_port, (qmi_try & VAYU_IPA_TRY_SSR) ? " (is_ssr_bootup=1)" : "",
		    (qmi_try & VAYU_IPA_TRY_PLATFORM2) ? " (platform_type=2)" : "",
		    qmi_try != 0 ? " [vayu_ipa_try]" : "");
		if (ipa_init_modem_driver()) return;
		if ((qmi_try & VAYU_IPA_TRY_CRASH) || qmi_seq != 0) {
			char when[32];

			snprintf(when, sizeof(when), "after attempt %u", attempt);
			ipa_crash_item(when);
		}
		if (attempt < qmi_attempts) delay_for_interval(1000, NSEC_PER_MSEC);
	}
	if ((qmi_try & VAYU_IPA_TRY_CRASH) || qmi_seq != 0) ipa_crash_item("after the attempts");
	/* bit 5: our 0x21 has timed out; is the service's task still there for the questions it
	 * answered before, or did the INIT take it down? */
	if ((qmi_try & VAYU_IPA_TRY_POST) && !init_done) {
		ipa_ask("S2 POST 0x21: 0x20 INDICATION_REGISTER", VAYU_IPA_INDICATION_REGISTER, NULL, NULL, 3000);
		ipa_ask("S2 POST 0x21: 0x7fff unknown id", 0x7fff, NULL, NULL, 3000);
	}
	if ((qmi_try & VAYU_IPA_TRY_SMP2P) || (qmi_seq & VAYU_IPA_SEQ_CLOCK)) ipa_smp2p_survey("after the attempts");
	if ((qmi_try & VAYU_IPA_TRY_HOST_INIT) && !init_done) {
		if (qmi_seq != 0) {
			say("vayu-ipa-qmi: S2 HOST 0x21: refused by vayu_ipa_seq (a second connection handle is "
			    "what the k18 modem asserted on)\n");
		} else {
			ipa_init_from_host();
		}
	}
	ipa_summary("after the attempts");
}

/*
 * MASTER_DRIVER_INIT_COMPLETE_IND (0x22), once INIT_MODEM_DRIVER succeeded and the modem's client
 * registered for indications (stock :132/:1621; 0x35 is not a condition). Sent from our published
 * server port, as stock sends it from the A5 server handle: the modem's client knows that address only.
 */
/* Mainline uc_ready: the modem's 0x35 answered, or the modem was told the uC is loaded already
 * (skip_uc_load=1), in which case it does not send one. */
static bool
ipa_uc_ready(void)
{
	return driver_complete_acked || qmi_skip_uc == 1;
}

/*
 * vayu_ipa_strict_uc_ready: the three facts ipa_uc_ready() folds into one, kept apart --
 *   asked:   the AP sent TLV 0x18 = 1 (skip_uc_load); a request, not a state of the uC;
 *   0x35:    the modem's MODEM_INIT_CMPLT came and was answered (driver_complete_acked);
 *   uC hw:   the uC's own INIT_COMPLETED was read from its shared area (vayu_ipa_uc_hw_ready()).
 * Only the last two can make the gate true. Used by vayu_ipa_ready() alone: the 0x22 hold of
 * vayu_ipa_ready_mainline=2 keeps ipa_uc_ready().
 */
static bool
ipa_uc_ready_strict(void)
{
	bool modem = driver_complete_acked, hw = vayu_ipa_uc_hw_ready();

	switch (qmi_strict_uc) {
	case 1: return modem;
	case 2: return hw;
	case 3: return modem && hw;
	default: return ipa_uc_ready();
	}
}

static void
ipa_uc_state_line(const char *when)
{
	say("vayu-ipa-qmi: S2 UC STATE (%s): skip_uc_load asked %s (TLV 0x18 %s), 0x35 %s, uC hardware INIT_COMPLETED %s; "
	    "vayu_ipa_strict_uc_ready=%u wants %s\n", when, qmi_skip_uc == 1 ? "yes" : "no",
	    qmi_skip_uc < 0 ? "absent" : qmi_skip_uc ? "= 1" : "= 0",
	    driver_complete_acked ? "answered" : driver_complete ? "seen, answer NOT sent" : "not seen",
	    vayu_ipa_uc_hw_ready() ? "read" : "not read", qmi_strict_uc,
	    qmi_strict_uc == 1 ? "0x35" : qmi_strict_uc == 2 ? "the uC's INIT_COMPLETED" :
	    qmi_strict_uc == 3 ? "0x35 and the uC's INIT_COMPLETED" : "the old gate");
}

static void
ipa_send_complete(void)
{
	static const uint8_t ind[14] = { 4, 0, 0, VAYU_IPA_INIT_COMPLETE_IND & 0xff, VAYU_IPA_INIT_COMPLETE_IND >> 8,
		                         7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
	int ret;

	if (!indication_wanted || !init_done || complete_sent || ipa_stop || client_port == 0 || host_port == NULL) return;
	if (qmi_ready_mainline >= 2 && !ipa_uc_ready()) {
		static bool said;

		if (!said) {
			said = true;
			say("vayu-ipa-qmi: S2 INIT_COMPLETE_IND: held until 0x35 (vayu_ipa_ready_mainline=2)\n");
			vayu_ipa_tl("0x22 INIT_COMPLETE_IND held until 0x35");
		}
		return;
	}
	ret = vayu_qrtr_ops.send(host_port, client_node, client_port, ind, sizeof(ind));
	if (ret == 0) {
		complete_sent = true;
		say("vayu-ipa-qmi: S2 INIT_COMPLETE_IND: OK sent to node %u port %u (0x35 %s)\n", client_node, client_port,
		    driver_complete ? "seen" : "not yet");
		vayu_ipa_tl("0x22 INIT_COMPLETE_IND sent (0x35 %s)", driver_complete ? "seen" : "not yet");
		vayu_ipa_tl_summary("0x22 sent");
		wan_due = true;                 /* vayu_ipa_wan_after_qmi=1: phase 2 on the IPA thread */
	} else {
		say("vayu-ipa-qmi: S2 INIT_COMPLETE_IND: ERROR send %d\n", ret);
		vayu_ipa_tl("0x22 INIT_COMPLETE_IND: send ERROR %d", ret);
	}
}

static LCK_GRP_DECLARE(ipa_flt_group, "vayu-ipa-flt");
static LCK_MTX_DECLARE(ipa_flt_lock, &ipa_flt_group);
static struct vayu_ipa_install_fltr_req_v01 ipa_flt_wire;
static struct vayu_ipa_flt_state ipa_flt_staging, ipa_flt_cache, ipa_flt_print_copy;
static struct ipa_flt_log_entry {
	bool due, ok, changed;
	int sent;
	uint32_t generation, superseded;
	size_t req_len, resp_len;
	uint8_t resp[VAYU_IPA_FLT_RESP_MAX_BYTES];
	struct vayu_ipa_flt_diag diag;
} ipa_flt_log;
/*
 * vayu_ipa_flt_req_diag=1 (default 0): decode the modem's INSTALL_FILTER_RULE (0x23) and say what
 * it asks for, without answering it and without caching anything. This is the read-only half of
 * the fail-closed question: vayu_ipa_data_filter_error() is called from the same receive path, so
 * a run that closes its data path says nothing about what the modem wanted -- the request itself
 * was never printed live. The decode happens in the callback (no printing, no MMIO) and the lines
 * are said on the IPA thread, like every other line of that path.
 */
static uint32_t qmi_filter_req_diag;
/* Owned by the request path: the receive callback fills them, the IPA thread says them. They are
 * file statics, not a copy on either thread's stack: a filter request carries up to
 * VAYU_IPA_FLT_MAX_RULES rules and the QRTR callback has no room for a second one. */
static struct vayu_ipa_flt_state ipa_flt_req_state;
static struct vayu_ipa_flt_diag ipa_flt_req_info;
static size_t ipa_flt_req_len;
static bool ipa_flt_req_ok, ipa_flt_req_due;

static void
ipa_flt_reset(void)
{
	lck_mtx_lock(&ipa_flt_lock);
	memset(&ipa_flt_cache, 0, sizeof(ipa_flt_cache));
	memset(&ipa_flt_log, 0, sizeof(ipa_flt_log));
	lck_mtx_unlock(&ipa_flt_lock);
}

bool
vayu_ipa_flt_snapshot(struct vayu_ipa_flt_state *out)
{
	bool valid;
	lck_mtx_lock(&ipa_flt_lock);
	valid = ipa_flt_cache.generation != 0;
	*out = ipa_flt_cache;
	lck_mtx_unlock(&ipa_flt_lock);
	return valid;
}

uint32_t
vayu_ipa_flt_count(uint32_t *gen)
{
	uint32_t count;
	lck_mtx_lock(&ipa_flt_lock);
	count = ipa_flt_cache.num_rules;
	if (gen) *gen = ipa_flt_cache.generation;
	lck_mtx_unlock(&ipa_flt_lock);
	return count;
}

/*
 * Read only: the request is decoded into the copy this diagnostic owns, nothing is answered and
 * nothing reaches ipa_flt_cache. ipa_flt_wire is the same scratch buffer the accept path uses, and
 * this path only runs while that one does not (vayu_ipa_filter_accept=0), so the two never share
 * it at the same time.
 */
static void
ipa_flt_req_diag(const uint8_t *m, size_t length)
{
	memset(&ipa_flt_req_state, 0, sizeof(ipa_flt_req_state));
	memset(&ipa_flt_req_info, 0, sizeof(ipa_flt_req_info));
	ipa_flt_req_ok = vayu_ipa_flt_decode_req(m, length, &ipa_flt_wire, &ipa_flt_req_state,
	    &ipa_flt_req_info);
	ipa_flt_req_len = length;
	lck_mtx_lock(&ipa_flt_lock);
	ipa_flt_req_due = true;
	lck_mtx_unlock(&ipa_flt_lock);
}

/*
 * On the IPA thread only: what the 0x23 request asked for, whatever the answer was. The decoded
 * copy is read in place -- a request that arrives while this one is being said replaces it, and a
 * mixed line is the worst that can follow.
 */
static void
ipa_flt_req_deferred(void)
{
	struct vayu_ipa_flt_diag info;
	char line[256];

	lck_mtx_lock(&ipa_flt_lock);
	if (!ipa_flt_req_due) {
		lck_mtx_unlock(&ipa_flt_lock);
		return;
	}
	ipa_flt_req_due = false;
	lck_mtx_unlock(&ipa_flt_lock);
	info = ipa_flt_req_info;
	vayu_ipa_flt_fmt_tlvs(&info, line, sizeof(line));
	if (!ipa_flt_req_ok) {
		say("vayu-ipa-qmi: 0x23 request %zu bytes: NOT decoded (%s, err %u, warn %#x) %s\n",
		    ipa_flt_req_len, info.fail_reason ? info.fail_reason : "no reason said",
		    (unsigned)info.qmi_error, info.soft_warnings, line);
		return;
	}
	say("vayu-ipa-qmi: 0x23 request %zu bytes: txn=%u kind=%s n=%u v4=%u v6=%u pipe=%u xlat=%u "
	    "fw=%u warn=%#x %s\n", ipa_flt_req_len, (unsigned)info.txn_id,
	    ipa_flt_req_state.kind == VAYU_IPA_FLT_EX2 ? "ex2" :
	    ipa_flt_req_state.kind == VAYU_IPA_FLT_EX ? "ex" : "none",
	    ipa_flt_req_state.num_rules, ipa_flt_req_state.num_v4, ipa_flt_req_state.num_v6,
	    ipa_flt_req_state.source_pipe, ipa_flt_req_state.xlat_len, ipa_flt_req_state.fw_len,
	    info.soft_warnings, line);
	for (unsigned i = 0; i < ipa_flt_req_state.num_rules; i++) {
		vayu_ipa_flt_fmt_rule(i, ipa_flt_req_state.kind, &ipa_flt_req_state.rules[i], line,
		    sizeof(line));
		say("%s\n", line);
	}
	if (ipa_flt_req_state.num_rules > VAYU_IPA_FLT_DS_MAX_Q6_RULES) {
		say("vayu-ipa-qmi: 0x23 request %u rules, more than the %u a downstream cache takes\n",
		    ipa_flt_req_state.num_rules, VAYU_IPA_FLT_DS_MAX_Q6_RULES);
	}
}

static void
ipa_handle_install_filter_rule(uint32_t node, uint32_t port, const uint8_t *m, size_t length)
{
	struct vayu_ipa_flt_diag diag;
	uint8_t answer[VAYU_IPA_FLT_RESP_MAX_BYTES];
	size_t answer_len = 0;
	uint32_t gen;
	bool changed = false;
	bool ok = vayu_ipa_flt_decode_req(m, length, &ipa_flt_wire, &ipa_flt_staging, &diag);
	int sent = 0;

	/* ds-rmnet_ipa.c:648-656 refuses >35; ds-ipa_qmi_service.c:173-177
	 * returns without sending on copy failure. Do not invent SUCCESS/FAILURE. */
	if (ok && ipa_flt_staging.num_rules > VAYU_IPA_FLT_DS_MAX_Q6_RULES) {
		ok = false;
		diag.qmi_error = QMI_ERR_NO_MEMORY_V01;
		diag.fail_reason = "downstream cache limit 35";
	}
	if (ok) {
		answer_len = vayu_ipa_flt_encode_resp(diag.txn_id, true, 0, &ipa_flt_staging, answer, sizeof(answer));
		if (!answer_len) {
			ok = false;
			diag.qmi_error = QMI_ERR_ENCODING_V01;
			diag.fail_reason = "response encoding";
		}
	}
	lck_mtx_lock(&ipa_flt_lock);
	if (ok) {
		changed = !ipa_flt_cache.generation || !vayu_ipa_flt_state_same(&ipa_flt_cache, &ipa_flt_staging);
		ipa_flt_staging.generation = ipa_flt_cache.generation + 1;
		ipa_flt_cache = ipa_flt_staging;
	}
	gen = ipa_flt_cache.generation;
	lck_mtx_unlock(&ipa_flt_lock);
	/* No synchronous logging or SRAM access before the response. */
	if (ok) sent = vayu_qrtr_ops.send(host_port, node, port, answer, answer_len);
	if (!ok || sent != 0) vayu_ipa_data_filter_error();
	lck_mtx_lock(&ipa_flt_lock);
	if (ipa_flt_log.due) {
		ipa_flt_log.superseded++;
		changed |= ipa_flt_log.changed;
	} else {
		ipa_flt_log.superseded = 0;
	}
	ipa_flt_log.ok = ok; ipa_flt_log.changed = changed;
	ipa_flt_log.generation = gen; ipa_flt_log.sent = sent;
	ipa_flt_log.req_len = length; ipa_flt_log.resp_len = answer_len;
	if (answer_len) memcpy(ipa_flt_log.resp, answer, answer_len);
	ipa_flt_log.diag = diag;
	ipa_flt_log.due = true;
	lck_mtx_unlock(&ipa_flt_lock);
	vayu_ipa_tl("0x23 INSTALL_FILTER_RULE (%zuB) gen=%u %s n=%u -> %s (%zuB, sent=%d)",
	    length, gen, ipa_flt_staging.kind == VAYU_IPA_FLT_EX2 ? "ex2" : "ex",
	    ipa_flt_staging.num_rules, ok ? "SUCCESS" : "REJECT/no reply", answer_len, sent);
}

/* Only the IPA thread owns print_copy; the QRTR callback never prints rules. */
static void
ipa_flt_deferred(void)
{
	struct ipa_flt_log_entry log;
	char line[256];

	lck_mtx_lock(&ipa_flt_lock);
	if (!ipa_flt_log.due) {
		lck_mtx_unlock(&ipa_flt_lock);
		return;
	}
	log = ipa_flt_log;
	if (log.ok) ipa_flt_print_copy = ipa_flt_cache;
	ipa_flt_log.due = false;
	lck_mtx_unlock(&ipa_flt_lock);
	if (log.ok) {
		say("vayu-ipa-qmi: 0x23 gen=%u txn=%u (%zuB): ACCEPT kind=%s n=%u v4=%u v6=%u pipe=%u xlat=%u fw=%u warn=%#x resp=%zuB sent=%d superseded=%u\n",
		    log.generation, log.diag.txn_id, log.req_len,
		    ipa_flt_print_copy.kind == VAYU_IPA_FLT_EX2 ? "ex2" : "ex", ipa_flt_print_copy.num_rules,
		    ipa_flt_print_copy.num_v4, ipa_flt_print_copy.num_v6, ipa_flt_print_copy.source_pipe,
		    ipa_flt_print_copy.xlat_len, ipa_flt_print_copy.fw_len, log.diag.soft_warnings,
		    log.resp_len, log.sent, log.superseded);
	} else {
		say("vayu-ipa-qmi: 0x23 txn=%u (%zuB): REJECT reason=%s err=%u warn=%#x NO RESPONSE (downstream); data blocked superseded=%u\n",
		    log.diag.txn_id, log.req_len, log.diag.fail_reason, log.diag.qmi_error,
		    log.diag.soft_warnings, log.superseded);
	}
	vayu_ipa_flt_fmt_tlvs(&log.diag, line, sizeof(line));
	say("%s\n", line);
	for (size_t at = 0; at < log.resp_len; at += 32) {
		size_t used = 0;
		for (size_t i = at; i < log.resp_len && i < at + 32; i++)
			used += (size_t)snprintf(line + used, sizeof(line) - used, " %02x", log.resp[i]);
		say("vayu-ipa-qmi: 0x23 resp[%03u]:%s\n", (unsigned)at, line);
	}
	if (log.ok && log.changed) {
		for (unsigned i = 0; i < ipa_flt_print_copy.num_rules; i++) {
			vayu_ipa_flt_fmt_rule(i, ipa_flt_print_copy.kind, &ipa_flt_print_copy.rules[i], line, sizeof(line));
			say("%s\n", line);
		}
	} else if (log.ok) {
		say("vayu-ipa-flt: gen=%u rules unchanged from gen=%u\n", log.generation, log.generation - 1);
	}
}

/* A TLV of a QMI message (header 7 bytes: type, transaction 2, message 2, length 2); NULL if absent or malformed. */
static const uint8_t *
ipa_qmi_tlv(const uint8_t *m, size_t length, uint8_t type, uint16_t *size)
{
	size_t end;

	if (length < 7) return NULL;
	end = 7 + (size_t)m[5] + ((size_t)m[6] << 8);
	if (end > length) return NULL;
	for (size_t at = 7; at + 3 <= end;) {
		uint16_t n = (uint16_t)(m[at + 1] | m[at + 2] << 8);

		if (n > end - at - 3) return NULL;
		if (m[at] == type) {
			*size = n;
			return m + at + 3;
		}
		at += 3 + n;
	}
	return NULL;
}

#define IPA_FLT_SPEC_EX_BYTES   173     /* ipa_filter_spec_ex_type_v01 on the wire (see the top of this file) */
#define IPA_FLT_SPEC_EX_RULE_ID 168
#define IPA_FLT_RULE_IDS_MAX    35      /* MAX_NUM_Q6_RULE, as Linux ipa3 echoes at most */

/*
 * vayu_ipa_flt_ack=1: TLV 0x11 of the INSTALL_FILTER_RULE answer (after the result TLV of `answer`, 14 bytes),
 * with the rule_id of each filter_spec_ex entry; the answer's length back. *ids: how many; *shape: 1 if TLV 0x15
 * is count + count * 173 bytes, 0 if absent, -1 if of another shape (no ids then).
 */
static size_t
ipa_filter_rule_ids(const uint8_t *m, size_t length, uint8_t *answer, size_t room, unsigned *ids, int *shape)
{
	uint16_t size = 0;
	const uint8_t *list = ipa_qmi_tlv(m, length, 0x15, &size);
	unsigned count = list != NULL && size >= 1 ? list[0] : 0, echo;
	size_t at = 14;

	*ids = 0;
	*shape = list == NULL ? 0 : size == 1 + (size_t)count * IPA_FLT_SPEC_EX_BYTES && count <= 64 ? 1 : -1;
	if (*shape == 1) {
		echo = count < IPA_FLT_RULE_IDS_MAX ? count : IPA_FLT_RULE_IDS_MAX;
		if (at + 4 + 4 * (size_t)echo <= room) {
			answer[at++] = 0x11;
			answer[at++] = (uint8_t)(1 + 4 * echo);
			answer[at++] = 0;
			answer[at++] = (uint8_t)echo;
			for (unsigned r = 0; r < echo; r++) {
				memcpy(answer + at, list + 1 + (size_t)r * IPA_FLT_SPEC_EX_BYTES + IPA_FLT_SPEC_EX_RULE_ID, 4);
				at += 4;
			}
			*ids = echo;
		}
	}
	answer[5] = (uint8_t)(at - 7);
	answer[6] = (uint8_t)((at - 7) >> 8);
	return at;
}

/*
 * vayu_ipa_dl_ex37=1 (default 0): one INSTALL_FILTER_RULE_EX, 0x0037, sent to the modem's IPA service
 * on this client's own socket -- the same handle and the same destination (ipa_node/ipa_port) that
 * INIT_MODEM_DRIVER (0x0021) goes to, never the published 0x31/1 port (vayu_ipa_try bit 4's source
 * port was the one that preceded the modem's assert in k18).
 *
 * Why this message and this shape (all from reports/r165/reference-cell166/ds-ipa_qmi_service_v01.c,
 * nothing guessed):
 *   - the vayu IPA service answers 0x23 (INSTALL_FILTER_RULE) with NOT_SUPPORTED and says "Use
 *     QMI_IPA_INSTALL_FILTER_RULE_EX_REQ_V01 instead" (that is why vayu_ipa_flt_ack exists at all);
 *   - 0x0037 carries the rules in TLV 0x10: a one-byte count, then ipa_filter_spec_ex_type_v01
 *     entries (:3335-3390 with ipa_filter_spec_ex_type_data_v01_ei :638-727);
 *   - ipa_filter_rule_type_v01 (:588-700, ipa3_filter_rule_type_data_v01_ei) is a fixed 150-byte
 *     record whose 16-bit rule_eq_bitmap says which equations follow; the reference packs every
 *     field, the two-entry arrays included, so the record has no padding on the wire;
 *   - ip_type is an enum, QMI_IPA_IP_TYPE_V4_V01 = 1, and filter_action QMI_IPA_FILTER_ACTION_ROUTING_V01
 *     = 3 (:760-790): the routing block then uses route_table_index;
 *   - the reply is 0x0037 as well: TLV 0x02 result, TLV 0x10 rule_id (count byte, then u32 ids).
 *
 * The rule itself is narrower than a wildcard on purpose: rule_eq_bitmap bit 5
 * (IPA_OFFSET_MEQ32_0, reports/r165/reference-cell174/ipahal_fltrt.c:701) with one offset_meq_32 at
 * byte 16 of the packet -- the IPv4 destination address -- masked with 0xFFFFFFFF and compared with
 * this session's own address from WDS Get Current Settings (0x002D). So the rule matches unicast
 * IPv4 destined to *this* PDN only, never another PDN the modem carries. The address is written with
 * the byte order the packet has: the WDS address is held network-order-in-a-word
 * (vayu_cell_data.c ip4_string shifts the top byte out first), so its little-endian bytes are the
 * wire bytes the hardware compares against the packet. vayu_ipa_dl_ex37_swap=1 sends the other
 * order for the run that would disprove that.
 *
 * Sent once, no retry, 2000 ms (stock QMI_SEND_REQ_TIMEOUT_MS is 5000, ds-ipa_qmi_service.c:55; this
 * one is bounded by vayu_cell_data.c's Start/settings stage). The address is never printed: the lines
 * are the request's shape and the reply's result.
 */
#define IPA_EX37_TIMEOUT_MS     2000u
#define IPA_EX37_SEND_BYTES     256u            /* the most the encoded request may take */
#define IPA_EX37_ROUTE_INDEX    8u              /* the AP's own v4 route index (v4_apps_rt_index_lo) */
#define IPA_EX37_RULE_ID        0x100u          /* 10 bits in the rule header (ipahal_fltrt_i.h:107) */

static const struct qmi_elem_info ipa_ex37_range_16_ei[] = {
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = 1, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_range_eq_16_v01, offset) },
	{ .data_type = QMI_UNSIGNED_2_BYTE, .elem_len = 1, .elem_size = 2, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_range_eq_16_v01, range_low) },
	{ .data_type = QMI_UNSIGNED_2_BYTE, .elem_len = 1, .elem_size = 2, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_range_eq_16_v01, range_high) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};
static const struct qmi_elem_info ipa_ex37_mask_eq_32_ei[] = {
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = 1, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_mask_eq_32_v01, offset) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = 4, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_mask_eq_32_v01, mask) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = 4, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_mask_eq_32_v01, value) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};
static const struct qmi_elem_info ipa_ex37_eq_16_ei[] = {
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = 1, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_eq_16_v01, offset) },
	{ .data_type = QMI_UNSIGNED_2_BYTE, .elem_len = 1, .elem_size = 2, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_eq_16_v01, value) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};
static const struct qmi_elem_info ipa_ex37_eq_32_ei[] = {
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = 1, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_eq_32_v01, offset) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = 4, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_eq_32_v01, value) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};
static const struct qmi_elem_info ipa_ex37_mask_eq_128_ei[] = {
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = 1, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_mask_eq_128_v01, offset) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 16, .elem_size = 1, .array_type = STATIC_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_mask_eq_128_v01, mask) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 16, .elem_size = 1, .array_type = STATIC_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_ipfltr_mask_eq_128_v01, value) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};
/* ipa_filter_rule_type_v01 in the IDL's own order: 150 bytes on the wire. */
static const struct qmi_elem_info ipa_ex37_rule_ei[] = {
#define IPA_EX37_RULE(t, n, o) \
	{ .data_type = (t), .elem_len = 1, .elem_size = (n), .array_type = NO_ARRAY, \
	  .tlv_type = QMI_COMMON_TLV_TYPE, .offset = offsetof(struct vayu_ipa_filter_rule_v01, o) }
	IPA_EX37_RULE(QMI_UNSIGNED_2_BYTE, 2, rule_eq_bitmap),
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, tos_or_pure_ack_present),
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, tos_or_pure_ack),
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, protocol_eq_present),
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, protocol_eq),
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, num_ihl_offset_range_16),
	{ .data_type = QMI_STRUCT, .elem_len = 2, .array_type = STATIC_ARRAY,
	  .elem_size = sizeof(struct vayu_ipa_ipfltr_range_eq_16_v01),
	  .tlv_type = QMI_COMMON_TLV_TYPE,
	  .offset = offsetof(struct vayu_ipa_filter_rule_v01, ihl_offset_range_16),
	  .ei_array = ipa_ex37_range_16_ei },
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, num_offset_meq_32),
	{ .data_type = QMI_STRUCT, .elem_len = 2, .array_type = STATIC_ARRAY,
	  .elem_size = sizeof(struct vayu_ipa_ipfltr_mask_eq_32_v01),
	  .tlv_type = QMI_COMMON_TLV_TYPE,
	  .offset = offsetof(struct vayu_ipa_filter_rule_v01, offset_meq_32),
	  .ei_array = ipa_ex37_mask_eq_32_ei },
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, tc_eq_present),
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, tc_eq),
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, flow_eq_present),
	IPA_EX37_RULE(QMI_UNSIGNED_4_BYTE, 4, flow_eq),
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, ihl_offset_eq_16_present),
	{ .data_type = QMI_STRUCT, .elem_len = 1, .array_type = NO_ARRAY,
	  .elem_size = sizeof(struct vayu_ipa_ipfltr_eq_16_v01), .tlv_type = QMI_COMMON_TLV_TYPE,
	  .offset = offsetof(struct vayu_ipa_filter_rule_v01, ihl_offset_eq_16),
	  .ei_array = ipa_ex37_eq_16_ei },
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, ihl_offset_eq_32_present),
	{ .data_type = QMI_STRUCT, .elem_len = 1, .array_type = NO_ARRAY,
	  .elem_size = sizeof(struct vayu_ipa_ipfltr_eq_32_v01), .tlv_type = QMI_COMMON_TLV_TYPE,
	  .offset = offsetof(struct vayu_ipa_filter_rule_v01, ihl_offset_eq_32),
	  .ei_array = ipa_ex37_eq_32_ei },
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, num_ihl_offset_meq_32),
	{ .data_type = QMI_STRUCT, .elem_len = 2, .array_type = STATIC_ARRAY,
	  .elem_size = sizeof(struct vayu_ipa_ipfltr_mask_eq_32_v01),
	  .tlv_type = QMI_COMMON_TLV_TYPE,
	  .offset = offsetof(struct vayu_ipa_filter_rule_v01, ihl_offset_meq_32),
	  .ei_array = ipa_ex37_mask_eq_32_ei },
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, num_offset_meq_128),
	{ .data_type = QMI_STRUCT, .elem_len = 2, .array_type = STATIC_ARRAY,
	  .elem_size = sizeof(struct vayu_ipa_ipfltr_mask_eq_128_v01),
	  .tlv_type = QMI_COMMON_TLV_TYPE,
	  .offset = offsetof(struct vayu_ipa_filter_rule_v01, offset_meq_128),
	  .ei_array = ipa_ex37_mask_eq_128_ei },
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, metadata_meq32_present),
	{ .data_type = QMI_STRUCT, .elem_len = 1, .array_type = NO_ARRAY,
	  .elem_size = sizeof(struct vayu_ipa_ipfltr_mask_eq_32_v01), .tlv_type = QMI_COMMON_TLV_TYPE,
	  .offset = offsetof(struct vayu_ipa_filter_rule_v01, metadata_meq32),
	  .ei_array = ipa_ex37_mask_eq_32_ei },
	IPA_EX37_RULE(QMI_UNSIGNED_1_BYTE, 1, ipv4_frag_eq_present),
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
#undef IPA_EX37_RULE
};
/* ipa_filter_spec_ex_type_v01: 173 bytes on the wire. */
static const struct qmi_elem_info ipa_ex37_spec_ei[] = {
	VAYU_IPA_EI(QMI_SIGNED_4_BYTE_ENUM, struct vayu_ipa_filter_spec_ex_v01, ip_type, QMI_COMMON_TLV_TYPE),
	VAYU_IPA_STRUCT(struct vayu_ipa_filter_spec_ex_v01, filter_rule, QMI_COMMON_TLV_TYPE, ipa_ex37_rule_ei),
	VAYU_IPA_EI(QMI_SIGNED_4_BYTE_ENUM, struct vayu_ipa_filter_spec_ex_v01, filter_action, QMI_COMMON_TLV_TYPE),
	VAYU_IPA_EI(QMI_UNSIGNED_1_BYTE, struct vayu_ipa_filter_spec_ex_v01, is_routing_table_index_valid, QMI_COMMON_TLV_TYPE),
	VAYU_IPA_EI(QMI_UNSIGNED_4_BYTE, struct vayu_ipa_filter_spec_ex_v01, route_table_index, QMI_COMMON_TLV_TYPE),
	VAYU_IPA_EI(QMI_UNSIGNED_1_BYTE, struct vayu_ipa_filter_spec_ex_v01, is_mux_id_valid, QMI_COMMON_TLV_TYPE),
	VAYU_IPA_EI(QMI_UNSIGNED_4_BYTE, struct vayu_ipa_filter_spec_ex_v01, mux_id, QMI_COMMON_TLV_TYPE),
	VAYU_IPA_EI(QMI_UNSIGNED_4_BYTE, struct vayu_ipa_filter_spec_ex_v01, rule_id, QMI_COMMON_TLV_TYPE),
	VAYU_IPA_EI(QMI_UNSIGNED_1_BYTE, struct vayu_ipa_filter_spec_ex_v01, is_rule_hashable, QMI_COMMON_TLV_TYPE),
	{ .data_type = QMI_EOTI },
};
/* TLV 0x10 of 0x0037: count byte, then the entries. Nothing else is put in the request. */
static const struct qmi_elem_info ipa_ex37_req_ei[] = {
	VAYU_IPA_OPT(struct vayu_ipa_install_fltr_ex_req_v01, filter_spec_ex_list_valid, 0x10),
	{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = 1, .array_type = NO_ARRAY,
	  .tlv_type = 0x10,
	  .offset = offsetof(struct vayu_ipa_install_fltr_ex_req_v01, filter_spec_ex_list_len) },
	{ .data_type = QMI_STRUCT, .elem_len = VAYU_IPA_INSTALL_FLTR_EX_MAX_RULES,
	  .elem_size = sizeof(struct vayu_ipa_filter_spec_ex_v01), .array_type = VAR_LEN_ARRAY,
	  .tlv_type = 0x10,
	  .offset = offsetof(struct vayu_ipa_install_fltr_ex_req_v01, filter_spec_ex_list),
	  .ei_array = ipa_ex37_spec_ei },
	{ .data_type = QMI_EOTI },
};
/* The reply of 0x0037: result (0x02) and the ids the modem installed (0x10). */
static const struct qmi_elem_info ipa_ex37_resp_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01),
	  .array_type = NO_ARRAY, .tlv_type = 0x02,
	  .offset = offsetof(struct vayu_ipa_install_fltr_resp_v01, resp),
	  .ei_array = qmi_response_type_v01_ei },
	VAYU_IPA_OPT(struct vayu_ipa_install_fltr_resp_v01, rule_id_valid, 0x10),
	{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = 1, .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct vayu_ipa_install_fltr_resp_v01, rule_id_len) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = VAYU_IPA_FLT_DS_MAX_Q6_RULES, .elem_size = 4,
	  .array_type = VAR_LEN_ARRAY, .tlv_type = 0x10,
	  .offset = offsetof(struct vayu_ipa_install_fltr_resp_v01, rule_id) },
	{ .data_type = QMI_EOTI },
};

static uint32_t ipa_ex37, ipa_ex37_rid = IPA_EX37_RULE_ID, ipa_ex37_hash, ipa_ex37_swap;
static bool ipa_ex37_parsed, ipa_ex37_installed;
static LCK_GRP_DECLARE(ipa_ex37_group, "vayu-ipa-ex37");
static LCK_MTX_DECLARE(ipa_ex37_lock, &ipa_ex37_group);
/* vayu_ipa_data.c: the AP's own route slot 8 and header table are in place (vayu_ipa_ap_wan_route=1). */
extern bool vayu_ipa_ap_wan_route_active(void);

static void
ipa_ex37_parse(void)
{
	uint32_t value = 0, given = 0;

	if (ipa_ex37_parsed) return;
	ipa_ex37_parsed = true;
	ipa_ex37 = 0;
	ipa_ex37_hash = 0;
	ipa_ex37_swap = 0;
	ipa_ex37_rid = IPA_EX37_RULE_ID;
	if (PE_parse_boot_argn("vayu_ipa_dl_ex37", &value, sizeof(value))) {
		if (value > 1) say("vayu-ipa-qmi: vayu_ipa_dl_ex37=%u refused (0 or 1)\n", value);
		else ipa_ex37 = value;
	}
	if (PE_parse_boot_argn("vayu_ipa_dl_ex37_rid", &given, sizeof(given))) {
		if (given > 0x3ffu) {
			say("vayu-ipa-qmi: vayu_ipa_dl_ex37_rid=%#x refused (10 bits), %#x stays\n", given,
			    (unsigned)IPA_EX37_RULE_ID);
		} else {
			ipa_ex37_rid = given;
		}
	}
	if (PE_parse_boot_argn("vayu_ipa_dl_ex37_hash", &value, sizeof(value))) {
		if (value > 1) say("vayu-ipa-qmi: vayu_ipa_dl_ex37_hash=%u refused (0 or 1)\n", value);
		else ipa_ex37_hash = value;
	}
	if (PE_parse_boot_argn("vayu_ipa_dl_ex37_swap", &value, sizeof(value))) {
		if (value > 1) say("vayu-ipa-qmi: vayu_ipa_dl_ex37_swap=%u refused (0 or 1)\n", value);
		else ipa_ex37_swap = value;
	}
	if (ipa_ex37 == 1) {
		say("vayu-ipa-qmi: vayu_ipa_dl_ex37=1 [f12b]: one IPA-QMI 0x0037 for this PDN's own IPv4 "
		    "address, rule_id %#x, hashable %u, rt_idx %u, mux %u, timeout %u ms, no retry\n",
		    (unsigned)ipa_ex37_rid, ipa_ex37_hash, IPA_EX37_ROUTE_INDEX, (unsigned)VAYU_CELL_NET_MUX,
		    IPA_EX37_TIMEOUT_MS);
		if (!vayu_ipa_ap_wan_route_active()) {
			say("vayu-ipa-qmi: [f12b] vayu_ipa_dl_ex37=1 without vayu_ipa_ap_wan_route=1: the "
			    "request is blocked and nothing will be sent (route slot 8 would lead nowhere)\n");
		}
	}
}

/*
 * One request, one wait, no retry. Called by vayu_cell_data.c after WDS Get Current Settings returned
 * the address and before the interface is brought up. The address goes into the request only.
 */
bool
vayu_ipa_qmi_install_dl_ex37(uint32_t ue_ipv4)
{
	static struct vayu_ipa_install_fltr_ex_req_v01 req;
	static struct vayu_ipa_install_fltr_resp_v01 resp;
	struct vayu_ipa_filter_spec_ex_v01 *spec;
	struct vayu_ipa_filter_rule_v01 *rule;
	struct sockaddr_qrtr to = { .sq_family = AF_QIPCRTR, .sq_node = ipa_node, .sq_port = ipa_port };
	struct qmi_txn txn;
	uint32_t address, ids;
	uint64_t started;
	int ret;

	ipa_ex37_parse();
	if (ipa_ex37 != 1) return false;
	if (ue_ipv4 == 0) {
		say("vayu-ipa-qmi: ipa-ex37: no IPv4 address; nothing is sent\n");
		return false;
	}
	if (!vayu_ipa_ap_wan_route_active()) {
		say("vayu-ipa-qmi: ipa-ex37: blocked: vayu_ipa_dl_ex37=1 needs vayu_ipa_ap_wan_route=1 "
		    "before MPSS; nothing is sent\n");
		return false;
	}
	if (ipa_port == 0) {
		say("vayu-ipa-qmi: ipa-ex37: the modem's IPA service is not known yet (%u/%u); nothing is "
		    "sent\n", ipa_node, ipa_port);
		return false;
	}
	if (ipa_ex37_installed) {
		/* One rule per session: a repeated settings round must not install a second one. The
		 * session's end clears this (vayu_ipa_qmi_remove_dl_ex37). */
		say("vayu-ipa-qmi: ipa-ex37: the rule of this session is already installed; not sent "
		    "again\n");
		return true;
	}
	address = ue_ipv4;
	if (ipa_ex37_swap == 1) {
		address = (ue_ipv4 >> 24) | ((ue_ipv4 >> 8) & 0xff00u) | ((ue_ipv4 << 8) & 0xff0000u) |
		    (ue_ipv4 << 24);
	}
	memset(&req, 0, sizeof(req));
	req.filter_spec_ex_list_valid = 1;
	req.filter_spec_ex_list_len = 1;
	spec = &req.filter_spec_ex_list[0];
	spec->ip_type = VAYU_IPA_IP_TYPE_V4_V01;
	spec->filter_action = VAYU_IPA_FILTER_ACTION_ROUTING_V01;
	spec->is_routing_table_index_valid = 1;
	spec->route_table_index = IPA_EX37_ROUTE_INDEX;
	spec->is_mux_id_valid = 1;
	spec->mux_id = VAYU_CELL_NET_MUX;              /* the mux WDS Bind Mux chose (VAYU_CELL_DATA_MUX) */
	spec->rule_id = ipa_ex37_rid;
	spec->is_rule_hashable = (uint8_t)(ipa_ex37_hash != 0);
	rule = &spec->filter_rule;
	rule->rule_eq_bitmap = (uint16_t)(1u << VAYU_IPA_RULE_EQ_OFFSET_MEQ32_0);
	rule->num_offset_meq_32 = 1;
	rule->offset_meq_32[0].offset = VAYU_IPA_RULE_DST_IPV4_OFFSET;
	rule->offset_meq_32[0].mask = 0xffffffffu;
	rule->offset_meq_32[0].value = address;
	say("vayu-ipa-qmi: ipa-ex37: send qmi=%#06x sock=client ip_type=v4 act=%u rt_idx=%u mux=%u "
	    "hashable=%u eq_dst_ue_ip=1 eq_offset=%u mask=%#x rid=%#x timeout_ms=%u\n",
	    VAYU_IPA_INSTALL_FILTER_RULE_EX, VAYU_IPA_FILTER_ACTION_ROUTING_V01, IPA_EX37_ROUTE_INDEX,
	    (unsigned)VAYU_CELL_NET_MUX, ipa_ex37_hash, VAYU_IPA_RULE_DST_IPV4_OFFSET, 0xffffffffu,
	    (unsigned)ipa_ex37_rid, IPA_EX37_TIMEOUT_MS);
	lck_mtx_lock(&ipa_ex37_lock);
	memset(&resp, 0, sizeof(resp));
	ret = qmi_txn_init(&ipa_qmi, &txn, ipa_ex37_resp_ei, &resp);
	if (ret < 0) {
		lck_mtx_unlock(&ipa_ex37_lock);
		say("vayu-ipa-qmi: ipa-ex37: ERROR no transaction (%d); nothing is sent\n", ret);
		return false;
	}
	started = now_ms();
	ret = qmi_send_request(&ipa_qmi, &to, &txn, VAYU_IPA_INSTALL_FILTER_RULE_EX, IPA_EX37_SEND_BYTES,
	    ipa_ex37_req_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		lck_mtx_unlock(&ipa_ex37_lock);
		say("vayu-ipa-qmi: ipa-ex37: ERROR send %d; no retry\n", ret);
		return false;
	}
	ret = hakios_qmi_txn_wait_ms(&txn, IPA_EX37_TIMEOUT_MS);
	lck_mtx_unlock(&ipa_ex37_lock);
	if (ret == -ETIMEDOUT) {
		say("vayu-ipa-qmi: ipa-ex37: TIMEOUT no reply in %u ms to node %u port %u; no retry\n",
		    IPA_EX37_TIMEOUT_MS, ipa_node, ipa_port);
		return false;
	}
	ids = resp.rule_id_valid ? resp.rule_id_len : 0;
	say("vayu-ipa-qmi: ipa-ex37: resp ret=%d result=%u error=%u handles_cnt=%u status_0=%u "
	    "rule_id=%#x elapsed_ms=%llu\n", ret, (unsigned)resp.resp.result, (unsigned)resp.resp.error,
	    ids, ids != 0 ? resp.rule_id[0] : 0, ids != 0 ? resp.rule_id[0] : (unsigned)ipa_ex37_rid,
	    now_ms() - started);
	if (ret < 0) {
		say("vayu-ipa-qmi: ipa-ex37: the reply was not decoded (%d); the rule is not in use\n", ret);
		return false;
	}
	ipa_ex37_installed = resp.resp.result == QMI_RESULT_SUCCESS_V01 && resp.resp.error == QMI_ERR_NONE_V01;
	if (!ipa_ex37_installed)
		say("vayu-ipa-qmi: ipa-ex37: the modem refused the rule (result %u error %u %s); the "
		    "downlink stays as it was\n", (unsigned)resp.resp.result, (unsigned)resp.resp.error,
		    ipa_error_name(resp.resp.error));
	else
		say("vayu-ipa-qmi: ipa-ex37: installed into route table %u (AP slot 8): the modem's DL "
		    "filter should now point this PDN's unicast IPv4 at EP%u\n",
		    IPA_EX37_ROUTE_INDEX, 11u);
	return ipa_ex37_installed;
}

/*
 * The session that asked for the rule has ended. Nothing is sent: the vayu IPA 4.1 service has no
 * REMOVE_FILTER_RULE(_EX) message (ds-ipa_qmi_service_v01.h: 0x0038 is ENABLE_PER_CLIENT_STATS), and
 * a made-up id is exactly the kind of packet that asserted the modem in k18. Downstream removes a
 * client's rules when the router tears its data path down (ipa3_qmi_filter_remove_rules(), reached
 * from the PDN teardown), which is what happens here.
 */
void
vayu_ipa_qmi_remove_dl_ex37(const char *reason)
{
	ipa_ex37_parse();
	if (ipa_ex37 != 1 || !ipa_ex37_installed) return;
	ipa_ex37_installed = false;
	say("vayu-ipa-qmi: ipa-ex37: remove after %s: nothing is sent -- the vayu IPA 4.1 IDL has no "
	    "REMOVE_FILTER_RULE_EX (0x0038 is ENABLE_PER_CLIENT_STATS); the rule goes with the PDN "
	    "session the modem has just torn down\n", reason != NULL ? reason : "the session end");
}

static void
ipa_receive(void *context __unused, uint32_t node, uint32_t from_port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t result = 0xffff, error = 0xffff, message;

	if (length < 7 || node != ipa_node) return;
	message = (uint16_t)(m[3] | m[4] << 8);
	(void)ipa_result(m, length, &result, &error);
	if (m[0] == QMI_RESPONSE && message == VAYU_IPA_INIT_MODEM_DRIVER && host_init_state == 1 &&
	    (uint16_t)(m[1] | m[2] << 8) == host_init_id) {
		host_init_result = result;
		host_init_error = error;
		host_init_state = result == 0 ? 2 : 3;
		say("vayu-ipa-qmi: S2 HOST 0x21: the modem answered after %llu ms (result %u error %u): its IPA "
		    "service dispatched the request from port 0x31/1\n", now_ms() - host_init_started,
		    (unsigned)result, (unsigned)error);
		return;
	}
	if (m[0] == 0) {
		if (qmi_filter_accept && message == VAYU_IPA_INSTALL_FILTER_RULE) {
			ipa_handle_install_filter_rule(node, from_port, m, length);
			return;
		}
		/* Read only, and only while the accept path above is off: the answer below (and with it
		 * the fail-closed decision) stays exactly what it was without this flag. */
		if (qmi_filter_req_diag && message == VAYU_IPA_INSTALL_FILTER_RULE) {
			ipa_flt_req_diag(m, length);
		}
		/* A request on our published host port. Answer with the same transaction id.
		 * The legacy filter-ack diagnostic below has no cache. The opt-in native
		 * emb-pipe model above caches rules without programming modem-owned EP2. */
		bool filter_ack = qmi_filter_ack && message == VAYU_IPA_INSTALL_FILTER_RULE;
		bool vendor_ack = filter_ack || (qmi_vendor_acks &&
		    (message == VAYU_IPA_CONFIG_REQ || message == VAYU_IPA_FILTER_INSTALLED_NOTIF));
		bool supported = message == VAYU_IPA_INDICATION_REGISTER ||
		    message == VAYU_IPA_DRIVER_INIT_COMPLETE || vendor_ack;
		uint16_t result = supported ? 0 : 1;
		uint16_t error = supported ? 0 : QMI_ERR_NOT_SUPPORTED_V01;
		uint8_t answer[14 + 4 + 4 * IPA_FLT_RULE_IDS_MAX] = { 2, m[1], m[2], m[3], m[4], 7, 0, 2, 4, 0,
		    (uint8_t)result, (uint8_t)(result >> 8), (uint8_t)error, (uint8_t)(error >> 8) };
		size_t answer_length = 14;
		unsigned ids = 0;
		int shape = 0;
		int sent;

		if (filter_ack) {
			answer_length = ipa_filter_rule_ids(m, length, answer, sizeof(answer), &ids, &shape);
		}
		if (!supported) vayu_ipa_data_filter_error();
		sent = vayu_qrtr_ops.send(host_port, node, from_port, answer, answer_length);
		vayu_ipa_tl("modem request %#x %s (%zu bytes) answered %s%s", message,
		    message == VAYU_IPA_INDICATION_REGISTER ? "INDICATION_REGISTER" :
		    message == VAYU_IPA_DRIVER_INIT_COMPLETE ? "MODEM_INIT_CMPLT" :
		    message == VAYU_IPA_INSTALL_FILTER_RULE ? "INSTALL_FILTER_RULE" :
		    message == VAYU_IPA_FILTER_INSTALLED_NOTIF ? "FILTER_INSTALLED_NOTIF" :
		    message == VAYU_IPA_CONFIG_REQ ? "CONFIG_REQ" : "", length,
		    supported ? "SUCCESS" : "NOT_SUPPORTED", sent == 0 ? "" : " (answer NOT sent)");
		if (sent != 0) {
			say("vayu-ipa-qmi: answer to modem request %#x: ERROR send %d\n", message, sent);
		} else if (message == VAYU_IPA_DRIVER_INIT_COMPLETE) {
			driver_complete_acked = true;
		}
		if (!supported) {
			say("vayu-ipa-qmi: modem request %#x (%zu bytes) answered NOT_SUPPORTED (nothing was changed)\n",
			    message, length);
		} else if (filter_ack) {
			say("vayu-ipa-qmi: modem request %#x INSTALL_FILTER_RULE (%zu bytes) answered SUCCESS as Linux ipa3 "
			    "does, nothing programmed: %u rule id(s) echoed (TLV 0x15 %s)%s\n", message, length, ids,
			    shape == 1 ? "count + 173-byte filter_spec_ex entries" : shape == 0 ? "absent" :
			    "of another shape: no ids", sent == 0 ? "" : ", but the answer was NOT sent");
		} else if (vendor_ack) {
			say("vayu-ipa-qmi: modem request %#x %s (%zu bytes) answered SUCCESS as vayu-r-oss does (%s)%s\n",
			    message, message == VAYU_IPA_CONFIG_REQ ? "CONFIG_REQ" : "FILTER_INSTALLED_NOTIF", length,
			    message == VAYU_IPA_CONFIG_REQ ? "GSI transport: nothing to apply" : "a notification only",
			    sent == 0 ? "" : ", but the answer was NOT sent");
		}
		if (vendor_ack) {
			for (size_t at = 0; at < length && at < 96; at += 24) {
				ipa_say_hex(message == VAYU_IPA_CONFIG_REQ ? "S2 CONFIG_REQ 0x27" :
				    message == VAYU_IPA_INSTALL_FILTER_RULE ? "S2 INSTALL_FILTER_RULE 0x23" : "S2 FILTER_NOTIF 0x24",
				    m + at, length - at < 24 ? length - at : 24);
			}
		}
	} else {
		say("vayu-ipa-qmi: modem message %#x type %u on the host port: result %u error %u\n", message, m[0],
		    result, error);
	}
	switch (message) {
	case VAYU_IPA_INDICATION_REGISTER:
		client_node = node;
		client_port = from_port;
		indication_wanted = true;
		say("vayu-ipa-qmi: S2 INDICATION_REGISTER: OK from node %u port %u (answered success)\n", node, from_port);
		ipa_send_complete();
		break;
	case VAYU_IPA_DRIVER_INIT_COMPLETE:
		driver_complete = true;
		say("vayu-ipa-qmi: S2 MODEM_INIT_CMPLT(0x35): OK from node %u port %u, status TLV %s (answered success%s)\n",
		    node, from_port, length >= 11 && m[7] == 0x01 ? (m[10] ? "1" : "0") : "absent",
		    driver_complete_acked ? "" : ", the answer was NOT sent");
		ipa_send_complete();            /* vayu_ipa_ready_mainline=2 held it for this */
		break;
	default:
		break;
	}
}

#include "vayu_ipa_modem_stats.inc"

static int
ipa_new_server(struct qmi_handle *qmi __unused, struct qmi_service *service)
{
	int ret;

	if (service->instance != VAYU_IPA_MODEM_INSTANCE) return -1;
	ret = hakios_qmi_connect(qmi->sock, service->node, service->port);
	if (ret != 0) return ret;
	ipa_node = service->node;
	ipa_port = service->port;
	ipa_version = service->version;
	ipa_modem_there = true;
	return 0;
}

static void
ipa_del_server(struct qmi_handle *qmi __unused, struct qmi_service *service)
{
	if (ipa_node == service->node && ipa_port == service->port) {
		ipa_modem_there = false;
		if (modem_stats == 1) modem_stats_epoch++;
		if (qmi_filter_accept) ipa_flt_reset();
		indication_wanted = init_done = complete_sent = driver_complete = driver_complete_acked = false;
		say("vayu-ipa-qmi: modem IPA service went away\n");
	}
}

static const struct qmi_ops ipa_qmi_ops = {
	.new_server = ipa_new_server,
	.del_server = ipa_del_server,
};

static int
wds_new_server(struct qmi_handle *qmi, struct qmi_service *service)
{
	if (wds_there) return -1;
	if (hakios_qmi_connect(qmi->sock, service->node, service->port) != 0) return -1;
	wds_node = service->node;
	wds_port = service->port;
	wds_version = service->version;
	wds_there = true;
	return 0;
}

static void
wds_del_server(struct qmi_handle *qmi __unused, struct qmi_service *service)
{
	if (wds_node == service->node && wds_port == service->port) wds_there = false;
}

static const struct qmi_ops wds_qmi_ops = {
	.new_server = wds_new_server,
	.del_server = wds_del_server,
};

/* S1: our own outbound "ipa" entry (428) must read 3, the pre-set answer (with vayu_ipa_smp2p_mainline=1
 * it only has to exist: it is 0 until the modem asks); the modem's inbound one (435) is logged as it is
 * and decides nothing: it is the modem's clock query, absent until its IPA driver makes it. */
static void
stage_smp2p(void)
{
	bool ours_found = false, theirs_found = false, mainline = vayu_ipa_smp2p_is_mainline();
	uint32_t ours = 0, theirs = 0;
	uint64_t waited = 0;

	for (;;) {
		vayu_ipa_smp2p_read(&ours_found, &ours, &theirs_found, &theirs);
		if ((ours_found && (mainline || (ours & 3) == 3)) || ipa_stop || waited >= 5000) break;
		delay_for_interval(100, NSEC_PER_MSEC);
		waited += 100;
	}
	say("vayu-ipa-qmi: S1 SMP2P: %s ours (428, AP -> modem) \"ipa\" %s%#x, the modem's (435, its clock query) "
	    "\"ipa\" %s%#x, firmware %s (%llu ms)\n",
	    ours_found && (mainline || (ours & 3) == 3) ? "OK" : "ERROR", ours_found ? "" : "absent ", ours,
	    theirs_found ? "" : "absent ", theirs, vayu_ipa_firmware_ready() ? "ready" : "NOT READY", waited);
}

/* S3: WDS answers a read-only question once IPA is initialised. */
static void
stage_wds(void)
{
	struct vayu_ipa_wds_status_resp resp = { 0 };
	struct sockaddr_qrtr to;
	struct qmi_txn txn;
	uint64_t waited;
	int ret;

	ret = qmi_handle_init(&wds_qmi, 1024, &wds_qmi_ops, NULL);
	if (ret < 0) {
		say("vayu-ipa-qmi: S3 WDS LOOKUP: ERROR qmi_handle_init %d\n", ret);
		return;
	}
	wds_qmi_up = true;
	if (qmi_trace) hakios_qmi_trace(&wds_qmi, true);
	ret = qmi_add_lookup(&wds_qmi, VAYU_IPA_WDS_SERVICE, 1, 0);
	if (ret < 0) {
		say("vayu-ipa-qmi: S3 WDS LOOKUP: ERROR qmi_add_lookup %d\n", ret);
		return;
	}
	waited = wait_for(&wds_there, 20000);
	if (!wds_there) {
		say("vayu-ipa-qmi: S3 WDS LOOKUP: TIMEOUT service 0x01 not seen in %llu ms\n", waited);
		return;
	}
	say("vayu-ipa-qmi: S3 WDS LOOKUP: OK node %u port %u version %u\n", wds_node, wds_port, wds_version);
	to = (struct sockaddr_qrtr){ .sq_family = AF_QIPCRTR, .sq_node = wds_node, .sq_port = wds_port };
	ret = qmi_txn_init(&wds_qmi, &txn, vayu_ipa_wds_status_resp_ei, &resp);
	if (ret < 0) {
		say("vayu-ipa-qmi: S3 WDS GET_PKT_SRVC_STATUS: ERROR no transaction %d\n", ret);
		return;
	}
	ret = qmi_send_request(&wds_qmi, &to, &txn, VAYU_IPA_WDS_GET_PKT_SRVC_STATUS, 64, NULL, NULL);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		say("vayu-ipa-qmi: S3 WDS GET_PKT_SRVC_STATUS: ERROR send %d\n", ret);
		return;
	}
	ret = hakios_qmi_txn_wait_ms(&txn, 5000);
	if (ret == -ETIMEDOUT) {
		say("vayu-ipa-qmi: S3 WDS GET_PKT_SRVC_STATUS: TIMEOUT 5000 ms\n");
	} else if (ret < 0) {
		say("vayu-ipa-qmi: S3 WDS GET_PKT_SRVC_STATUS: ERROR reply not decoded (%d)\n", ret);
	} else if (resp.result.result != 0 || resp.result.error != 0) {
		say("vayu-ipa-qmi: S3 WDS GET_PKT_SRVC_STATUS: ERROR result %u error %u\n",
		    (unsigned)resp.result.result, (unsigned)resp.result.error);
	} else {
		say("vayu-ipa-qmi: S3 WDS GET_PKT_SRVC_STATUS: OK connection status %u (1 disconnected, 2 connected)\n",
		    resp.status);
	}
}

/* On the IPA thread only: what ipa_receive() and ipa_send_complete() left for it. */
static void
ipa_deferred(void)
{
	if (qmi_filter_accept) ipa_flt_deferred();
	if (qmi_filter_req_diag && !qmi_filter_accept) ipa_flt_req_deferred();
	vayu_cell_probe_dl4_check();
	vayu_ipa_flt_diag_poll();
	vayu_ipa_tx_diag_deferred();
	vayu_cell_boundary_deferred();
	vayu_ipa_dl_observe_deferred();
	vayu_ipa_status_deferred();
	if (qmi_counter_notify && !counter_notified && init_done && driver_complete_acked) {
		counter_notified = true;
		(void)vayu_ipa_uc_counter_notify("after INIT_MODEM_DRIVER and 0x35");
	}
	if (wan_due) {
		wan_due = false;
		(void)vayu_ipa_data_start_wan(driver_complete ? "0x22 sent, 0x35 seen" : "0x22 sent, no 0x35 yet");
	}
}

static void
ipa_thread(void *arg, wait_result_t wr __unused)
{
	uint32_t stage = (uint32_t)(uintptr_t)arg;
	uint64_t waited;
	int ret;

	stage_smp2p();
	if (qmi_order && stage >= 2) {
		/* Mainline ipa_qmi_setup(): qmi_add_server() before the client's qmi_add_lookup(). */
		if (!vayu_ipa_firmware_ready()) {
			say("vayu-ipa-qmi: S2 PUBLISH 0x31/1: ERROR IPA firmware/SMP2P not ready; no INIT_MODEM_DRIVER\n");
			goto out;
		}
		host_port = vayu_qrtr_ops.open(ipa_receive, NULL, NULL);
		ret = host_port == NULL ? -ENOMEM :
		    vayu_qrtr_publish(host_port, VAYU_IPA_QMI_SERVICE, VAYU_IPA_QMI_INSTANCE, VAYU_IPA_QMI_INSTANCE);
		if (ret != 0) {
			say("vayu-ipa-qmi: S2 PUBLISH 0x31/1: ERROR %d\n", ret);
			goto out;
		}
		say("vayu-ipa-qmi: S2 PUBLISH 0x31/1: OK, before the client lookup (vayu_ipa_qmi_order=1)\n");
		vayu_ipa_tl("our IPA 0x31/1 published (before the lookup)");
	}
	ret = qmi_handle_init(&ipa_qmi, 4096, &ipa_qmi_ops, NULL);
	if (ret < 0) {
		say("vayu-ipa-qmi: S1 LOOKUP 0x31/2: ERROR qmi_handle_init %d\n", ret);
		goto out;
	}
	ipa_qmi_up = true;
	if (qmi_trace) hakios_qmi_trace(&ipa_qmi, true);
	ret = qmi_add_lookup(&ipa_qmi, VAYU_IPA_QMI_SERVICE, VAYU_IPA_QMI_INSTANCE, VAYU_IPA_MODEM_INSTANCE);
	if (ret < 0) {
		say("vayu-ipa-qmi: S1 LOOKUP 0x31/2: ERROR qmi_add_lookup %d\n", ret);
		goto out;
	}
	waited = wait_for(&ipa_modem_there, qmi_wait_ms);
	if (!ipa_modem_there) {
		say("vayu-ipa-qmi: S1 LOOKUP 0x31/2: TIMEOUT not announced in %llu ms\n", waited);
		goto out;
	}
	say("vayu-ipa-qmi: S1 LOOKUP 0x31/2: OK node %u port %u version %u after %llu ms\n", ipa_node, ipa_port,
	    ipa_version, waited);
	vayu_ipa_tl("the modem's IPA 0x31/2 found (node %u port %u)", ipa_node, ipa_port);
	if ((qmi_seq & VAYU_IPA_SEQ_NEWLOOKUP) && !qmi_order) {
		/*
		 * A second NEW_LOOKUP, now that the service is known to be up: the first one (sent when
		 * the lookup was registered) may have reached the modem's name service before its IPA
		 * service registered, and a name service that does not remember lookups would then have
		 * nobody to connect. This one names the live service/instance from the client port.
		 */
		ret = qmi_add_lookup(&ipa_qmi, VAYU_IPA_QMI_SERVICE, VAYU_IPA_QMI_INSTANCE, VAYU_IPA_MODEM_INSTANCE);
		say("vayu-ipa-qmi: S1 NEW_LOOKUP after the service: %s\n", ret == 0 ? "sent" : "ERROR");
	}
	if (stage < 2) goto idle;
	if (qmi_order) goto published;

	if (!vayu_ipa_firmware_ready()) {
		say("vayu-ipa-qmi: S2 PUBLISH 0x31/1: ERROR IPA firmware/SMP2P not ready; no INIT_MODEM_DRIVER\n");
		goto out;
	}
	host_port = vayu_qrtr_ops.open(ipa_receive, NULL, NULL);
	ret = host_port == NULL ? -ENOMEM :
	    vayu_qrtr_publish(host_port, VAYU_IPA_QMI_SERVICE, VAYU_IPA_QMI_INSTANCE, VAYU_IPA_QMI_INSTANCE);
	if (ret != 0) {
		say("vayu-ipa-qmi: S2 PUBLISH 0x31/1: ERROR %d\n", ret);
		goto out;
	}
	say("vayu-ipa-qmi: S2 PUBLISH 0x31/1: OK\n");
	vayu_ipa_tl("our IPA 0x31/1 published");
published:
	stage_init();
	if (!init_done) {
		say("vayu-ipa-qmi: S2 handshake stopped; WDS Start remains blocked\n");
		goto idle;
	}
	ipa_send_complete();
	(void)wait_for(&driver_complete, 10000);
	ipa_send_complete();                    /* a late INDICATION_REGISTER, or 0x22 held for 0x35 */
	ipa_summary("after the attempts");
	say("vayu-ipa-qmi: S2 RESULT: %s (INIT_MODEM_DRIVER %s, INDICATION_REGISTER %s, INIT_COMPLETE %s, 0x35 %s%s; "
	    "ready gate %s)\n",
	    vayu_ipa_ready() ? "OK IPA READY" : "ERROR not ready", init_done ? "ok" : "no",
	    indication_wanted ? "ok" : "no", complete_sent ? "sent" : "NOT SENT", driver_complete ? "ok" : "TIMEOUT",
	    driver_complete && !driver_complete_acked ? " (answer not sent)" : "",
	    qmi_ready_mainline == 0 ? "vendor: INIT + INIT_COMPLETE" :
	    qmi_skip_uc == 1 ? "mainline: uC said loaded (skip_uc_load=1), no 0x35 expected" : "mainline: + 0x35");
	if (qmi_strict_uc != 0) ipa_uc_state_line("after the attempts");
	ipa_deferred();
	if (stage >= 3 && !ipa_stop) stage_wds();
	if (stage >= 4) {
		say("vayu-ipa-qmi: S4 WDS START: %s (vayu_cell_data=1 drives it)\n",
		    vayu_ipa_ready() ? "allowed" : "ERROR blocked: IPA handshake not complete");
	}
idle:
	{
		/* A late answer is still useful: the uC/modem may only become ready later in the boot.
		 * Four more requests, one every 30 s; never more (this is an init message, not WDS Start). */
		uint64_t next = now_ms() + 30000;
		uint64_t next_summary = now_ms() + 120000;
		uint32_t late = 0;

		while (!ipa_stop) {
			if (!init_done && stage >= 2 && ipa_modem_there && late < 4 && now_ms() >= next) {
				late++;
				init_attempts_made++;
				next = now_ms() + 30000;
				say("vayu-ipa-qmi: S2 LATE INIT %u/4: asking again\n", late);
				if (ipa_init_modem_driver()) {
					ipa_send_complete();
					say("vayu-ipa-qmi: S2 LATE INIT %u/4: OK; the handshake completed late\n", late);
				}
				if ((qmi_try & VAYU_IPA_TRY_SMP2P) || (qmi_seq & VAYU_IPA_SEQ_CLOCK)) {
					ipa_smp2p_survey("after a late INIT");
				}
				if ((qmi_try & VAYU_IPA_TRY_CRASH) || qmi_seq != 0) ipa_crash_item("after a late INIT");
				ipa_summary("after a late INIT");
			}
			if (now_ms() >= next_summary) {
				next_summary = now_ms() + 120000;
				ipa_summary("heartbeat");    /* nothing when vayu_ipa_try is absent */
			}
			ipa_deferred();
			if (modem_stats == 1) mstats_service();
			delay_for_interval(100, NSEC_PER_MSEC);
		}
	}
out:
	if (wds_qmi_up) {
		qmi_handle_release(&wds_qmi);
		wds_qmi_up = false;
	}
	if (ipa_qmi_up) {
		qmi_handle_release(&ipa_qmi);
		ipa_qmi_up = false;
	}
	ipa_running = false;
	say("vayu-ipa-qmi: thread done\n");
	thread_terminate(current_thread());
}

bool
vayu_ipa_ready(void)
{
	/* vayu_ipa_ready_mainline: mainline ipa_qmi_ready() also needs uc_ready, the 0x35 the modem sends
	 * once it has loaded the IPA uC. */
	bool handshake = vayu_ipa_firmware_ready() && init_done && complete_sent;

	if (qmi_strict_uc != 0) {
		static uint64_t said_ms;
		static bool opened;
		bool uc = ipa_uc_ready_strict();

		if (handshake && !uc && (said_ms == 0 || now_ms() - said_ms > 30000)) {
			said_ms = now_ms();
			ipa_uc_state_line("WDS held");
		} else if (handshake && uc && !opened) {
			opened = true;
			ipa_uc_state_line("gate open");
			vayu_ipa_tl("uC gate open (vayu_ipa_strict_uc_ready=%u)", qmi_strict_uc);
		}
		return handshake && uc;
	}
	return handshake && (qmi_ready_mainline == 0 || ipa_uc_ready());
}

/* The modem's DRIVER_INIT_COMPLETE (0x35) was answered: its IPA driver init is no longer pending. */
bool
vayu_ipa_modem_init_complete(void)
{
	return driver_complete_acked;
}

bool
vayu_ipa_pending(void)
{
	return ipa_started && !vayu_ipa_ready();
}

void
vayu_ipa_modem_endpoints(uint32_t *to_modem, uint32_t *from_modem)
{
	*to_modem = 2;
	*from_modem = 11;
}

void
vayu_ipa_start(struct vayu_qrtr *q)
{
	thread_t thread;
	uint32_t enabled = 0, stage;

	if (!PE_parse_boot_argn("vayu_ipa", &enabled, sizeof(enabled)) || enabled != 1) {
		if (enabled != 0) say("vayu-ipa: vayu_ipa=%u refused: only 1 enables the IPA path\n", enabled);
		return;
	}
	if (ipa_started) return;
	stage = vayu_ipa_qmi_stage();
	PE_parse_boot_argn("vayu_ipa_modem_stats", &modem_stats, sizeof(modem_stats));
	if (modem_stats > 1) modem_stats = 0;
	PE_parse_boot_argn("vayu_ipa_qmi_wait", &qmi_wait_ms, sizeof(qmi_wait_ms));
	PE_parse_boot_argn("vayu_ipa_qmi_timeout", &qmi_timeout_ms, sizeof(qmi_timeout_ms));
	PE_parse_boot_argn("vayu_ipa_qmi_regwait", &qmi_regwait_ms, sizeof(qmi_regwait_ms));
	PE_parse_boot_argn("vayu_ipa_qmi_attempts", &qmi_attempts, sizeof(qmi_attempts));
	if (qmi_timeout_ms < 1000 || qmi_timeout_ms > 60000) qmi_timeout_ms = 30000;
	if (qmi_regwait_ms > 30000) qmi_regwait_ms = 30000;
	if (qmi_attempts < 1 || qmi_attempts > 5) qmi_attempts = 3;
	{
		uint32_t trace = 0;

		qmi_trace = PE_parse_boot_argn("vayu_qmi_trace", &trace, sizeof(trace)) && trace == 1;
	}
	PE_parse_boot_argn("vayu_ipa_ready_mainline", &qmi_ready_mainline, sizeof(qmi_ready_mainline));
	PE_parse_boot_argn("vayu_ipa_qmi_order", &qmi_order, sizeof(qmi_order));
	PE_parse_boot_argn("vayu_ipa_qmi_dump", &qmi_dump, sizeof(qmi_dump));
	PE_parse_boot_argn("vayu_ipa_init_diag", &qmi_init_diag, sizeof(qmi_init_diag));
	PE_parse_boot_argn("vayu_ipa_qmi_vendor_acks", &qmi_vendor_acks, sizeof(qmi_vendor_acks));
	if (qmi_vendor_acks > 1) qmi_vendor_acks = 0;
	PE_parse_boot_argn("vayu_ipa_flt_ack", &qmi_filter_ack, sizeof(qmi_filter_ack));
	if (qmi_filter_ack > 1) qmi_filter_ack = 0;
	PE_parse_boot_argn("vayu_ipa_filter_accept", &qmi_filter_accept, sizeof(qmi_filter_accept));
	if (qmi_filter_accept > 1) qmi_filter_accept = 0;
	PE_parse_boot_argn("vayu_ipa_flt_req_diag", &qmi_filter_req_diag, sizeof(qmi_filter_req_diag));
	if (qmi_filter_req_diag > 1) qmi_filter_req_diag = 0;
	if (qmi_filter_req_diag) {
		say("vayu-ipa-qmi: vayu_ipa_flt_req_diag=1: the modem's 0x23 request is decoded and said; "
		    "it is not answered and nothing is cached%s\n",
		    qmi_filter_accept ? " (vayu_ipa_filter_accept=1 owns the request: this flag is idle)" : "");
	}
	if (qmi_filter_accept) {
		ipa_flt_reset();
		say("vayu-ipa-qmi: vayu_ipa_filter_accept=1 [cell23-v2]: decode+cache+SUCCESS (emb-pipe modem-owned, ex2 no-0x11, downstream max 35)\n");
		if (qmi_filter_ack) say("vayu-ipa-qmi: filter_accept overrides temporary vayu_ipa_flt_ack=1\n");
		if (!qmi_vendor_acks) say("vayu-ipa-qmi: WARNING vendor_acks=0: 0x27 CONFIG_REQ still NOT_SUPPORTED\n");
	}
	PE_parse_boot_argn("vayu_ipa_uc_counter_notify", &qmi_counter_notify, sizeof(qmi_counter_notify));
	if (qmi_counter_notify > 1) qmi_counter_notify = 0;
	if (qmi_counter_notify) {
		say("vayu-ipa-qmi: vayu_ipa_uc_counter_notify=1: uC DEBUG_GET_INFO once INIT_MODEM_DRIVER is answered and "
		    "0x35 has come (stock ipa3_uc_map_cntr_reg_notify, IPA 4.1)\n");
	}
	PE_parse_boot_argn("vayu_ipa_strict_uc_ready", &qmi_strict_uc, sizeof(qmi_strict_uc));
	if (qmi_strict_uc > 3) qmi_strict_uc = 0;
	if (qmi_strict_uc != 0) {
		say("vayu-ipa-qmi: vayu_ipa_strict_uc_ready=%u: vayu_ipa_ready() (and so WDS Start) wants %s; "
		    "skip_uc_load=1 alone never counts%s\n", qmi_strict_uc,
		    qmi_strict_uc == 1 ? "the modem's 0x35" : qmi_strict_uc == 2 ? "the uC's own INIT_COMPLETED" :
		    "0x35 and the uC's INIT_COMPLETED",
		    qmi_strict_uc >= 2 ? " (read only with vayu_ipa_uc_watch=1 while vayu_ipa_uc_skip=1)" : "");
	}
	if (qmi_filter_ack) {
		say("vayu-ipa-qmi: vayu_ipa_flt_ack=1: the modem's INSTALL_FILTER_RULE (0x23) answered SUCCESS with its rule "
		    "ids echoed; the rules are not programmed\n");
	}
	if (qmi_ready_mainline > 2) qmi_ready_mainline = 0;
	if (qmi_order > 1) qmi_order = 0;
	if (qmi_dump > 1) qmi_dump = 0;
	{
		uint32_t skip = 0;

		qmi_skip_uc = PE_parse_boot_argn("vayu_ipa_skip_uc_load", &skip, sizeof(skip)) && skip <= 1 ? (int32_t)skip : -1;
	}
	if (qmi_ready_mainline | qmi_order | qmi_dump | qmi_vendor_acks || qmi_skip_uc >= 0) {
		say("vayu-ipa-qmi: a11: ready_mainline %u (%s), skip_uc_load %s, qmi_order %u (%s), qmi_dump %u, "
		    "vendor_acks %u\n",
		    qmi_ready_mainline, qmi_ready_mainline == 2 ? "+0x35, 0x22 after 0x35" :
		    qmi_ready_mainline == 1 ? "+0x35" : "vendor gate",
		    qmi_skip_uc < 0 ? "TLV 0x18 absent" : qmi_skip_uc ? "TLV 0x18 = 1" : "TLV 0x18 = 0",
		    qmi_order, qmi_order ? "server first, INIT first" : "old", qmi_dump, qmi_vendor_acks);
	}
	if (PE_parse_boot_argn("vayu_ipa_try", &qmi_try, sizeof(qmi_try)) && qmi_try != 0) {
		say("vayu-ipa-qmi: vayu_ipa_try=%#x: extra probes/variants on (0x20 hello %s, 0x23 filter %s, "
		    "INIT is_ssr_bootup %s, platform_type %s, 0x21 from host 0x31/1 %s, post-0x21 %s, "
		    "empty 0x21 %s, min 0x21 %s, smp2p survey %s, smp2p dance %s, crash421 %s)\n", qmi_try,
		    (qmi_try & VAYU_IPA_TRY_HELLO) ? "on" : "off", (qmi_try & VAYU_IPA_TRY_FILTER) ? "on" : "off",
		    (qmi_try & VAYU_IPA_TRY_SSR) ? "1" : "absent",
		    (qmi_try & VAYU_IPA_TRY_PLATFORM2) ? "2" : "3",
		    (qmi_try & VAYU_IPA_TRY_HOST_INIT) ? "on" : "off",
		    (qmi_try & VAYU_IPA_TRY_POST) ? "on" : "off",
		    (qmi_try & VAYU_IPA_TRY_EMPTY) ? "on" : "off",
		    (qmi_try & VAYU_IPA_TRY_MIN) ? "on" : "off",
		    (qmi_try & VAYU_IPA_TRY_SMP2P) ? "on" : "off",
		    (qmi_try & VAYU_IPA_TRY_DANCE) ? "on" : "off",
		    (qmi_try & VAYU_IPA_TRY_CRASH) ? "on" : "off");
	}
	if (PE_parse_boot_argn("vayu_ipa_seq", &qmi_seq, sizeof(qmi_seq)) && qmi_seq != 0) {
		bool host_was = (qmi_try & VAYU_IPA_TRY_HOST_INIT) != 0;

		/*
		 * The sequence never sends 0x21 from the published 0x31/1 port: the k18 host-port send
		 * is the request that preceded the modem's ipa_qmi_server.c:559 handle assert. Clear the
		 * bit even when the job still carries it, so the old experiment cannot come back by
		 * accident.
		 */
		qmi_try &= ~VAYU_IPA_TRY_HOST_INIT;
		if ((qmi_seq & VAYU_IPA_SEQ_NEWLOOKUP) && !qmi_order) {
			vayu_qrtr_lookup_announce(VAYU_IPA_QMI_SERVICE);
		}
		say("vayu-ipa-qmi: vayu_ipa_seq=%#x: clean 0x21 sequence (NEW_LOOKUP %s, SMP2P clock %s, "
		    "host 0x21 forbidden%s)\n", qmi_seq,
		    (qmi_seq & VAYU_IPA_SEQ_NEWLOOKUP) ? "on" : "off",
		    (qmi_seq & VAYU_IPA_SEQ_CLOCK) ? "on" : "off",
		    host_was ? "; bit 0x10 was set and is ignored" : "");
	}
	say("vayu-ipa-qmi: vayu_ipa_qmi=%u wait %u ms, INIT_MODEM_DRIVER timeout %u ms in %u attempt(s), "
	    "indication wait %u ms\n", stage, qmi_wait_ms, qmi_timeout_ms, qmi_attempts, qmi_regwait_ms);
	if (stage == 0) return;
	if (q == NULL) {
		say("vayu-ipa-qmi: S1 SMP2P: ERROR no QRTR transport\n");
		return;
	}
	ipa_started = true;
	ipa_running = true;
	ipa_stop = false;
	if (kernel_thread_start(ipa_thread, (void *)(uintptr_t)stage, &thread) != KERN_SUCCESS) {
		say("vayu-ipa-qmi: S1 SMP2P: ERROR no thread\n");
		ipa_running = false;
		return;
	}
	thread_deallocate(thread);
}

void
vayu_ipa_stop(void)
{
	if (!ipa_started) return;
	ipa_stop = true;
	/* A pending INIT_MODEM_DRIVER wait is not interruptible: give it its whole timeout. */
	for (uint32_t waited = 0; waited < qmi_timeout_ms + 12000 && ipa_running; waited += 20) {
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	if (host_port != NULL) {
		vayu_qrtr_ops.close(host_port);
		host_port = NULL;
	}
	init_done = complete_sent = indication_wanted = driver_complete = driver_complete_acked = false;
	ipa_modem_there = wds_there = false;
	ipa_started = false;
	say("vayu-ipa: stopped\n");
}
