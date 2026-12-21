/*
 * The modem of the POCO X3 Pro (vayu, SM8150-AC): a probe. Nothing here is touched unless
 * boot-arg vayu_modem=N asks for it (N >= 1).
 *
 * Wi-Fi's firmware service (QMI WLFW, service 0x45) runs on the modem processor (MPSS), so the
 * first Wi-Fi step is: load the modem image exactly as vayu_audio.c loads the audio DSP, start
 * it, open GLINK's IPCRTR channel, and print the QRTR services the modem announces. This is a
 * probe: with no boot-arg but vayu_modem, no QMI request is sent, no QRTR service of ours is
 * announced, no rmtfs or tftp server is run, and nothing is written to any storage. Everything
 * that was started is taken down at the end.
 *
 * Facts (the stock live device tree firmware/vayu/dt/recovery-live.dtb, decompiled; the numbers
 * are lines of that .dts):
 *
 *   - qcom,mss@4080000 (:7071-7097): qcom,pas-id = <4>, qcom,smem-id = <0x1a5> (421),
 *     qcom,firmware-name = "modem"; vdd_cx and vdd_mss both <0x181 100000> (0x181 =
 *     RPMH_REGULATOR_LEVEL_TURBO = 384 + offset 1, vendor
 *     include/dt-bindings/regulator/qcom,rpmh-regulator.h:32); vdd_mss is pm8150_s1_level =
 *     RPMh's "mss.lvl" (vendor sm8150-regulator.dtsi:36-40), vdd_cx is "cx.lvl" (:639).
 *   - Memory: stock modem_region@8e000000, size 0x9600000 (the bring-up notes
 *     §1 and its addendum: modem.mdt's loadable range is exactly 0x8e000000..0x97600000).
 *   - qcom,smp2p-modem@1799000c (VAYU_MODEM_PHASE0.md addendum): qcom,smem = <435 428> (theirs,
 *     ours), remote-pid 1, APCS IPC bit 14, SPI 451.
 *   - qcom,glink / modem (:7872-7903): remote-pid 1, mboxes = <&apcs 12>, SPI 449; the channel
 *     "IPCRTR" with qcom,intents = <0x800 5 0x2000 3 0x4400 2>; it may also open "DS",
 *     "glink_ssr" and "fastrpcglink-apps-dsp" (nothing here answers them; vayu_pas.c logs them
 *     in `others`).
 *   - Linux's qcom_q6v5_pas.c:1336-1351 (mpss_resource_init): load_state name "modem",
 *     crash_reason_smem 421, pas_id 4.
 *   - WLFW = QMI service 0x45 (the bring-up notes); the tftp server the modem
 *     may look for is QRTR service 4096 (same doc, W5 tqftpserv.c:965); rmtfs is QMI service 14
 *     (VAYU_MODEM_PHASE0.md §3).
 *
 * Boot-args (nothing at all unless vayu_modem is at least 1):
 *
 *   vayu_modem=N      0: nothing; 1: read and survey; 2: load and start; 3: also GLINK and QRTR
 *   vayu_modem_wait=S how long vayu_pas_start watches for "ready" (default 15)
 *   vayu_modem_listen=S  QRTR listening time (default 20, at most 86400; see vayu_modem_keep)
 *   vayu_modem_secs=S  kept up after step 2 when the level is 2 (default 2, at most 60)
 *   vayu_modem_cx=1    RPMh's "cx.lvl" raised with "mss.lvl" while it boots, and left there
 *   vayu_modem_rails=0 no RPMh vote at all (default 1: "mss.lvl" only, given back at the stop)
 *   vayu_pause=MS      before each first-time write (default 2200, given to vayu_pas_set_pause)
 *   vayu_wifi=N  (bsd/dev/vayu_wifi.c) our pd-mapper + tftp (1), and the WLFW probe (2)
 *   vayu_rmtfs=N (bsd/dev/vayu_rmtfs.c) the EFS service the modem asks for: 1 publishes it and logs
 *                the requests, 2 serves modemst1/modemst2/fsc/fsg from RAM (writes never reach storage)
 *   vayu_cell=N  (bsd/dev/vayu_cell.c) SIM/network over QMI, read-only by default: 1 one round,
 *                2 a round every vayu_cell_poll s; /dev/vayu-cell holds the record (see sys/vayu_cell.h)
 *   vayu_modem_chan=1  also open back "glink_ssr" and "SSM_RTR_MODEM_APPS" (the modem opened both in run 012936)
 *                      and log what it sends on them; nothing is sent there
 *   vayu_modem_gsi=1   also open back "DS", "DATA1".."DATA4" and "DATA11" -- the GSI pipes the modem's
 *                      IPA opens right after it has read wlanmdsp.mbn (run 2026-10-27 110918, log
 *                      448420-448425, where they were left unanswered). The first 16 messages in
 *                      total, 24 bytes each, are logged; no GSI protocol is spoken, nothing is sent
 *                      beyond the GLINK open/ack and the intents
 *   vayu_modem_keep_wifi=1  after THE MODEM SAYS FATAL, leave vayu-wifi's driver, CE rings and QRTR
 *                      transport attached instead of stopping them in step_link()'s cleanup. The WLAN
 *                      data path is host<->WLAN; only its firmware service (WLFW, 0x45) lives on MPSS.
 *                      Pair it with vayu_wifi_smp2p_abort=0, or vayu-wifi's own SMP2P poll still ends
 *                      the station. Default 0: the old behaviour, everything is taken down.
 *   vayu_modem_fw_wait=S  how long step 2 waits for fw/modem.mdt to be readable (default 0: no wait, as before;
 *                     at most 600). With fw_part=1 it is in the phone's own "modem" partition as soon as the
 *                     storage is up; with fw_var=1 in /private/var/hakios/fw once init has mounted it
 *                     (bsd/dev/hakios.image.c). After telegdyd/ios-vayu, branch vayu-dev, vayu_modem.c
 *                     (vayu_modem_fw_wait; there the default was 300).
 *   vayu_modem_delay=S  wait S s more before the modem is loaded (default 0, at most 600): with the firmware
 *                     always on the flash nothing has to be put there for a start, so this is the window in
 *                     which the computer can still send "recovery" to the command port (usbnet_cmd=1) if a
 *                     start of the modem took the phone down the boot before
 *   vayu_modem_keep=1  step 3 listens until the modem says FATAL (or the kernel goes back to the loader),
 *                     not vayu_modem_listen s: the modem, Wi-Fi, rmtfs and the cellular clients stay up.
 *                     Without it the end of vayu_modem_listen (at most 86400 s, 24 h) takes all of them down
 *                     -- the "24-hour timer". vayu_modem_listen is then only how long vayu_wifi waits for WLFW.
 *   vayu_modem_ssr=N   after the modem says FATAL in step 3, take it down and start it again, at most N times
 *                     (default 0: never, as before; at most 10) -- what Linux's remoteproc recovery does
 *                     (rproc_trigger_recovery: stop, i.e. PAS shutdown, then the same start). The clients of
 *                     step 3 (rmtfs, IPA, cell, SMS, voice, GNSS, Wi-Fi) are stopped and started again with it;
 *                     vayu_modem_keep_wifi is not obeyed for a FATAL that is followed by a restart.
 *   vayu_modem_ssr_wait=S  between the shutdown and the new start (default 10, 1..300)
 *   vayu_modem27_clients=1  step 3 also starts the integrated clients that are on this tree, after rmtfs and
 *                      qmux, each at its own flag: ipa (vayu_ipa=1 with vayu_cell27=1, bsd/dev/vayu_ipa*.c),
 *                      cell (vayu_cell27=1, bsd/dev/vayu_cell.c), sms (vayu_sms=N, bsd/dev/vayu_sms.c), voice
 *                      (vayu_call=N, bsd/dev/vayu_voice.c) and wifi (vayu_wifi27=1 or the radio domain's
 *                      vayu_radio27=1, bsd/dev/vayu_wifi.c).
 *                      Default 0: refused -- step 3 serves only rmtfs and qmux, as before, and one line says so.
 * After a FATAL, vayu_smem_census() lists the shared memory's items (its crash text was not in item 421).
 *
 * What it does NOT do: it runs no rmtfs server and no EFS of its own, it sends no QMI request
 * itself (not even WLFW's), it announces no QRTR service of ours, it writes nothing to any
 * storage, and it builds no GLINK message here at all. The servers and clients are other files,
 * each behind its own boot-arg: with vayu_wifi>=1 bsd/dev/vayu_wifi.c announces services of ours
 * (the pd-mapper and the tftp server, both read-only), and with vayu_wifi=2 it asks WLFW; with
 * vayu_rmtfs>=1 bsd/dev/vayu_rmtfs.c serves those partitions from RAM; with vayu_cell>=1
 * bsd/dev/vayu_cell.c asks UIM and NAS and leaves a record in /dev/vayu-cell. The default
 * (vayu_modem=3 alone) still sends no request at all.
 *
 * What may be seen:
 *   (a) TrustZone refuses at INIT_IMAGE or AUTH_AND_RESET (vayu_pas.c prints its code and answer);
 *   (b) it comes up and the QRTR services it announces are listed (WLFW 0x45 among them is what
 *       Wi-Fi's next step needs);
 *   (c) it comes up, then says FATAL within seconds because nobody serves rmtfs -- an INFERENCE
 *       from VAYU_MODEM_PHASE0.md §3, where every Linux setup runs rmtfs; the crash text then
 *       comes from SMEM item 421.
 *
 * The payload: the modem image is 33 files, 77.5 MB (about 38 MB compressed in the small image),
 * read from fw/ by vayu_pas.c (modem.mdt and modem.bNN) -- too big for a flashed boot image's 63 MB
 * payload, so a flash boot reads them from the phone's "modem" partition (fw_part=1) or
 * /private/var/hakios/fw (fw_var=1): bsd/dev/hakios.image.c.
 *
 * PORTED TO xnu-12377 by i27-18, with vayu27=1 vayu_modem27=1 (VAYU_HOOK at its end; without vayu_modem27 nothing
 * below is reached). Three things differ from the 8796 line, none of them in the steps above:
 *   - the image is read from the root's /fw only: xnu-12377 has no small image, no firmware partitions reader and
 *     no /private/var copy, so fw_part, fw_var and the small image have nothing to read. vayu_modem_fw_wait still
 *     waits for /fw/modem.mdt to appear (the root may still be switching).
 *   - the clients of step 3: the IPA (vayu_ipa*.c), SIM and network (vayu_cell.c), SMS (vayu_sms.c), voice
 *     (vayu_voice.c) and Wi-Fi (vayu_wifi.c) are in this tree and are wired here with vayu_modem27_clients=1
 *     (default 0), each at its own flag, through vayu_modem27_register() (sys/vayu_modem.h); GNSS is not one of
 *     them, it is a VAYU_HOOK of its own (bsd/dev/vayu_gnss.c:1288). Without vayu_modem27_clients step 3 has this
 *     file's own rmtfs and qmux to hand the router to, and says so once. The steps and their arguments are
 *     unchanged; the "-1" of an absent client is not printed.
 *   - bsd/dev/hakios.mpss.c (the 8796 line's redwood driver) is started from here too, and only with modem=1: its
 *     addresses are the POCO X5 Pro's, not this phone's (see its own header).
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_cell.h>              /* vayu_cell_start/stop: a step-3 client (vayu_cell27=1) */
#include <sys/vayu_cell27.h>            /* vayu_cell27_on() */
#include <sys/vayu_ipa.h>               /* vayu_ipa_start/stop: a step-3 client (vayu_ipa=1) */
#include <sys/vayu_loader.h>            /* loader_log_putc(), loader_quiesce_register() */
#include <sys/vayu_modem.h>
#include <sys/vayu_fw_part.h>
#include <sys/vayu_pas.h>
#include <sys/vayu_qmux.h>
#include <sys/vayu_rmtfs.h>
#include <sys/vayu_sms.h>               /* vayu_sms_start/stop: a step-3 client (vayu_sms=N) */
#include <sys/vayu_wifi.h>              /* vayu_wifi_start/stop: a step-3 client (vayu_wifi27=1) */
#include <sys/vayu_wifi27.h>            /* vayu_wifi27_enabled() */

extern kern_return_t thread_terminate(thread_t thread);
extern void hakios_mpss_init(void);     /* bsd/dev/hakios.mpss.c: the 8796 line's redwood driver (modem=1) */
/* bsd/dev/vayu_voice.c: sys/vayu_voice.h has the arguments (vayu_call=N) and no entry point of its own. */
extern int vayu_voice_start(struct vayu_qrtr *q);
extern void vayu_voice_stop(void);

static uint32_t level, wait_s = 15, listen_s = 20, secs = 2;
static uint32_t fw_wait_s, delay_s, keep, ssr, ssr_wait_s = 10;     /* see the top of this file */
/*
 * vayu_modem_keep_wifi=1: when the modem says FATAL, leave the WLAN driver running instead of
 * stopping it in step_link()'s cleanup. Run 062247: the modem's IPA QMI server asserted (the
 * 0x21 INIT_MODEM_DRIVER sent from the published host port, vayu_ipa_try bit 4) and its death
 * took Wi-Fi with it: it is MPSS that serves WLFW (0x45), and the crash also set the SMP2P
 * "wlan" early-crash-ind bit that vayu_wifi aborts on. The Wi-Fi data path is host<->WLAN and
 * does not need the modem once the firmware is loaded, so with this argument the driver, its
 * CE rings and the QRTR transport are left attached and the station can stay joined. Use it
 * together with vayu_wifi_smp2p_abort=0, otherwise vayu-wifi's own poll still ends the station.
 */
static uint32_t keep_wifi;
static uint32_t clients_on;             /* vayu_modem27_clients (default 0): wire the integrated step-3 clients */
static bool glink_prepared;             /* its items were made: vayu_glink_down() on the way out */
static volatile bool quiesced;          /* the kernel is on its way back to the loader: nothing is started again */

/* Every line to the loader's log as well: what is done to the modem should be known even if the kernel dies. */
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
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {        /* (not on the way out: loader_return runs with interrupts off) */
		printf("%s", line);
	}
	return length;
}

/* ---- the clients of step 3 that live in other files (sys/vayu_modem.h) ---------------------------------- */

#define VAYU_MODEM27_CLIENTS    8

static const struct vayu_modem27_client *clients[VAYU_MODEM27_CLIENTS];
static unsigned clients_count;

void
vayu_modem27_register(const struct vayu_modem27_client *client)
{
	if (client == NULL) {
		return;
	}
	if (clients_count == VAYU_MODEM27_CLIENTS) {
		say("vayu-modem: no place for the client \"%s\" (%u are registered)\n", client->name, clients_count);
		return;
	}
	clients[clients_count++] = client;
}

/* Before the image is loaded: what must exist first (the IPA's memory, the WLAN's rails). */
static void
clients_prepare(void)
{
	for (unsigned i = 0; i < clients_count; i++) {
		if (clients[i]->prepare != NULL && !clients[i]->prepare()) {
			say("vayu-modem: 2: %s is not ready; the steps go on without it\n", clients[i]->name);
		}
	}
}

static void
clients_pre_modem(void)
{
	for (unsigned i = 0; i < clients_count; i++) {
		if (clients[i]->pre_modem != NULL) {
			clients[i]->pre_modem();
		}
	}
}

/* After it is up (and after each start again): a client's own probe of what it drives. */
static void
clients_probe(void)
{
	for (unsigned i = 0; i < clients_count; i++) {
		int answered;

		if (clients[i]->probe == NULL) {
			continue;
		}
		answered = clients[i]->probe();
		if (answered >= 0) {
			say("vayu-modem: 2: %s after the modem: %s\n", clients[i]->name, answered ? "UP" : "not up");
		}
	}
}

/* GLINK is up and the router is ours: every client gets the router, in the order it registered. */
static void
clients_start(struct vayu_qrtr *qrtr, uint32_t listen_s)
{
	for (unsigned i = 0; i < clients_count; i++) {
		if (clients[i]->start != NULL) {
			clients[i]->start(qrtr, listen_s);
		}
	}
	if (clients_count == 0) {
		say("vayu-modem: 3: no client registered: only rmtfs and qmux are served (the IPA, SIM, SMS, voice, GNSS "
		    "and Wi-Fi clients come with their own ports)\n");
	}
}

/*
 * The way out, in the same order. leave_running: the processor said FATAL and vayu_modem_keep_wifi=1 asked for what
 * does not need it to be left up (the 8796 line's WLAN driver, its rings and its transport).
 */
static void
clients_stop(bool leave_running)
{
	for (unsigned i = clients_count; i-- > 0;) {
		if (clients[i]->stop != NULL) {
			clients[i]->stop(leave_running);
		}
	}
}

/* ---- the integrated clients of step 3, wired when vayu_modem27_clients=1 (default 0) -------------------
 * The 8796 line started these straight from step_link (cell176 bsd/dev/vayu_modem.c:354-360). On this base
 * each is a port of its own behind its own boot-arg, so they are registered here once and step 3 hands the
 * router to them (clients_start) after rmtfs and qmux. Each wrapper checks the client's own flag first, so the
 * log says plainly what was skipped, and its own started flag, so a client is never started twice in one round
 * (an SSR restart stops them first, vayu_modem_ssr, and they start again with the modem).
 */
static bool ipa_client_started, cell_client_started, sms_client_started, voice_client_started, wifi_client_started;

static bool
client_ipa_wanted(void)
{
	uint32_t enabled = 0;

	if (!vayu_cell27_on()) {                /* the cellular domain's own switch (sys/vayu_cell27.h) */
		return false;
	}
	(void)enabled;
	/* F43_06_MODEM_IPA_UMBRELLA: vayu_cell27_data=1 implies vayu_ipa=1 (explicit =0 overrides) */
	return vayu_arg_eq1_or("vayu_ipa", vayu_cell27_data_on());
}

static bool
client_ipa_prepare(void)
{
	if (!client_ipa_wanted()) {
		if (vayu_cell27_on()) {
			say("vayu-modem: 2: ipa prepare skipped (vayu_ipa=0; pass vayu_ipa=1 for IPA)\n");
		}
		return true;
	}
	vayu_ipa_prepare();
	return true;
}

static int
client_ipa_probe(void)
{
	if (!client_ipa_wanted()) {
		return -1;
	}
	return vayu_ipa_modem_probe();
}

static void
client_ipa_start(struct vayu_qrtr *qrtr, uint32_t listen_s)
{
	(void)listen_s;
	if (ipa_client_started) {
		say("vayu-modem: 3: ipa: already started\n");
		return;
	}
	if (!client_ipa_wanted()) {
		say("vayu-modem: 3: ipa off (wants vayu_ipa=1 with vayu_cell27=1): not started\n");
		return;
	}
	vayu_ipa_start(qrtr);
	ipa_client_started = true;
}

static void
client_ipa_stop(bool leave_running)
{
	(void)leave_running;
	if (!ipa_client_started) {
		return;
	}
	vayu_ipa_stop();
	ipa_client_started = false;
}

static void
client_ipa_prepare_stop(void)
{
	if (!client_ipa_wanted()) {
		return;
	}
	vayu_ipa_prepare_stop();
}

static void
client_cell_start(struct vayu_qrtr *qrtr, uint32_t listen_s)
{
	(void)listen_s;
	if (cell_client_started) {
		say("vayu-modem: 3: cell: already started\n");
		return;
	}
	if (!vayu_cell27_on()) {
		say("vayu-modem: 3: cell off (vayu_cell27=0): not started\n");
		return;
	}
	vayu_cell_start(qrtr);          /* keeps its own vayu_cell=N / vayu_cell_lte / vayu_wds */
	cell_client_started = true;
}

static void
client_cell_stop(bool leave_running)
{
	(void)leave_running;
	if (!cell_client_started) {
		return;
	}
	vayu_cell_stop();
	cell_client_started = false;
}

static void
client_wifi_start(struct vayu_qrtr *qrtr, uint32_t listen_s)
{
	if (wifi_client_started) {
		say("vayu-modem: 3: wifi: already started\n");
		return;
	}
	if (!vayu_wifi27_enabled()) {
		say("vayu-modem: 3: wifi off (vayu_wifi27=0, vayu_radio27=0): not started\n");
		return;
	}
	vayu_wifi_start(qrtr, listen_s);        /* keeps its own vayu_wifi=N */
	wifi_client_started = true;
}

static void
client_wifi_stop(bool leave_running)
{
	if (!wifi_client_started) {
		return;
	}
	if (leave_running) {            /* vayu_modem_keep_wifi=1: the WLAN, its CE rings and the transport stay */
		return;
	}
	vayu_wifi_stop();
	wifi_client_started = false;
}

/* vayu_sms=N (sys/vayu_sms.h): the WMS client, its inbox and /dev/vayu-sms. */
static void
client_sms_start(struct vayu_qrtr *qrtr, uint32_t listen_s)
{
	uint32_t wanted = 0;
	int error;

	(void)listen_s;
	if (sms_client_started) {
		say("vayu-modem: 3: sms: already started\n");
		return;
	}
	if (!vayu_cell27_on()) {
		say("vayu-modem: 3: sms off (vayu_cell27=0): not started\n");
		return;
	}
	if (!PE_parse_boot_argn("vayu_sms", &wanted, sizeof(wanted)) || wanted == 0) {
		say("vayu-modem: 3: sms off (vayu_sms=0): not started\n");
		return;
	}
	error = vayu_sms_start(qrtr);
	if (error != 0) {
		say("vayu-modem: 3: sms: not started (error %d)\n", error);
		return;
	}
	sms_client_started = true;
}

static void
client_sms_stop(bool leave_running)
{
	(void)leave_running;
	if (!sms_client_started) {
		return;
	}
	vayu_sms_stop();
	sms_client_started = false;
}

/* vayu_call=N (bsd/dev/vayu_voice.c): the VOICE client and /dev/vayu-voice. */
static void
client_voice_start(struct vayu_qrtr *qrtr, uint32_t listen_s)
{
	uint32_t wanted = 0;
	int error;

	(void)listen_s;
	if (voice_client_started) {
		say("vayu-modem: 3: voice: already started\n");
		return;
	}
	if (!vayu_cell27_on()) {
		say("vayu-modem: 3: voice off (vayu_cell27=0): not started\n");
		return;
	}
	if (!PE_parse_boot_argn("vayu_call", &wanted, sizeof(wanted)) || wanted == 0) {
		say("vayu-modem: 3: voice off (vayu_call=0): not started\n");
		return;
	}
	error = vayu_voice_start(qrtr);
	if (error != 0) {
		say("vayu-modem: 3: voice: not started (error %d)\n", error);
		return;
	}
	voice_client_started = true;
}

static void
client_voice_stop(bool leave_running)
{
	(void)leave_running;
	if (!voice_client_started) {
		return;
	}
	vayu_voice_stop();
	voice_client_started = false;
}

static const struct vayu_modem27_client client_ipa = {
	.name = "ipa",
	.prepare = client_ipa_prepare,
	.probe = client_ipa_probe,
	.start = client_ipa_start,
	.stop = client_ipa_stop,
	.prepare_stop = client_ipa_prepare_stop,
};
static const struct vayu_modem27_client client_cell = {
	.name = "cell", .start = client_cell_start, .stop = client_cell_stop,
};
static const struct vayu_modem27_client client_sms = {
	.name = "sms", .start = client_sms_start, .stop = client_sms_stop,
};
static const struct vayu_modem27_client client_voice = {
	.name = "voice", .start = client_voice_start, .stop = client_voice_stop,
};
static const struct vayu_modem27_client client_wifi = {
	.name = "wifi", .start = client_wifi_start, .stop = client_wifi_stop,
};

static bool clients_wired;

/* Once, from vayu_modem_init(): the 8796 line's own order of step 3 (cell176:354-360: ipa, cell, sms, voice, wifi). */
static void
clients_wire_integrated(void)
{
	if (clients_wired) {
		return;
	}
	clients_wired = true;
	vayu_modem27_register(&client_ipa);
	vayu_modem27_register(&client_cell);
	vayu_modem27_register(&client_sms);
	vayu_modem27_register(&client_voice);
	vayu_modem27_register(&client_wifi);
	say("vayu-modem: vayu_modem27_clients=1: step 3 starts the integrated clients at their own flags "
	    "(ipa: vayu_ipa=1 vayu_cell27=1; cell: vayu_cell27=1; sms: vayu_sms=N; voice: vayu_call=N; "
	    "wifi: vayu_wifi27=1)\n");
}

/*
 * dt: qcom,mss@4080000 (recovery-live.dts:7071-7097): qcom,pas-id = <4>, qcom,smem-id = <0x1a5>
 * (421), qcom,firmware-name = "modem". Linux's qcom_q6v5_pas.c:1336-1351 (mpss_resource_init)
 * says the same: load_state name "modem", crash_reason_smem 421, pas_id 4.
 */
static struct vayu_rproc mpss = {
	.name = "modem", .firmware = "modem",		/* dt: qcom,firmware-name; Linux: load_state name */
	.pas_id = 4,					/* dt: qcom,pas-id = <4>; Linux: pas_id 4 */
	.memory = 0x8e000000, .memory_size = 0x9600000,	/* stock modem_region@8e000000, 0x9600000 (VAYU_MODEM_PHASE0.md §1) */
	.smem_host = 1,					/* dt: qcom,remote-pid = <1> (smp2p-modem and glink/modem) */
	.smp2p_theirs = 435, .smp2p_ours = 428,		/* dt: qcom,smp2p-modem@1799000c, qcom,smem = <435 428> */
	.smp2p_extra = "ipa",				/* dt: qcom,smp2p-ipa-1-out (only with vayu_smp2p_extra=1) */
	.crash_item = 421,				/* dt: qcom,smem-id = <0x1a5>; Linux: crash_reason_smem 421 */
	.apcs_smp2p = 14,				/* dt: APCS IPC bit 14 (VAYU_MODEM_PHASE0.md addendum) */
	.rails = { "mss.lvl", NULL },			/* vdd_mss = pm8150_s1_level = RPMh "mss.lvl" (sm8150-regulator.dtsi:36-40) */
	.rail_level = 384,				/* dt: <0x181 100000>; 0x181 = RPMH_REGULATOR_LEVEL_TURBO = 384 + 1 */
	.rails_shared = false,				/* mss.lvl is the modem's own: given back at the stop */
};

/*
 * dt: qcom,glink / modem (recovery-live.dts:7872-7903): remote-pid 1, mboxes = <&apcs 12>, SPI
 * 449; the channel "IPCRTR" with qcom,intents = <0x800 5 0x2000 3 0x4400 2>. The same edge may
 * open "DS", "glink_ssr" and "fastrpcglink-apps-dsp"; nothing here answers them (vayu_pas.c logs
 * them in `others`) -- except with vayu_modem_gsi=1, which answers DS and the DATA* pipes too.
 */
enum {
	CHANNEL_QRTR, CHANNEL_SSR, CHANNEL_SSM,
	/* vayu_modem_gsi=1 only: the modem's IPA/GSI pipes, in the order the log shows them */
	CHANNEL_DS, CHANNEL_DATA1, CHANNEL_DATA2, CHANNEL_DATA3, CHANNEL_DATA4, CHANNEL_DATA11,
};
#define VAYU_MODEM_GSI_CHANNELS  (CHANNEL_DATA11 + 1)
static struct vayu_qrtr qrtr;
static void other_input(void *context, const uint8_t *data, uint32_t length);
static bool fw_present(const char *name, char *found, size_t found_size);
static struct vayu_glink glink = {
	.rp = &mpss,
	.apcs_glink = 12,				/* dt: mboxes = <&apcs 12> */
	.fifo_size = 16384,				/* Linux's qcom_glink_smem.c: 16 KB */
	.channels = 1,
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } },
		                   .input = vayu_qrtr_input, .context = &qrtr },	/* dt: qcom,intents = <0x800 5 0x2000 3 0x4400 2> */
		/* vayu_modem_chan=1 only (.channels raised to 3): the two the modem opened on its own in run 012936 */
		[CHANNEL_SSR] = { .name = "glink_ssr", .intents = { { 0x400, 2 } }, .input = other_input, .context = (void *)(uintptr_t)"glink_ssr" },
		[CHANNEL_SSM] = { .name = "SSM_RTR_MODEM_APPS", .intents = { { 0x800, 2 } }, .input = other_input,
		                  .context = (void *)(uintptr_t)"SSM_RTR_MODEM_APPS" },
		/* vayu_modem_gsi=1 only (.channels raised to 9): run 110918, log 448420-448425 */
		[CHANNEL_DS] = { .name = "DS", .intents = { { 0x400, 4 } }, .input = other_input,
		                 .context = (void *)(uintptr_t)"DS" },
		[CHANNEL_DATA1] = { .name = "DATA1", .intents = { { 0x400, 4 } }, .input = other_input,
		                    .context = (void *)(uintptr_t)"DATA1" },
		[CHANNEL_DATA2] = { .name = "DATA2", .intents = { { 0x400, 4 } }, .input = other_input,
		                    .context = (void *)(uintptr_t)"DATA2" },
		[CHANNEL_DATA3] = { .name = "DATA3", .intents = { { 0x400, 4 } }, .input = other_input,
		                    .context = (void *)(uintptr_t)"DATA3" },
		[CHANNEL_DATA4] = { .name = "DATA4", .intents = { { 0x400, 4 } }, .input = other_input,
		                    .context = (void *)(uintptr_t)"DATA4" },
		[CHANNEL_DATA11] = { .name = "DATA11", .intents = { { 0x400, 4 } }, .input = other_input,
		                     .context = (void *)(uintptr_t)"DATA11" },
	},
};
static struct vayu_qrtr qrtr = { .glink = &glink, .channel = &glink.channel[CHANNEL_QRTR] };

/* What the modem sends on glink_ssr or SSM_RTR_MODEM_APPS (opened, never answered): the first 16 messages, in hex. */
static void
other_input(void *context, const uint8_t *data, uint32_t length)
{
	static unsigned said;
	char hex[3 * 24 + 1];
	uint32_t n = length < 24 ? length : 24;

	if (said++ >= 16) {
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		snprintf(hex + 3 * i, 4, " %02x", data[i]);
	}
	hex[3 * n] = 0;
	say("vayu-modem: on %s, %u bytes:%s%s\n", (const char *)context, length, hex, length > n ? " ..." : "");
}

/*
 * The rails: by default only the modem's own "mss.lvl", given back at the stop. vayu_modem_cx=1
 * asks for "cx.lvl" too (shared with UEFI, the display and UFS: never voted down; vayu_pas.c then
 * leaves mss raised too, which only costs power). vayu_modem_rails=0: no RPMh vote at all.
 */
static void
rails_choose(uint32_t cx, uint32_t rails)
{
	if (rails == 0) {
		mpss.rails[0] = mpss.rails[1] = NULL;
		mpss.rails_shared = false;
	} else if (cx != 0) {
		mpss.rails[0] = "cx.lvl";
		mpss.rails[1] = "mss.lvl";
		mpss.rails_shared = true;
	} else {
		mpss.rails[0] = "mss.lvl";
		mpss.rails[1] = NULL;
		mpss.rails_shared = false;
	}
}

/* Only these three are named: WLFW is what Wi-Fi needs; rmtfs and tftp are what the modem may look for. */
static const char *
service_note(uint32_t service)
{
	switch (service) {
	case 0x40: return " = SERVREG locator (pd-mapper)";	/* QMI SERVREG locator (ref/pdm_servreg_loc.qmi) */
	case 0x42: return " = SERVREG notifier";		/* QMI SERVREG notifier */
	case 0x45: return " = WLFW (Wi-Fi firmware service)";	/* QMI WLFW (VAYU_WIFI_PHASE0.md §2) */
	case 14: return " = rmtfs (ours: vayu_rmtfs.c)";	/* QMI rmtfs (VAYU_MODEM_PHASE0.md §3) */
	case 4096: return " = tftp";				/* QRTR tftp (VAYU_WIFI_PHASE0.md W5, tqftpserv.c:965) */
	}
	return "";
}

static bool
step_look(void)
{
	say("vayu-modem: 1: reads: the shared memory, the modem's last words, GLINK's items\n");
	if (!vayu_soc_check("vayu-modem: 1")) {
		return false;
	}
	vayu_pas_survey(&mpss);
	say("vayu-modem: 1: done\n");
	return true;
}

/* The modem loaded and started, its GLINK items made first: the order of vayu_audio.c's step_dsp(). */
static bool
step_up(bool again)
{
	uint32_t state;

	say("vayu-modem: 2: the modem: TrustZone asked, image checked, given to TrustZone, written; GLINK's items made; "
	    "started; watched for %u s\n", wait_s);
	if (!vayu_pas_supported(&mpss)) {
		say("vayu-modem: 2: FAILED: TrustZone does not answer IS_CALL_AVAILABLE either way\n");
		return false;
	}
	if (!again) {
		clients_pre_modem();    /* W13: the WLAN's rails and AOP QDSS clock before the modem (vayu_wifi_qdss=1) */
	}
	{
		char fw_path[96] = { 0 };

		if (fw_present("modem.mdt", fw_path, sizeof(fw_path))) {
			if (strncmp(fw_path, "/fw/", 4) == 0) {
				say("vayu-modem: 2: firmware probe: modem.mdt found at %s\n", fw_path);
			} else {
				say("vayu-modem: 2: firmware probe: modem.mdt found at %s (fallback dir; vayu_pas_load "
				    "checks /fw unless multi-dir lookup is enabled)\n", fw_path);
			}
		} else {
			say("vayu-modem: 2: firmware probe: modem.mdt not found in /fw, /private/bootstrap/fw, or /redwood/fw\n");
		}
	}
	if (!vayu_pas_load(&mpss)) {
		say("vayu-modem: 2: FAILED: not loaded\n");
		return false;
	}
	if (!vayu_glink_prepare(&glink)) {
		say("vayu-modem: 2: FAILED: GLINK's items not made (the image is written but not started)\n");
		return false;
	}
	glink_prepared = true;
	if (!vayu_pas_start(&mpss, wait_s * 1000)) {
		say("vayu-modem: 2: FAILED: it did not come up\n");
		vayu_pas_stop(&mpss, "it did not come up");
		return false;
	}
	state = vayu_pas_state(&mpss);
	say("vayu-modem: 2: THE MODEM IS UP (\"slave-kernel\" %#x)\n", state);
	if (state & VAYU_RPROC_FATAL) {
		say("vayu-modem: 2: FAILED: it says it has given up\n");
		return false;
	}
	return true;
}

/*
 * GLINK up, then QRTR listened to: every second the modem's SMP2P state and the services it has
 * announced. No request is sent and no service of ours is announced.
 */
static bool
step_link(bool restart_next)
{
	bool seen[64] = { false };
	bool modem_fatal = false, leave_wifi;
	uint32_t heard = listen_s, s, node = 0, port = 0;

	if (keep != 0) {
		say("vayu-modem: 3: GLINK with the modem, QRTR on IPCRTR (until it says FATAL: vayu_modem_keep=1)\n");
	} else {
		say("vayu-modem: 3: GLINK with the modem, QRTR on IPCRTR (%u s)\n", listen_s);
	}
	if (!vayu_glink_up(&glink, 5000)) {
		say("vayu-modem: 3: FAILED: the channel IPCRTR is not open\n");
		return false;
	}
	vayu_qrtr_attach(&qrtr);
	vayu_rmtfs_start(&qrtr);
	vayu_qmux_start(&qrtr);		/* vayu_qmux=1: QMux<->QRTR bridge for CommCenter */
	/*
	 * The clients of the 8796 line that are on this tree, each with its own boot-arg, registered above with
	 * vayu_modem27_clients=1 (sys/vayu_modem.h): ipa, cell, sms, voice, wifi. None registered: only rmtfs and
	 * qmux are served.
	 */
	clients_start(&qrtr, listen_s);
	for (s = 1; keep != 0 || s <= listen_s; s++) {
		delay_for_interval(1, NSEC_PER_SEC);
		if (quiesced) {
			break;
		}
		if (keep != 0 && s % 3600 == 0) {
			say("vayu-modem: 3: +%u s: the modem is up (\"slave-kernel\" %#x), %u services\n", s,
			    vayu_pas_state(&mpss), vayu_qrtr_services(&qrtr));
		}
		for (unsigned i = 0; i < sizeof(seen) / sizeof(seen[0]); i++) {
			if (!qrtr.servers[i].there || seen[i]) {
				continue;
			}
			seen[i] = true;
			say("vayu-modem: 3: +%u s: service %u (%#x) instance %#x at node %u port %u%s\n", s,
			    qrtr.servers[i].service, qrtr.servers[i].service, qrtr.servers[i].instance,
			    qrtr.servers[i].node, qrtr.servers[i].port, service_note(qrtr.servers[i].service));
		}
		if (vayu_pas_state(&mpss) & VAYU_RPROC_FATAL) {
			say("vayu-modem: 3: THE MODEM SAYS FATAL after %u s\n", s);
			vayu_pas_survey(&mpss);
			vayu_smem_census_all("vayu-modem");     /* every partition (critique W2 #6) */
			heard = s;
			modem_fatal = true;
			break;
		}
	}
	say("vayu-modem: 3: after %u s: %s; the modem is node %u with %u services; it looked for %u of ours; QRTR in %u, out %u\n",
	    heard, qrtr.hellos ? "HELLO BOTH WAYS" : "NO HELLO FROM THE MODEM", qrtr.peer, vayu_qrtr_services(&qrtr),
	    qrtr.lookups, qrtr.in, qrtr.out);
	if (vayu_qrtr_find(&qrtr, 0x45, &node, &port)) {
		say("vayu-modem: 3: WLFW (0x45) IS THERE: node %u port %u\n", node, port);
	} else {
		say("vayu-modem: 3: WLFW (0x45) is not there\n");
	}
	leave_wifi = modem_fatal && keep_wifi != 0 && !restart_next;
	if (leave_wifi) {
		/* the modem is gone, its WLFW is gone with it; the WLAN itself and its CE rings are not */
		say("vayu-modem: the modem is lost; the WLAN and its QRTR transport are left running "
		    "(vayu_modem_keep_wifi=1)\n");
	}
	clients_stop(leave_wifi);
	vayu_qmux_stop();
	vayu_rmtfs_stop();
	if (!leave_wifi) {
		vayu_qrtr_detach(&qrtr);
	}
	return modem_fatal;
}

/* Is that file in /fw, /private/bootstrap/fw, or /redwood/fw on the root? (vayu_pas.c reads it.) */
static bool
fw_present(const char *name, char *found, size_t found_size)
{
	if (vayu_fw_part_on()) {
		uint64_t sz = 0;
		uint8_t *d = vayu_fw_part_file(name, &sz);
		if (d != NULL) {
			kfree_data(d, (vm_size_t)sz);
			if (found != NULL && found_size > 0) snprintf(found, found_size, "fw_part:%s", name);
			return true;
		}
	}
	static const char *const dirs[] = { "/fw", "/private/bootstrap/fw", "/redwood/fw" };
	char path[96];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;

	if (rootvnode == NULLVP) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		snprintf(path, sizeof(path), "%s/%s", dirs[i], name);
		if (vnode_lookup(path, 0, &vnode, context) == 0) {
			vnode_put(vnode);
			if (found != NULL && found_size != 0) {
				strlcpy(found, path, found_size);
			}
			return true;
		}
	}
	return false;
}

/* vayu_modem_fw_wait=S: wait for modem.mdt in /fw, /private/bootstrap/fw, or /redwood/fw. */
static void
fw_wait(void)
{
	char found[96] = { 0 };
	uint32_t waited = 0;

	if (fw_wait_s == 0) {
		return;
	}
	while (!fw_present("modem.mdt", found, sizeof(found)) && waited < fw_wait_s) {
		if (waited == 0) {
			say("vayu-modem: 2: waiting up to %u s for modem.mdt in /fw, /private/bootstrap/fw, or /redwood/fw\n",
			    fw_wait_s);
		}
		delay_for_interval(1, NSEC_PER_SEC);
		waited++;
	}
	if (found[0] == '\0') {
		say("vayu-modem: 2: no modem.mdt in /fw, /private/bootstrap/fw, or /redwood/fw after %u s\n", waited);
		return;
	}
	say("vayu-modem: 2: %s is there after %u s\n", found, waited);
}

/* vayu_modem_ssr=N: the modem said FATAL; it is shut down by TrustZone, to be loaded and started again. */
static bool
restart_prepare(uint32_t round)
{
	if (quiesced) {
		return false;
	}
	say("vayu-modem: SSR %u of %u: the modem said FATAL: shut down, started again in %u s\n", round, ssr, ssr_wait_s);
	vayu_pas_stop(&mpss, "it said FATAL (vayu_modem_ssr)");
	glink_prepared = false;                 /* (taken down by the stop: rproc_shutdown) */
	if (mpss.started) {
		say("vayu-modem: SSR %u: FAILED: TrustZone did not shut it down; not started again\n", round);
		return false;
	}
	mpss.restart_after_fatal = true;
	delay_for_interval(ssr_wait_s, NSEC_PER_SEC);
	return !quiesced;
}

static void
modem_thread(void *arg __unused, wait_result_t wr __unused)
{
	if (level >= 2) {
		/* (the firmware may be in /fw of the root, which is not mounted yet when this begins: a minute at most) */
		for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
			delay_for_interval(200, NSEC_PER_MSEC);
		}
	}
	if (!step_look()) {
		say("vayu-modem: 1: FAILED: not vayu's shared memory/command database; nothing more is done\n");
	} else if (level >= 2) {
		/* The clients' prerequisites must exist before MPSS starts (the IPA's firmware, the WLAN's rails). */
		clients_prepare();
		fw_wait();
		if (delay_s != 0) {
			say("vayu-modem: 2: %u s before the modem is loaded (vayu_modem_delay)\n", delay_s);
			delay_for_interval(delay_s, NSEC_PER_SEC);
		}
		for (uint32_t round = 0; step_up(round != 0); round++) {
			bool fatal = false;

			clients_probe();
			if (level >= 3) {
				fatal = step_link(round < ssr);
			} else {
				delay_for_interval(secs, NSEC_PER_SEC);
				say("vayu-modem: after %u s more its \"slave-kernel\" says %#x\n", secs, vayu_pas_state(&mpss));
			}
			if (!fatal || round >= ssr || !restart_prepare(round + 1)) {
				break;
			}
		}
	}
	if (glink_prepared) {
		vayu_glink_down(&glink);
	}
	if (mpss.started) {
		vayu_pas_stop(&mpss, "the probe is over");
	}
	for (unsigned i = clients_count; i-- > 0;) {
		if (clients[i]->prepare_stop != NULL) {
			clients[i]->prepare_stop();
		}
	}
	say("vayu-modem: everything taken down\n");
	thread_terminate(current_thread());
}

void
vayu_modem_quiesce(void)
{
	quiesced = true;
	if (mpss.started) {
		vayu_pas_quiesce(&mpss);
	}
}

void
vayu_modem_init(void)
{
	uint32_t cx = 0, rails = 1, pause = 2200, chan = 0, gsi = 0, rmtfs_arg = 0;
	bool cell27 = vayu_cell27_on();
	bool have_level, have_fw_wait, have_clients;
	thread_t thread;

	have_level = PE_parse_boot_argn("vayu_modem", &level, sizeof(level));
	if (!have_level) {
		if (!cell27) {
			return;
		}
		level = 3;
		say("vayu-modem: vayu_cell27=1 implies vayu_modem=3 (load MPSS + GLINK + QRTR; pass vayu_modem=0 to disable)\n");
	} else if (level == 0) {
		return;
	}
	PE_parse_boot_argn("vayu_modem_wait", &wait_s, sizeof(wait_s));
	PE_parse_boot_argn("vayu_modem_listen", &listen_s, sizeof(listen_s));
	if (listen_s > 86400) {
		listen_s = 86400;                       /* vayu: the modem stays up for a usable system (was a 120 s probe) */
	}
	have_fw_wait = PE_parse_boot_argn("vayu_modem_fw_wait", &fw_wait_s, sizeof(fw_wait_s));
	if (!have_fw_wait && cell27) {
		fw_wait_s = 10;
	}
	if (fw_wait_s > 600) {
		fw_wait_s = 600;
	}
	PE_parse_boot_argn("vayu_modem_delay", &delay_s, sizeof(delay_s));
	if (delay_s > 600) {
		delay_s = 600;
	}
	PE_parse_boot_argn("vayu_modem_keep", &keep, sizeof(keep));
	PE_parse_boot_argn("vayu_modem_ssr", &ssr, sizeof(ssr));
	if (ssr > 10) {
		ssr = 10;
	}
	PE_parse_boot_argn("vayu_modem_ssr_wait", &ssr_wait_s, sizeof(ssr_wait_s));
	if (ssr_wait_s < 1 || ssr_wait_s > 300) {
		ssr_wait_s = 10;
	}
	PE_parse_boot_argn("vayu_modem_secs", &secs, sizeof(secs));
	if (secs > 60) {
		secs = 60;
	}
	PE_parse_boot_argn("vayu_modem_cx", &cx, sizeof(cx));
	PE_parse_boot_argn("vayu_modem_rails", &rails, sizeof(rails));
	rails_choose(cx, rails);
	PE_parse_boot_argn("vayu_pause", &pause, sizeof(pause));
	PE_parse_boot_argn("vayu_modem_chan", &chan, sizeof(chan));
	PE_parse_boot_argn("vayu_modem_gsi", &gsi, sizeof(gsi));
	PE_parse_boot_argn("vayu_modem_keep_wifi", &keep_wifi, sizeof(keep_wifi));
	have_clients = PE_parse_boot_argn("vayu_modem27_clients", &clients_on, sizeof(clients_on));
	if (!have_clients && cell27) {
		clients_on = 1;
		say("vayu-modem: vayu_cell27=1 implies vayu_modem27_clients=1 (ipa, cell, sms, voice, wifi gated by their own flags)\n");
	}
	if (clients_on != 0) {
		clients_wire_integrated();
	} else {
		say("vayu-modem: vayu_modem27_clients=0: the integrated clients (ipa, cell, sms, voice, wifi) are refused: "
		    "step 3 serves only rmtfs and qmux\n");
	}
	if (cell27 && (!PE_parse_boot_argn("vayu_rmtfs", &rmtfs_arg, sizeof(rmtfs_arg)) || rmtfs_arg == 0)) {
		say("vayu-modem: vayu_cell27=1 note: vayu_rmtfs=0 (pass vayu_rmtfs=2 to serve EFS from RAM; "
		    "optional clients: vayu_qmux=1 vayu_ipa=1 vayu_sms=1 vayu_call=1)\n");
	}
	if (chan != 0 || gsi != 0) {
		glink.channels = 3;                     /* glink_ssr and SSM_RTR_MODEM_APPS opened back, their data logged */
	}
	if (gsi != 0) {
		glink.channels = VAYU_MODEM_GSI_CHANNELS;       /* and DS, DATA1..DATA4, DATA11: the IPA's GSI pipes */
	}
	vayu_pas_set_pause(pause);
	/*
	 * sys/vayu_loader.h: the quiesce runs on every way back to the loader, a panic's too (the 8796 line's
	 * loader_return() called it by name). It stops the modem through TrustZone before the loader gets the machine.
	 */
	if (loader_quiesce_register("vayu_modem", vayu_modem_quiesce) != 0) {
		say("vayu-modem: the way back to the loader is not registered: the modem is not stopped for it\n");
	}
	vayu_rmtfs_prepare();           /* the 3 MB rmtfs buffer from low memory, before the userland */
	say("vayu-modem: vayu_modem=%u vayu_modem_wait=%u vayu_modem_listen=%u vayu_modem_secs=%u vayu_modem_cx=%u vayu_modem_rails=%u "
	    "vayu_pause=%u vayu_modem_chan=%u vayu_modem_gsi=%u vayu_modem_keep_wifi=%u\n", level, wait_s, listen_s, secs, cx, rails, pause, chan, gsi, keep_wifi);
	if (fw_wait_s != 0 || delay_s != 0 || keep != 0 || ssr != 0) {
		say("vayu-modem: vayu_modem_fw_wait=%u vayu_modem_delay=%u vayu_modem_keep=%u vayu_modem_ssr=%u vayu_modem_ssr_wait=%u\n",
		    fw_wait_s, delay_s, keep, ssr, ssr_wait_s);
	}
	if (kernel_thread_start(modem_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * vayu27=1 vayu_modem27=1: the 8796 line's modem stack of these files on xnu-12377. Without vayu_modem27 nothing of
 * vayu_pas.c, vayu_rmtfs.c, vayu_qmux.c, hakios.qmi.c or hakios.mpss.c is reached, and the kernel behaves as it does
 * without this port. vayu_modem=N still chooses the step (see the top of this file).
 */
static void
vayu_modem27_start(void)
{
	bool modem27 = vayu_arg("vayu_modem27");
	bool cell27 = vayu_cell27_on();

	if (!modem27 && !cell27) {
		printf("VAYU MODEM: no vayu_modem27=1 or vayu_cell27=1: the modem's base stack is not started\n");
		return;
	}
	if (cell27 && !modem27) {
		printf("VAYU MODEM: vayu_cell27=1 starts the modem's base stack (defaults: vayu_modem=3, "
		    "vayu_modem27_clients=1)\n");
	}
	if (vayu_arg("modem")) {
		printf("VAYU MODEM: modem=1: bsd/dev/hakios.mpss.c, the 8796 line's driver for the redwood (POCO X5 Pro): "
		    "its addresses are that phone's, not this one's, so it is here as the donor of the modem's protocol "
		    "steps, not as a driver of this phone\n");
		hakios_mpss_init();
	}
	vayu_modem_init();
}

VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, modem, vayu_modem27_start);
