/*
 * NFC on the POCO X3 Pro (vayu, SM8150): the NXP PN553, steps 1-4.
 *
 * Step 1 reads the five pins the controller uses; steps 2-4 talk NCI to the chip over I2C
 * done by hand on two of those pins. Nothing happens unless boot-arg vayu_nfc=N is present,
 * and nothing is written anywhere unless the operator has also given vayu_nfc_xnu_tlmm=1
 * (this port's TLMM exception) and the loader has already muxed the two I2C pins
 * (vayu_nfc_pins=1).
 *
 * The facts, with their sources:
 *
 *   the chip    NXP PN553, I2C address 0x28 (8-bit write 0x50, read 0x51). The vendor HAL's
 *               libnfc-nxp.conf says NXP_NFC_CHIP=0x07 (TheMuppets/proprietary_vendor_xiaomi_vayu,
 *               lineage-22.2, libnfc-nxp.conf:241); the clock it wants is NXP_SYS_CLK_SRC_SEL=0x02
 *               (PLL) at 19.2 MHz (:39, :50).
 *   the bus     i2c@a84000, QUP serial engine 9. Live DT firmware/vayu/dt/recovery-live.dtb,
 *               decompiled live.dts:23428-23440: nq@28 with qcom,nq-irq GPIO 47, qcom,nq-ven
 *               GPIO 102, qcom,nq-firm GPIO 48 and qcom,nq-clkreq GPIO 113. The bus's own pins:
 *               qupv3_se9_i2c_active, live.dts:12617-12631: GPIO 39 SDA, GPIO 40 SCL, function
 *               qup9.
 *   TLMM        mainline pinctrl-sm8150.c: NORTH tile 0x03900000 (pins 39, 40, 102), EAST tile
 *               0x03500000 (pins 47, 48), one 0x1000-byte block per pin (ctl_reg = 0x1000 * id):
 *               cfg at +0x0 and io at +0x4, as the other vayu drivers read it. Cfg bits, as
 *               vayu_audio.c's show_pins() decodes them: [1:0] pull, [5:2] function,
 *               [8:6] drive ((n + 1) * 2 mA), [9] output enable; io bit 0 is the input level
 *               and bit 1 the output value.
 *   the vendor  MiCode vayu-r-oss drivers/nfc/nq-nci.c (0c9888aa): the IRQ is rising edge and
 *               the host reads only while it is high (:219-245, :1479); after every write it
 *               sleeps 1 ms (:331); power on is FIRM 0, then VEN 1, 10 ms each (:637-646).
 *
 * This port's rule: XNU does not write TLMM. TLMM exception 6 (maintainers, 2026-10-25; the bring-up notes), behind
 * vayu_nfc_xnu_tlmm=1, is this driver: XNU may write ONLY pins 39 and 40, ONLY cfg bit 9 (output
 * enable) and io bit 1, for I2C by hand at <= 100 kHz to address 0x28; only if the pin's function
 * field already reads 0 (the loader muxed it, vayu_nfc_pins=1); the pull bits are preserved as
 * found; and the two pins are given back exactly as found after every transaction. Pins 47, 48
 * and 102 are only ever READ by XNU. GPIO 113 is never touched and its tile is not even mapped:
 * the west tile at 0x03100000 has wedged this phone before. FIRM is never raised: there is no
 * firmware download and nothing is ever written to the chip's flash.
 *
 * The registers mapped, per pin block (one small window per pin block):
 *   ml_io_map(NORTH + 0x1000 * 39, 0x2000)   pins 39 (SDA) and 40 (SCL)
 *   ml_io_map(NORTH + 0x1000 * 102, 0x1000)  pin 102 (VEN)
 *   ml_io_map(EAST + 0x1000 * 47, 0x2000)    pins 47 (IRQ) and 48 (FIRM)
 * No QUP, GENI or GCC register is touched at all.
 *
 * Boot-args:
 *   vayu_nfc=N             0 or absent: nothing runs. Otherwise steps 1..N; the thread stops at
 *                          the first step that fails and prints "done (reached step K of N)".
 *   vayu_nfc_xnu_tlmm=1    required for steps >= 2; without it the thread stops after step 1.
 *   vayu_nfc_secs=S        step 3 polls for tags for S seconds (default 120, max 3600).
 *   vayu_nfc_tech=MASK     bit 0 NFC-A, bit 1 NFC-B, bit 2 NFC-F, bit 3 NFC-V (ISO15693);
 *                          default 0x7.
 *   vayu_nfc_pause=MS      sleep before step 1, time for the loader's log (default 2000).
 *   vayu_nfc_ios=N         iOS side (MiniAppleStockholm): N >= 2 starts the nfcd bridge on this
 *                          bus; N = 1 keeps the log-only stand-in. The probe need not be asked for.
 *   vayu_nfc_idle_ms=N     (o6; default 0: every 2 ms, as before) the bridge looks at the IRQ line
 *                          every N ms (3..100) once nothing has gone either way for
 *                          vayu_nfc_idle_after_ms (default 1000), and every 2 ms again from the next
 *                          packet. The controller holds the line high until it is read, so a packet
 *                          is only later, not lost; 500 wakes a second for as long as nfcd runs is
 *                          what the 2 ms cost.
 *   vayu_nfc_frame258=1    (NFC-1; default 0: 255 as before) a whole NCI frame may be 258 bytes,
 *                          3 + the 255-byte payload the PN553 announces in CORE_INIT_RSP; the
 *                          old limit of 255 counted the header too, so a full-size segment from
 *                          nfcd came back EIO. Every buffer here is NFC_BUF (260) already.
 *   vayu_nfc_verbose=0     (NFC-1; default 1, also when absent: every packet as before) no
 *                          "tx/rx N: ..." line per packet while the nfcd bridge runs; the probe's
 *                          own steps keep theirs. MiniAppleStockholm reads the same boot-arg.
 *   vayu_nfc_listen=1      (i16-09; default 0: nothing of this) the card-emulation side: step 2
 *                          sends CORE_SET_CONFIG with LI_FWI = 0x07 (the plan's §2.2 EMV Contactless
 *                          Book D limit: FWT = 38.66 ms), LA_SEL_INFO = 0x20 (the ISO-DEP bit in the
 *                          SAK) and, when the chip takes it, RF_FIELD_INFO = 0x01; step 3 maps
 *                          ISO-DEP in Listen mode and discovers Listen-A (0x80) only, no poll
 *                          technology next to it; and between a Listen activation (61 05) and its
 *                          deactivation (61 06) the IRQ line is looked at every 500 us instead of
 *                          every 1-2 ms, with a hard 5 s watchdog back to the slow sleep.
 *   vayu_nfc_tag_hce=MASK  (sys-03; default 0: nothing of this) the tag side of the same radio, in
 *                          three bits. Bit 0 (1): after an activation the tag's NDEF is read whole
 *                          -- the Type 2 tag's capability container and TLV, a FeliCa card's NDEF
 *                          area, a Type 4 tag's CC and NDEF file over ISO-DEP APDUs -- and printed,
 *                          written down as an event, and every byte of the session is subject to
 *                          the chip's credits (CORE_CONN_CREDITS_NTF) and the frame waiting time of
 *                          its ATS. Bit 1 (2): a Text record built from vayu_nfc_text (one word: a
 *                          boot argument carries no spaces; the kernel control below takes any) is
 *                          written to the tag and read back byte for byte. Bit 2 (4): the card
 *                          answers -- with vayu_nfc_listen=1 the PN553's firmware does REQA, the
 *                          anti-collision and RATS/ATS, and this host serves a Type 4 NDEF
 *                          application over the terminal's APDUs: SELECT the AID D2760000850101,
 *                          the CC file E103, the NDEF file E104, READ BINARY and UPDATE BINARY,
 *                          from the RAM copy the kernel control below carries. vayu_nfc_apdu=HEX
 *                          (default none) sends one command APDU to an ISO-DEP tag after the read
 *                          and prints the answer and its status word. Pages 0..3 of a Type 2 tag
 *                          -- UID, lock bytes, capability container -- are never written, and
 *                          nothing is written to the PN553 itself: not its flash, not its
 *                          configuration, not its fuses. Given without vayu_nfc, the probe runs
 *                          steps 1..3 for it.
 *   vayu_nfc_nci_user=1    (default 0: nothing of this) the raw NCI channel of userland,
 *                          "com.vayu.nfc.nci": one whole NCI frame each way, for the tester
 *                          src/vayu_nfc_ctl.c, which sends CORE_RESET, CORE_INIT, RF_DISCOVER_MAP
 *                          and RF_DISCOVER itself and reads the chip's notifications (61 05,
 *                          61 06) back. The chip is userland's from then on: the probe runs step 1
 *                          only (the pins' verdict) and the tag side above is not started.
 *   vayu_nfc_tag_fix=1     (NFC-2; default 0: as before) the two NCI 1.0 defects of the tag
 *                          read/write path this driver carries (VAYU_NFC_PAY_PLAN_v2.md §2.1):
 *                          a data packet's connection id is byte 0's low nibble, not byte 1 (the
 *                          RFU byte, which is 0 on every NCI 1.0 data packet), so the static RF
 *                          connection is (byte 0 & 0xef) == 0x00 -- one frame or a PBF = 1
 *                          segment -- and a whole frame may be 258 bytes (3 + 255), as
 *                          vayu_nfc_frame258 also allows. The bridge's own half of the same
 *                          defect is its filter and stays behind vayu_nfc_connid=1
 *                          (MiniAppleStockholm.cpp); libnfcrestore.dylib reads this argument too
 *                          and then also closes nfcd's NFCC firmware-restore path, whose NCI
 *                          traffic would cut a tag session. Nothing is written to the chip, its
 *                          flash or any fuse by this argument: CoreNFC's tag commands reach the
 *                          PN553 through the bridge and are moved, not generated, here.
 *   vayu_nfc_ndef=1        (f31; default 0: not one line of this, and the driver behaves exactly
 *                          as it did in f30) the NCI/NDEF decoders of sys/vayu_nfc_ndef.h on
 *                          every packet the driver reads: RF_DISCOVER_NTF (61 03 -- the OID the
 *                          nx789j reference handled as 04h, report 04 §3.5), RF_INTF_ACTIVATED_NTF
 *                          (61 05: rf_disc_id, interface, protocol, technology, UID, SAK, ATQA,
 *                          ATS) and RF_DEACTIVATE_NTF (61 06) as one line each, plus the
 *                          CORE_RESET_NTF of step 2 decoded with both NCI layouts -- the Status
 *                          octet NCI 2.0 puts in front of Trigger, Configuration Status and the
 *                          NCI Version, which the old code dropped (report 04 §3.6). The
 *                          notification decides the version the driver then INITs with, so this
 *                          is the diagnostic for "which NCI does this chip really speak". The
 *                          same argument turns the same decoders on in MiniAppleStockholm, where
 *                          the tag's NDEF is found in nfcd's own Type 2 reads. Read-only: no
 *                          packet is changed, nothing is written to the chip.
 *
 * What each step does:
 *   1  reads pins 39, 40, 47, 48 and 102 into the loader's log and prints a verdict: VEN on,
 *      FIRM low, IRQ level and whether the two I2C pins are plain GPIO. It never fails on the
 *      values; it only fails if the TLMM windows cannot be mapped.
 *   2  NCI core: drains the IRQ, CORE_RESET (keep configuration) and its NTF, CORE_INIT, and
 *      the NXP proprietary extension. Prints the NCI version, manufacturer, HW/ROM/FW versions
 *      and RF interfaces (NCI 1.x) or the raw payload (2.x).
 *   3  RF discovery: maps the protocols, starts polling with the technologies of
 *      vayu_nfc_tech, decodes every activation's UID, deactivates back to discovery, and ends
 *      with RF_DEACTIVATE to idle. With vayu_nfc_listen=1 it is the card's side instead: only
 *      ISO-DEP is mapped (in Listen mode) and only Listen-A is discovered, an activation is left
 *      to the terminal (no deactivation; only the packets are logged) so the field timing can be
 *      measured, and the step still ends with RF_DEACTIVATE to idle.
 *   4  when a Type 2 tag (NTAG/Ultralight) is activated in the Frame interface: one READ of
 *      page 4 (16 bytes), read-only -- no WRITE and no other tag command is ever sent.
 *
 * Sleeping is delay_for_interval(n, NSEC_PER_MSEC), as everywhere in this port's drivers; the
 * I2C half-bit is a spin (spin_us), as in vayu_audio.c. Every line is prefixed "vayu-nfc: "
 * and copied to the loader's log by say() -- if the kernel dies, the last line says where.
 */

#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/param.h>
#include <sys/mbuf.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/vayu_nfc.h>
#include <sys/vayu_nfc_ndef.h>          /* the host-tested NCI/NDEF decoders, vayu_nfc_ndef=1 */

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);

/* ---- the TLMM tiles and the pins -------------------------------------------------------------- */

#define TLMM_NORTH_PHYS         0x03900000UL    /* pinctrl-sm8150.c: pins 39, 40, 102 */
#define TLMM_EAST_PHYS          0x03500000UL    /* pinctrl-sm8150.c: pins 47, 48 */
#define TLMM_PIN_STRIDE         0x1000UL        /* ctl_reg = 0x1000 * id (pinctrl-sm8150.c) */

#define PIN_SDA                 39              /* qupv3_se9_i2c_active: live.dts:12617-12631 */
#define PIN_SCL                 40
#define PIN_IRQ                 47              /* qcom,nq-irq: live.dts:23428-23440 */
#define PIN_FIRM                48              /* qcom,nq-firm */
#define PIN_VEN                 102             /* qcom,nq-ven */

/* Cfg and io bits, as vayu_audio.c decodes them. */
#define TLMM_CFG_PULL_MASK      0x3u            /* cfg [1:0] pull, preserved as found */
#define TLMM_CFG_FUNC_SHIFT     2               /* cfg [5:2] function */
#define TLMM_CFG_FUNC_MASK      0xfu
#define TLMM_CFG_DRIVE_SHIFT    6               /* cfg [8:6] drive: (n + 1) * 2 mA */
#define TLMM_CFG_DRIVE_MASK     0x7u
#define TLMM_CFG_OE             (1u << 9)       /* cfg [9] output enable */
#define TLMM_IO_IN              0x1u            /* io bit 0: the level read at the pad */
#define TLMM_IO_OUT             0x2u            /* io bit 1: the output value */

/* ---- the controller and the bus ---------------------------------------------------------------- */

#define NFC_ADDRESS             0x28            /* PN553, live.dts nq@28 */
#define NFC_ADDRESS_WRITE       (NFC_ADDRESS << 1)      /* 0x50 */
#define NFC_ADDRESS_READ        ((NFC_ADDRESS << 1) | 1)        /* 0x51 */

#define I2C_HALF_BIT_US         5               /* 100 kHz at most */
#define I2C_STRETCH_HALF_BITS   100             /* clock stretching: 100 half bits, as vayu_audio.c */

/*
 * A transaction's deadline: 10 ms of overhead plus 200 us per byte. A byte takes ~100 us at
 * 100 kHz, so a 258-byte read (~26 ms) has room for preemption of this thread mid-transaction.
 */
#define I2C_DEADLINE_US         10000
#define I2C_BYTE_US             200

#define NFC_BUF                 260             /* every packet buffer is this size (hard rule) */
#define NFC_FRAME_MAX_OLD       255             /* the whole frame, header included, before NFC-1 */
#define NFC_FRAME_MAX_NCI       258             /* 3 + 255: NCI's own maximum (vayu_nfc_frame258=1) */
#define NFC_SHOW_BYTES          48              /* at most this many bytes of a packet are shown */
#define NFC_LOG_ALWAYS          400             /* the first packets are all logged ... */
#define NFC_LOG_EVERY           20              /* ... after that, one in this many */

/* NCI's message types and group ids (NCI 1.0/2.0). */
#define NCI_MT_RSP              0x40            /* response (MT 2) */
#define NCI_MT_NTF              0x60            /* notification (MT 3) */
#define NCI_MT_DATA             0x00            /* data packet (MT 0) */
#define NCI_GID_CORE            0x00            /* core group */
#define NCI_GID_RF              0x01            /* RF management group */
#define NCI_GID_PROP            0x0f            /* NXP's proprietary group: 2F/4F */

/* NCI's technology-and-mode values (step 3's discovery and activation payloads). */
#define NCI_TECH_A              0x00            /* NFC-A poll */
#define NCI_TECH_B              0x01            /* NFC-B poll */
#define NCI_TECH_F              0x02            /* NFC-F poll */
#define NCI_TECH_V              0x06            /* NFC-V poll (HYPOTHESIS: NCI 2.0's value) */

/* NCI's Listen values: the card's side of the same field (vayu_nfc_listen=1, the plan's §2.2). */
#define NCI_TECH_A_LISTEN       0x80            /* NFC-A passive listen: card emulation */
#define NCI_TECH_B_LISTEN       0x81            /* NFC-B passive listen */

/* NCI's RF parameters and the values the plan's §2.2 gives them. */
#define NCI_PARAM_LA_SEL_INFO   0x32            /* the SAK's ISO-DEP bit; without it no RATS */
#define NCI_PARAM_LA_BIT_FRAME_SDD 0x30         /* ATQA (SENS_RES) */
#define NCI_PARAM_LA_NFCID1     0x33            /* Listen-A UID (4, 7 or 10 bytes) */
#define NCI_PARAM_LI_FWI        0x58            /* the FWI the chip puts in the ATS's TB(1) */
#define NCI_PARAM_RF_FIELD_INFO 0x80            /* 61 07 when the terminal's field comes and goes */
#define LA_SEL_INFO_ISO_DEP     0x20
#define LI_FWI_EMV_MAX          0x07            /* EMV Contactless Book D: FWI <= 7, never 8 (77.3 ms) */

/* FWT = 256 * 16 / 13.56 MHz * 2^FWI (ISO/IEC 14443-4); FWI = 7 is the plan's 38.66 ms. */
#define FWT_US(fwi) ((unsigned)((256ULL * 16 * (1ULL << (fwi)) * 1000000ULL) / 13560000ULL))

/*
 * The fast look at the IRQ line (vayu_nfc_listen=1, the plan's §2.4): 500 us, on the NSEC_PER_USEC
 * scale, between a Listen activation and its deactivation; a 5 s watchdog without a packet puts the
 * slow sleep back, so a terminal pulled away cannot leave a core looking five hundred times a second.
 */
#define IRQ_FAST_US             500
#define IRQ_FAST_WATCHDOG_MS    5000

/* NCI's interface values. */
#define NCI_IF_FRAME            0x01            /* Frame interface: T1T, T2T, T3T */
#define NCI_IF_ISO_DEP          0x02            /* ISO-DEP interface */
#define NCI_IF_TAG_CMD          0x80            /* NXP's tag command interface for MIFARE Classic */

/* The tag command of step 4: READ page 4, two bytes, read-only. */
#define T2T_READ_PAGE4          0x30

/* ---- the boot-args ----------------------------------------------------------------------------- */

static uint32_t nfc_level, nfc_level_wanted = 1;        /* vayu_nfc=N, N as given */
static uint32_t nfc_xnu_tlmm;                           /* vayu_nfc_xnu_tlmm=1 */
static uint32_t nfc_secs = 120;                         /* vayu_nfc_secs=S */
static uint32_t nfc_tech = 0x7;                         /* vayu_nfc_tech=MASK */
static uint32_t nfc_pause = 2000;                       /* vayu_nfc_pause=MS */
static unsigned nfc_frame_max = NFC_FRAME_MAX_OLD;      /* vayu_nfc_frame258=1: NFC_FRAME_MAX_NCI */
static uint32_t nfc_fastirq;                    /* vayu_nfc_fastirq=1: 500 us IRQ window without vayu_nfc_listen */
static uint8_t  nfc_hce_uid[10];                /* vayu_nfc_hce_uid=HEX: LA_NFCID1 */
static unsigned nfc_hce_uid_length;
static uint8_t  nfc_hce_atqa[2];                /* vayu_nfc_hce_atqa=HEX: LA_BIT_FRAME_SDD */
static unsigned nfc_hce_atqa_length;
static uint32_t nfc_hce_fwi = LI_FWI_EMV_MAX;   /* vayu_nfc_hce_fwi=N (0..8) */
static uint32_t nfc_hce_profile;                /* vayu_nfc_hce_card=MASK: 1=NDEF, 2=EMV, 3=both */
static uint32_t nfc_verbose = 1;                        /* vayu_nfc_verbose=0: no packet lines on the bridge */
static uint32_t nfc_listen;                             /* vayu_nfc_listen=1: the card's side (Listen-A, LI_FWI) */
static uint32_t nfc_tag_fix;                            /* vayu_nfc_tag_fix=1: NCI 1.0 tag read/write fixes */
static uint32_t nfc_fast_i2c;                           /* vayu_nfc_fast_i2c=1: 2 us half-bit (~250 kHz Fast-Mode I2C) */
static uint32_t nfc_hce_fast;                           /* vayu_nfc_hce_fast=1: skip 1 ms post-write sleep during active RF */
static uint32_t nfc_owner_fix;                          /* vayu_nfc_owner_fix=1: deterministic nfcd vs raw NCI arbitration */
static unsigned bridge_owner;
/* m07-f39 + n06-f38: vayu_nfc_rf_active_and_transit */
static volatile uint64_t bridge_last_abs;
static volatile bool bridge_rf_active;                  /* kept fast during active RF/Listen even when idle_ms=50 */
static uint8_t transit_selected;
void vayu_nfc_bridge_rf_active(bool active);
void
vayu_nfc_bridge_rf_active(bool active)
{
	__atomic_store_n(&bridge_rf_active, active, __ATOMIC_RELEASE);
	if (active) {
		bridge_last_abs = mach_absolute_time();
	}
}
static bool irq_is_fast(void);
static uint32_t nfc_tag_hce;                            /* vayu_nfc_tag_hce=MASK: the tag side, bit 0 read, 1 write, 2 card */
static uint32_t nfc_nci_user;                           /* vayu_nfc_nci_user=1: the raw NCI channel of userland */

#define TAG_HCE_READ            0x1                     /* bit 0: the read/write session after an activation */
#define TAG_HCE_WRITE           0x2                     /* bit 1: ... writes the Text record and reads it back */
#define TAG_HCE_CARD            0x4                     /* bit 2: the card's side answers the terminal */

static uint32_t nfc_rw;                                 /* vayu_nfc_tag_hce & TAG_HCE_READ */
static uint32_t nfc_ndef_write;                         /* vayu_nfc_tag_hce & TAG_HCE_WRITE */
static uint32_t nfc_hce;                                /* vayu_nfc_tag_hce & TAG_HCE_CARD */
static char nfc_text[96] = "HakiOS vayu";               /* vayu_nfc_text=TEXT: the Text record written, and the card's */
static uint8_t nfc_apdu[32];                            /* vayu_nfc_apdu=HEX: one command APDU for an ISO-DEP tag */
static unsigned nfc_apdu_length;
static bool nfc_step4_read_ok;                          /* a Type 2 tag was read in step 4 */
static bool nfc_step4_failed;                           /* the Type 2 read was attempted and failed */

/* ---- output ------------------------------------------------------------------------------------ */

/*
 * One line: the prefix, the caller's text, the kernel's log and the loader's. The loader reads
 * that log from another core, so the last line survives a kernel that dies mid-step.
 */
static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char text[300], line[320];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(text, sizeof(text), format, list);
	va_end(list);
	snprintf(line, sizeof(line), "vayu-nfc: %s", text);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {        /* (not on the way out: loader_return runs with interrupts off) */
		printf("%s", line);
	}
	return length;
}

/* ---- reading and writing ----------------------------------------------------------------------- */

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

/* A busy wait for the I2C half-bit (vayu_audio.c: spin_us). */
static void
spin_us(uint32_t us)
{
	uint64_t until;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &until);
	until += mach_absolute_time();
	while (mach_absolute_time() < until) {
	}
}

/* Milliseconds since a mach_absolute_time() stamp. */
static uint64_t
ms_since(uint64_t since)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
	return ns / NSEC_PER_MSEC;
}

/* ---- the pin windows --------------------------------------------------------------------------- */

static vm_offset_t north_i2c;           /* pins 39..40, ml_io_map(NORTH + 0x1000 * 39, 0x2000) */
static vm_offset_t north_ven;           /* pin 102,    ml_io_map(NORTH + 0x1000 * 102, 0x1000) */
static vm_offset_t east_nfc;            /* pins 47..48, ml_io_map(EAST + 0x1000 * 47, 0x2000) */

static vm_offset_t
pin_window(unsigned pin)
{
	switch (pin) {
	case PIN_SDA:
	case PIN_SCL:
		return north_i2c;
	case PIN_IRQ:
	case PIN_FIRM:
		return east_nfc;
	case PIN_VEN:
		return north_ven;
	}
	return 0;
}

static unsigned
pin_base(unsigned pin)
{
	if (pin == PIN_IRQ || pin == PIN_FIRM) {
		return PIN_IRQ;
	}
	if (pin == PIN_VEN) {
		return PIN_VEN;
	}
	return PIN_SDA;
}

static vm_offset_t
gpio_cfg(unsigned pin)                  /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
{
	return pin_window(pin) + TLMM_PIN_STRIDE * (pin - pin_base(pin));
}

static vm_offset_t
gpio_io(unsigned pin)                   /* bit 0 in, bit 1 out */
{
	return gpio_cfg(pin) + 4;
}

static bool
pin_high(unsigned pin)
{
	return (rd(gpio_io(pin)) & TLMM_IO_IN) != 0;
}

static unsigned
pin_function(unsigned pin)
{
	return (rd(gpio_cfg(pin)) >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK;
}

/* ---- I2C by hand (vayu_audio.c lines 208-336, with this bus's rules) ----------------------------- */

static uint32_t taken_cfg[2], taken_io[2];
static uint64_t i2c_deadline;           /* mach_absolute_time() past which a transaction gives up */
static bool i2c_late;
static volatile bool i2c_quiet;          /* step 3's long polling or the bridge: no per-transaction pin line */
static unsigned bus_fail_run;           /* bus_take() failures in a row */
static bool bus_dead;                   /* three in a row: the step stops */

static void
half_bit(void)
{
	spin_us(nfc_fast_i2c != 0 ? 2 : I2C_HALF_BIT_US); /* default 5 us (100 kHz); fast_i2c=1: 2 us (~250 kHz, PN553 400 kHz FM) */
}

/*
 * A line is pulled low (the pin drives 0) or let go (the pin is an input and the bus's pull-ups
 * raise it). Function 0 (GPIO); the pull bits are the ones found on the pin when it was taken
 * (this port's exception: pull bits preserved); only cfg bit 9 and io bit 1 are written.
 */
static void
line(unsigned pin, bool high)
{
	unsigned slot = (pin == PIN_SDA) ? 0 : 1;

	wr(gpio_io(pin), 0);            /* io bit 1 = 0; the input bit reads back */
	wr(gpio_cfg(pin), high ? (taken_cfg[slot] & ~TLMM_CFG_OE) : (taken_cfg[slot] | TLMM_CFG_OE));
}

static void
i2c_start(void)
{
	line(PIN_SDA, true);
	line(PIN_SCL, true);
	half_bit();
	line(PIN_SDA, false);
	half_bit();
	line(PIN_SCL, false);
	half_bit();
}

static void
i2c_stop(void)
{
	line(PIN_SDA, false);
	half_bit();
	line(PIN_SCL, true);
	half_bit();
	line(PIN_SDA, true);
	half_bit();
}

static bool
i2c_overdue(void)
{
	if (!i2c_late && mach_absolute_time() > i2c_deadline) {
		i2c_late = true;
	}
	return i2c_late;
}

static bool
i2c_bit(bool out)
{
	bool in;

	if (i2c_overdue()) {
		return true;            /* (reads as "not acknowledged": the transaction ends) */
	}

	line(PIN_SDA, out);
	half_bit();
	line(PIN_SCL, true);
	for (unsigned stretched = 0; !pin_high(PIN_SCL) && stretched < I2C_STRETCH_HALF_BITS; stretched++) {
		half_bit();
	}
	half_bit();
	in = pin_high(PIN_SDA);
	line(PIN_SCL, false);
	return in;
}

/* Returns true if the byte was acknowledged. */
static bool
i2c_write_byte(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		i2c_bit((byte >> bit) & 1);
	}
	return !i2c_bit(true);
}

static uint8_t
i2c_read_byte(bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)(byte << 1 | i2c_bit(true));
	}
	i2c_bit(!more);
	return byte;
}

/* A transaction's deadline: 10 ms + 200 us per byte (a byte takes ~100 us at 100 kHz; the slack covers preemption). */
static void
i2c_begin(unsigned bytes)
{
	uint64_t limit;

	nanoseconds_to_absolutetime(I2C_DEADLINE_US * NSEC_PER_USEC + (uint64_t)bytes * I2C_BYTE_US * NSEC_PER_USEC, &limit);
	i2c_deadline = mach_absolute_time() + limit;
	i2c_late = false;
}

static void
bus_failed(void)
{
	if (++bus_fail_run >= 3) {
		bus_dead = true;
		if (!i2c_quiet) {
			say("i2c: bus_take failed %u times in a row: stopping\n", bus_fail_run);
		}
	}
}

/* The two pins taken from the serial engine for one transaction. False if they are not GPIO or the bus is not at rest. */
static bool
bus_take(void)
{
	unsigned function_sda, function_scl;

	taken_cfg[0] = rd(gpio_cfg(PIN_SDA));
	taken_cfg[1] = rd(gpio_cfg(PIN_SCL));
	taken_io[0] = rd(gpio_io(PIN_SDA));
	taken_io[1] = rd(gpio_io(PIN_SCL));
	function_sda = (taken_cfg[0] >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK;
	function_scl = (taken_cfg[1] >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK;
	if (function_sda != 0 || function_scl != 0) {
		if (!i2c_quiet) {
			say("i2c: gpio%u function %u, gpio%u function %u: not taken (need function 0, loader vayu_nfc_pins=1)\n",
			    PIN_SDA, function_sda, PIN_SCL, function_scl);
		}
		bus_failed();
		return false;
	}
	line(PIN_SDA, true);
	line(PIN_SCL, true);
	half_bit();
	if (!pin_high(PIN_SDA) || !pin_high(PIN_SCL)) {
		if (!i2c_quiet) {
			say("i2c: the bus is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n",
			    PIN_SDA, pin_high(PIN_SDA), PIN_SCL, pin_high(PIN_SCL));
		}
		wr(gpio_io(PIN_SDA), taken_io[0] & TLMM_IO_OUT);
		wr(gpio_io(PIN_SCL), taken_io[1] & TLMM_IO_OUT);
		wr(gpio_cfg(PIN_SDA), taken_cfg[0]);
		wr(gpio_cfg(PIN_SCL), taken_cfg[1]);
		bus_failed();
		return false;
	}
	bus_fail_run = 0;
	return true;
}

static void
bus_give_back(void)
{
	wr(gpio_io(PIN_SDA), taken_io[0] & TLMM_IO_OUT);
	wr(gpio_io(PIN_SCL), taken_io[1] & TLMM_IO_OUT);
	wr(gpio_cfg(PIN_SDA), taken_cfg[0]);
	wr(gpio_cfg(PIN_SCL), taken_cfg[1]);
}

/* ---- logging the NCI packets ------------------------------------------------------------------- */

static void
hex_string(const uint8_t *bytes, unsigned count, char *out, size_t capacity, unsigned limit)
{
	size_t used = 0;
	unsigned shown = count < limit ? count : limit;

	out[0] = 0;
	for (unsigned i = 0; i < shown; i++) {
		int wrote;

		if (used + 4 >= capacity) {
			break;
		}
		wrote = snprintf(out + used, capacity - used, "%s%02x", i ? " " : "", bytes[i]);
		if (wrote < 0) {
			break;
		}
		used += (size_t)wrote;
	}
	if (shown < count && used + 5 < capacity) {
		snprintf(out + used, capacity - used, " ...");
	}
}

static volatile bool bridge_running;     /* (the bridge's, below) */

/*
 * Every packet, sent or received, as hex: at most 48 bytes, then "...". NFC-1: not while the
 * nfcd bridge runs with vayu_nfc_verbose=0; MiniAppleStockholm prints a summary instead.
 */
static void
log_packet(const char *direction, const uint8_t *bytes, unsigned count)
{
	static uint32_t packets;
	char shown[200];

	if (nfc_verbose == 0 && bridge_running) {
		return;
	}
	packets++;
	if (packets > NFC_LOG_ALWAYS && (packets % NFC_LOG_EVERY) != 0) {
		return;
	}
	hex_string(bytes, count, shown, sizeof(shown), NFC_SHOW_BYTES);
	say("%s %u: %s\n", direction, count, shown);
}

/* ---- the NCI decoders of sys/vayu_nfc_ndef.h (vayu_nfc_ndef=1) ---------------------------------- */

static uint32_t nfc_ndef;                       /* vayu_nfc_ndef=1: decode the RF notifications */
static uint8_t ndef_reset_layout;               /* the CORE_RESET_RSP's shape, for the NTF after it */

/*
 * vayu_nfc_ndef=1. Every RF management notification the chip sends is decoded by the shared,
 * host-tested parsers of sys/vayu_nfc_ndef.h and printed as one line: RF_DISCOVER_NTF (61 03,
 * the OID the nx reference got wrong -- report 04-camera-audio-haptics-sensors-nfc.md §3.5),
 * RF_INTF_ACTIVATED_NTF (61 05, with the UID, the SAK, the ATQA and the ATS) and RF_DEACTIVATE_NTF
 * (61 06). This is read-only: the packet is not changed, nothing is written to the chip, and with
 * vayu_nfc_ndef=0 (the default) not one line of this runs -- every other boot-arg of this driver
 * and of MiniAppleStockholm behaves exactly as it did in f30.
 *
 * The CORE_RESET_RSP is only noted here, for its shape: a three-octet payload is NCI 1.0's answer
 * and means the 60 00 that follows is the 1.0 notification, a one-octet payload is 2.0's. Step 2
 * decodes the notification itself, with that hint.
 */
static void
ndef_watch(const uint8_t *packet, unsigned length)
{
	char line[200];
	struct vndef_discover discover;
	struct vndef_activated activated;
	struct vndef_deactivate deactivate;

	if (nfc_ndef == 0 || packet == NULL || length < 3) {
		return;
	}
	if (vndef_frame_mt(packet) == 2 && vndef_frame_gid(packet) == VNDEF_GID_CORE &&
	    vndef_frame_oid(packet) == VNDEF_OID_CORE_RESET) {
		struct vndef_core_reset_rsp rsp;

		if (vndef_parse_core_reset_rsp(packet, length, &rsp)) {
			ndef_reset_layout = rsp.layout;
		}
		return;
	}
	if (vndef_parse_rf_discover_ntf(packet, length, &discover)) {
		(void)vndef_format_discover(line, sizeof(line), &discover);
		say("ndef: RF_DISCOVER_NTF (61 03): %s\n", line);
		return;
	}
	if (vndef_parse_rf_intf_activated_ntf(packet, length, &activated)) {
		(void)vndef_format_tag(line, sizeof(line), &activated);
		say("ndef: RF_INTF_ACTIVATED_NTF (61 05): %s\n", line);
		if (activated.tag.uid_length != 0 && activated.rf_protocol == VNDEF_PROTO_T2T) {
			say("ndef: a Type 2 tag: its NDEF is TLV 03h from page 4 on\n");
		} else if (activated.tag.uid_length != 0 &&
		    activated.rf_protocol == VNDEF_PROTO_ISO_DEP) {
			say("ndef: an ISO-DEP tag: its NDEF is the file E104h of the T4T application\n");
		}
		return;
	}
	if (vndef_parse_rf_deactivate_ntf(packet, length, &deactivate)) {
		say("ndef: RF_DEACTIVATE_NTF (61 06): type %u (%s), reason %#x\n", deactivate.type,
		    vndef_deactivate_name(deactivate.type), deactivate.reason);
	}
}

/* ---- the I2C transactions ---------------------------------------------------------------------- */

/*
 * START, 0x50, the bytes, STOP. On an address NACK up to three more attempts, 1 ms apart: a
 * PN553 in standby needs a wake-up (vendor nq-nci.c:331 has the 1 ms after every write).
 */
static bool
nfc_write(const uint8_t *bytes, unsigned count)
{
	bool answered = false, address_ok = false;

	if (count == 0 || count > nfc_frame_max || bus_dead) {
		return false;
	}
	for (unsigned attempt = 0; attempt < 4; attempt++) {
		if (attempt > 0) {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		i2c_begin(1 + count);
		if (!bus_take()) {
			return false;
		}
		i2c_start();
		address_ok = i2c_write_byte(NFC_ADDRESS_WRITE);
		answered = address_ok;
		for (unsigned i = 0; answered && i < count; i++) {
			answered = i2c_write_byte(bytes[i]);
		}
		i2c_stop();
		bus_give_back();
		if (!i2c_quiet) {
			say("i2c: write 0x28 <- %u bytes: %s; pins given back (cfg %#x/%#x)\n", count,
			    i2c_late ? "TIMED OUT" : answered ? "acknowledged" : address_ok ? "data not acknowledged" :
			    "address not acknowledged", rd(gpio_cfg(PIN_SDA)), rd(gpio_cfg(PIN_SCL)));
		}
		if (i2c_late) {
			say("i2c: write 0x28 <- %u bytes: deadline passed\n", count);
			return false;
		}
		if (answered) {
			log_packet("tx", bytes, count);
			if (nfc_hce_fast == 0 || !irq_is_fast()) {
				delay_for_interval(1, NSEC_PER_MSEC);   /* vendor nq-nci.c:331 */
			} else {
				spin_us(200);                           /* fast HCE window: stay inside EMV 38.66 ms FWT */
			}
			return true;
		}
		if (address_ok) {
			say("i2c: write 0x28 <- %u bytes: data not acknowledged\n", count);
			return false;
		}
		if (attempt < 3) {
			say("i2c: write 0x28: address not acknowledged, retry %u of 3 in 1 ms (NXP standby wake-up)\n",
			    attempt + 1);
		}
	}
	say("i2c: write 0x28: address not acknowledged after 4 attempts\n");
	return false;
}

/* START, 0x51, count bytes (ACK all but the last), STOP. */
static bool
nfc_read(uint8_t *bytes, unsigned count)
{
	bool answered;

	if (count == 0 || bus_dead) {
		return false;
	}
	i2c_begin(1 + count);
	if (!bus_take()) {
		return false;
	}
	i2c_start();
	answered = i2c_write_byte(NFC_ADDRESS_READ);
	for (unsigned i = 0; answered && i < count; i++) {
		bytes[i] = i2c_read_byte(i + 1 < count);
	}
	i2c_stop();
	bus_give_back();
	if (!i2c_quiet) {
		say("i2c: read 0x28 -> %u bytes: %s; pins given back (cfg %#x/%#x)\n", count,
		    i2c_late ? "TIMED OUT" : answered ? "acknowledged" : "not acknowledged",
		    rd(gpio_cfg(PIN_SDA)), rd(gpio_cfg(PIN_SCL)));
	}
	if (i2c_late) {
		if (!i2c_quiet) {
			say("i2c: read 0x28 -> %u bytes: deadline passed\n", count);
		}
		return false;
	}
	if (!answered && !i2c_quiet) {
		say("i2c: read 0x28 -> %u bytes: not acknowledged\n", count);
	}
	return answered;
}

/* ---- the IRQ and the receive path --------------------------------------------------------------- */

static bool
irq_high(void)
{
	return (rd(gpio_io(PIN_IRQ)) & TLMM_IO_IN) != 0;
}

/* ---- the fast look of the card-emulation window (vayu_nfc_listen=1) ---------------------------- */

/*
 * The plan (§2.4) wants a rising-edge interrupt on PIN_IRQ, as the vendor's nq-nci.c:1479 has it.
 * This port routes no peripheral line into the GIC (vayu_bt.c:1341, "polled (nothing routes the GIC
 * interrupt)"), and the TLMM's summary interrupt number is in none of the port's sources, so the
 * plan's own fallback runs instead: 500 us between the Listen activation and its deactivation, the
 * old 1-2 ms everywhere else. The line is only ever read here, as everywhere in this driver.
 */
static volatile bool irq_fast;                  /* inside a Listen 61 05 .. 61 06 */
static uint64_t irq_fast_until;                 /* the watchdog's stamp */

static void
irq_fast_open(void)
{
	uint64_t window;

	nanoseconds_to_absolutetime((uint64_t)IRQ_FAST_WATCHDOG_MS * NSEC_PER_MSEC, &window);
	irq_fast_until = mach_absolute_time() + window;
	irq_fast = true;
}

static bool
irq_is_fast(void)
{
	if (irq_fast && mach_absolute_time() > irq_fast_until) {
		irq_fast = false;               /* the watchdog: the slow sleep again */
	}
	return irq_fast;
}

static void
irq_fast_close(void)
{
	irq_fast = false;
}

/* How long to sleep between two looks at the line: 500 us in the window, 1 ms otherwise. */
static void
irq_sleep(void)
{
	if (irq_is_fast()) {
		delay_for_interval(IRQ_FAST_US, NSEC_PER_USEC);
	} else {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
}

/* Follow the window from the packets themselves: a Listen 61 05 opens it, 61 06 closes it. */
static void
irq_window_track(const uint8_t *packet, unsigned length)
{
	if ((nfc_listen == 0 && nfc_fastirq == 0) || length < 7) {
		return;
	}
	if (packet[0] == (NCI_MT_NTF | NCI_GID_RF) && packet[1] == 0x05) {
		if (packet[6] == NCI_TECH_A_LISTEN || packet[6] == NCI_TECH_B_LISTEN) {
			if (!irq_is_fast()) {
				say("listen: a terminal activated us: the IRQ line every %u us until 61 06 "
				    "(watchdog %u ms)\n", IRQ_FAST_US, IRQ_FAST_WATCHDOG_MS);
			}
			irq_fast_open();
		}
	} else if (packet[0] == (NCI_MT_NTF | NCI_GID_RF) && packet[1] == 0x06) {
		if (irq_is_fast()) {
			say("listen: deactivated: the 1 ms look again\n");
		}
		irq_fast_close();
	}
}

/*
 * Wait (1 ms at a time, 500 us while the card-emulation window is open) until the IRQ is high,
 * then read the 3-byte header and, if it says so, the payload in a second transaction. Returns the
 * total length, 0 on timeout or failure. Every packet is logged as "rx %u: ...".
 */
static unsigned
nfc_recv(uint8_t *packet, unsigned capacity, unsigned timeout_ms)
{
	uint8_t header[3];
	uint64_t start;
	unsigned length;

	if (capacity < 3) {
		return 0;
	}
	if (timeout_ms == 0 && !irq_high()) {
		return 0;               /* the bridge's poll: an IRQ that is already high is read at once */
	}
	start = mach_absolute_time();
	while (!irq_high()) {
		if (ms_since(start) >= timeout_ms) {
			return 0;
		}
		irq_sleep();
	}
	if (!nfc_read(header, 3)) {
		if (!i2c_quiet) {
			say("rx: the 3-byte header is not read\n");
		}
		return 0;
	}
	/*
	 * N13b: an idle or not-ready NXP controller reads back 0xff on I2C (the same "empty read"
	 * phTmlNfc_i2c and nxp-nci guard against with the IRQ). MT 4..7 is not NCI, and a length of
	 * 0xff from such a header would pull 255 more garbage bytes, so the header is dropped here.
	 */
	if ((header[0] >> 5) > 3) {
		if (!i2c_quiet) {
			say("rx: header %02x %02x %02x is not NCI (MT %u): empty read, dropped\n",
			    header[0], header[1], header[2], header[0] >> 5);
		}
		return 0;
	}
	length = header[2];
	if (3 + (unsigned)length > capacity) {
		if (!i2c_quiet) {
			say("rx: %u bytes do not fit the %u-byte buffer: dropped\n", 3 + length, capacity);
		}
		return 0;
	}
	memcpy(packet, header, 3);
	if (length > 0 && !nfc_read(packet + 3, length)) {
		if (!i2c_quiet) {
			say("rx: the %u-byte payload is not read\n", length);
		}
		return 0;
	}
	log_packet("rx", packet, 3 + length);
	irq_window_track(packet, 3 + length);
	ndef_watch(packet, 3 + length);         /* vayu_nfc_ndef=1: not a byte otherwise */
	return 3 + length;
}

/* Wait for one control message with this first byte and OID; anything else is logged and skipped. */
static unsigned
wait_rsp(uint8_t first, uint8_t oid, uint8_t *packet, unsigned capacity, unsigned timeout_ms)
{
	uint64_t start = mach_absolute_time();

	while (ms_since(start) < timeout_ms) {
		unsigned left = timeout_ms - (unsigned)ms_since(start);
		unsigned length = nfc_recv(packet, capacity, left < 100 ? left : 100);

		if (bus_dead) {
			return 0;
		}
		if (length == 0) {
			continue;
		}
		if (length >= 3 && packet[0] == first && packet[1] == oid) {
			return length;
		}
		say("waiting for %02x %02x: got %02x %02x (%u bytes), kept going\n", first, oid, packet[0],
		    packet[1], length);
	}
	return 0;
}

/* ---- the pins, step 1 -------------------------------------------------------------------------- */

static bool
ven_is_on(void)
{
	uint32_t cfg = rd(gpio_cfg(PIN_VEN)), io = rd(gpio_io(PIN_VEN));

	return ((cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK) == 0 && (cfg & TLMM_CFG_OE) != 0 &&
	    (io & TLMM_IO_OUT) != 0;
}

static const char *
firm_state(void)
{
	uint32_t cfg = rd(gpio_cfg(PIN_FIRM)), io = rd(gpio_io(PIN_FIRM));

	if (((cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK) != 0) {
		return "not low";
	}
	if (cfg & TLMM_CFG_OE) {
		return (io & TLMM_IO_OUT) ? "not low" : "low";
	}
	return (io & TLMM_IO_IN) ? "not low" : "input low";
}

/* FIRM is low both when driven low and when it is an input that reads low. */
static bool
firm_is_low(void)
{
	uint32_t cfg = rd(gpio_cfg(PIN_FIRM)), io = rd(gpio_io(PIN_FIRM));

	if (((cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK) != 0) {
		return false;
	}
	if (cfg & TLMM_CFG_OE) {
		return (io & TLMM_IO_OUT) == 0;
	}
	return (io & TLMM_IO_IN) == 0;
}

static bool
i2c_pins_are_gpio(void)
{
	return pin_function(PIN_SDA) == 0 && pin_function(PIN_SCL) == 0;
}

static int
step1(void)
{
	static const struct {
		unsigned pin;
		const char *name;
	} pins[] = {
		{ PIN_SDA, "SDA" }, { PIN_SCL, "SCL" }, { PIN_IRQ, "IRQ" }, { PIN_FIRM, "FIRM" },
		{ PIN_VEN, "VEN" },
	};
	char i2c[80];

	say("1: the PN553's pins, read-only\n");
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(gpio_cfg(pins[i].pin));
		uint32_t io = rd(gpio_io(pins[i].pin));
		unsigned function = (cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK;
		unsigned drive = (cfg >> TLMM_CFG_DRIVE_SHIFT) & TLMM_CFG_DRIVE_MASK;

		say("1: gpio%u (%s): cfg %#x: function %u, pull %u, %u mA, oe %u, out %u; io %#x: in %u\n",
		    pins[i].pin, pins[i].name, cfg, function, cfg & TLMM_CFG_PULL_MASK, (drive + 1) * 2,
		    (cfg >> 9) & 1, (io & TLMM_IO_OUT) ? 1 : 0, io, (io & TLMM_IO_IN) ? 1 : 0);
	}
	if (i2c_pins_are_gpio()) {
		snprintf(i2c, sizeof(i2c), "%s", "gpio (function 0)");
	} else {
		snprintf(i2c, sizeof(i2c), "function %u/%u (loader vayu_nfc_pins=1 not run)",
		    pin_function(PIN_SDA), pin_function(PIN_SCL));
	}
	say("1: ven %s, firm %s, irq %s, i2c pins %s\n", ven_is_on() ? "on" : "off", firm_state(),
	    irq_high() ? "high" : "low", i2c);

	return 0;
}

/* ---- step 2: NCI core -------------------------------------------------------------------------- */

static const char *
nci_version_name(uint8_t version)
{
	switch (version) {
	case 0x10: return "1.0";
	case 0x11: return "1.1";
	case 0x20: return "2.0";
	}
	return "unknown";
}

static unsigned nci_max_control_payload = 255;  /* kept for later, from CORE_INIT_RSP */

/*
 * CORE_INIT_RSP, NCI 2.x layout: status (1), NFCC features (4), max logical connections (1),
 * max routing table size (2), max control packet payload (1).  The 1.x response has the RF
 * interface list in between and is decoded in step2() itself.
 */
static void
keep_max_control_payload(const uint8_t *packet)
{
	if (packet[2] >= 9) {
		nci_max_control_payload = packet[11];   /* payload[8] */
	}
}

/* ---- step 2's Listen parameters (vayu_nfc_listen=1) -------------------------------------------- */

/*
 * One CORE_SET_CONFIG_CMD: 20 02, the payload length, the number of parameters, then id, length,
 * value for each. True when the chip answered 40 02 with status 0x00.
 */
struct nci_param {
	uint8_t id;
	uint8_t length;
	const uint8_t *value;
};

static bool
nfc_set_config_values(const struct nci_param *params, unsigned count, const char *what)
{
	uint8_t command[4 + 255], packet[NFC_BUF];
	unsigned used = 4, length;
	uint8_t status;

	if (count == 0) {
		return false;
	}
	command[0] = 0x20;
	command[1] = 0x02;
	command[3] = (uint8_t)count;
	for (unsigned i = 0; i < count; i++) {
		if (params[i].length == 0 || used + 2 + params[i].length > sizeof(command)) {
			say("2: CORE_SET_CONFIG_CMD (%s): parameter %#x does not fit\n", what, params[i].id);
			return false;
		}
		command[used++] = params[i].id;
		command[used++] = params[i].length;
		memcpy(command + used, params[i].value, params[i].length);
		used += params[i].length;
	}
	command[2] = (uint8_t)(used - 3);
	if (!nfc_write(command, used)) {
		say("2: CORE_SET_CONFIG_CMD (%s) is not sent%s\n", what,
		    bus_dead ? " (the bus failed 3 times in a row)" : "");
		return false;
	}
	length = wait_rsp(NCI_MT_RSP | NCI_GID_CORE, 0x02, packet, sizeof(packet), 100);
	if (length < 4) {
		say("2: CORE_SET_CONFIG_CMD (%s): no response within 100 ms\n", what);
		return false;
	}
	status = packet[3];
	if (status != 0x00) {
		say("2: CORE_SET_CONFIG_CMD (%s): status %#x\n", what, status);
		return false;
	}
	return true;
}

static bool
nfc_set_config(const uint8_t (*params)[2], unsigned count, const char *what)
{
	struct nci_param list[4];
	uint8_t values[4];

	if (count == 0 || count > 4) {
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		values[i] = params[i][1];
		list[i].id = params[i][0];
		list[i].length = 1;
		list[i].value = &values[i];
	}
	return nfc_set_config_values(list, count, what);
}

static int
nfc_listen_configure(void)
{
	uint8_t sel = LA_SEL_INFO_ISO_DEP, fwi = (uint8_t)nfc_hce_fwi, rf_one = 0x01;
	const struct nci_param selected[2] = {
		{ NCI_PARAM_LA_SEL_INFO, 1, &sel },
		{ NCI_PARAM_LI_FWI, 1, &fwi },
	};
	const struct nci_param timing[1] = { { NCI_PARAM_LI_FWI, 1, &fwi } };
	const struct nci_param field[1] = { { NCI_PARAM_RF_FIELD_INFO, 1, &rf_one } };

	if (!nfc_set_config_values(selected, 2, "LA_SEL_INFO, LI_FWI") &&
	    !nfc_set_config_values(timing, 1, "LI_FWI")) {
		return -1;
	}
	if (nfc_hce_atqa_length != 0) {
		const struct nci_param atqa[1] = {
			{ NCI_PARAM_LA_BIT_FRAME_SDD, (uint8_t)nfc_hce_atqa_length, nfc_hce_atqa },
		};
		if (!nfc_set_config_values(atqa, 1, "LA_BIT_FRAME_SDD")) {
			say("2: listen: chip refused ATQA; reader sees chip default\n");
		}
	}
	if (nfc_hce_uid_length != 0) {
		const struct nci_param uid[1] = {
			{ NCI_PARAM_LA_NFCID1, (uint8_t)nfc_hce_uid_length, nfc_hce_uid },
		};
		if (!nfc_set_config_values(uid, 1, "LA_NFCID1")) {
			say("2: listen: chip refused UID (%u bytes); reader sees chip default\n", nfc_hce_uid_length);
			nfc_hce_uid_length = 0;
		}
	}
	if (!nfc_set_config_values(field, 1, "RF_FIELD_INFO")) {
		say("2: listen: RF_FIELD_INFO is refused: no 61 07 field notifications (not fatal)\n");
	}
	say("2: listen: LI_FWI %#x (FWT %u us), LA_SEL_INFO %#x, UID %u byte(s), Listen-A only\n",
	    fwi, FWT_US(fwi), LA_SEL_INFO_ISO_DEP, nfc_hce_uid_length);
	return 0;
}

static int
step2(void)
{
	uint8_t packet[NFC_BUF];
	uint8_t version = 0, status;
	unsigned length, interfaces = 0;
	bool have_version = false;
	uint64_t start;

	say("2: NCI core\n");

	/* 1. Drain what the loader or the chip left behind: at most four packets. */
	for (unsigned i = 0; i < 4 && irq_high(); i++) {
		length = nfc_recv(packet, sizeof(packet), 100);
		if (length == 0) {
			break;
		}
		say("2: left over: %u bytes\n", length);
	}
	if (bus_dead) {
		say("2: the I2C bus failed 3 times in a row: stopping\n");
		return -1;
	}

	/* 2. CORE_RESET_CMD, keep configuration. */
	{
		static const uint8_t command[] = { 0x20, 0x00, 0x01, 0x00 };

		if (!nfc_write(command, sizeof(command))) {
			say("2: CORE_RESET_CMD is not sent%s\n", bus_dead ? " (the bus failed 3 times in a row)" : "");
			return -1;
		}
	}
	length = wait_rsp(NCI_MT_RSP | NCI_GID_CORE, 0x00, packet, sizeof(packet), 100);
	if (length < 4 || packet[2] < 1) {
		say("2: CORE_RESET_CMD: no response within 100 ms%s\n", bus_dead ? " (the bus failed 3 times)" : "");
		return -1;
	}
	status = packet[3];
	if (status != 0x00) {
		say("2: CORE_RESET_RSP: status %#x: failed\n", status);
		return -1;
	}
	if (packet[2] == 3) {
		/* 40 00 03 ss vv cc: NCI 1.0 style. */
		version = packet[4];
		have_version = true;
		say("2: CORE_RESET_RSP: status %#x, NCI version %#x (%s), configuration %#x\n", status, version,
		    nci_version_name(version), packet[5]);
	} else if (packet[2] == 1) {
		/* 40 00 01 ss, then a 60 00 ... in NCI 2.0 style. */
		say("2: CORE_RESET_RSP: status %#x, NCI 2.0 style; collecting notifications for 50 ms\n", status);
	} else {
		char shown[200];

		hex_string(packet, length, shown, sizeof(shown), NFC_SHOW_BYTES);
		say("2: CORE_RESET_RSP: %u-byte payload, not decoded: %s\n", packet[2], shown);
	}

	/* Further packets for 50 ms: the 2.0-style NTF, or NXP vendor notifications. */
	start = mach_absolute_time();
	while (ms_since(start) < 50) {
		length = nfc_recv(packet, sizeof(packet), 10);
		if (bus_dead) {
			say("2: the I2C bus failed 3 times in a row: stopping\n");
			return -1;
		}
		if (length == 0) {
			continue;
		}
		/*
		 * vayu_nfc_ndef=1: the notification is decoded by sys/vayu_nfc_ndef.h, which knows
		 * that NCI 2.0 puts Status, Trigger and Configuration Status in front of the NCI
		 * Version -- the four octets the branch below reads one early (report
		 * 04-camera-audio-haptics-sensors-nfc.md §3.6). The layout comes from the RSP that
		 * ndef_watch() saw a moment ago. With vayu_nfc_ndef=0 all of this is skipped and the
		 * branch below runs exactly as it does in f30.
		 */
		if (nfc_ndef != 0 && packet[0] == (NCI_MT_NTF | NCI_GID_CORE) && packet[1] == 0x00) {
			struct vndef_core_reset reset;

			if (vndef_parse_core_reset_ntf(packet, length, ndef_reset_layout, &reset)) {
				char line[200];

				version = reset.version;
				have_version = true;
				(void)vndef_format_core_reset(line, sizeof(line), &reset);
				say("2: CORE_RESET_NTF: %s\n", line);
				continue;
			}
		}
		if (length >= 8 && packet[0] == (NCI_MT_NTF | NCI_GID_CORE) && packet[1] == 0x00 &&
		    packet[2] >= 5) {
			unsigned info_length = packet[7];
			unsigned available = packet[2] - 5;
			char shown[200];

			if (info_length > available) {
				info_length = available;
			}
			version = packet[5];
			have_version = true;
			hex_string(packet + 8, info_length, shown, sizeof(shown), NFC_SHOW_BYTES);
			say("2: CORE_RESET_NTF: trigger %#x, configuration %#x, NCI version %#x (%s), "
			    "manufacturer %#x, info %u bytes: %s\n", packet[3], packet[4], version,
			    nci_version_name(version), packet[6], info_length, shown);
		} else {
			say("2: another packet during the reset's 50 ms: %u bytes\n", length);
		}
	}
	if (!have_version) {
		say("2: no NCI version was reported: CORE_INIT is not sent\n");
		return -1;
	}

	/* 3. CORE_INIT_CMD: 20 01 02 00 00 for 2.x, 20 01 00 for 1.x. */
	{
		static const uint8_t init_1x[] = { 0x20, 0x01, 0x00 };
		static const uint8_t init_2x[] = { 0x20, 0x01, 0x02, 0x00, 0x00 };
		bool two = (version >> 4) >= 2;
		const uint8_t *command = two ? init_2x : init_1x;
		unsigned command_length = two ? sizeof(init_2x) : sizeof(init_1x);

		if (!nfc_write(command, command_length)) {
			say("2: CORE_INIT_CMD is not sent%s\n", bus_dead ? " (the bus failed 3 times in a row)" : "");
			return -1;
		}
	}
	length = wait_rsp(NCI_MT_RSP | NCI_GID_CORE, 0x01, packet, sizeof(packet), 100);
	if (length < 4 || packet[2] < 1) {
		say("2: CORE_INIT_CMD: no response within 100 ms%s\n", bus_dead ? " (the bus failed 3 times)" : "");
		return -1;
	}
	status = packet[3];
	if (status != 0x00) {
		say("2: CORE_INIT_RSP: status %#x: failed\n", status);
		return -1;
	}
	if ((version >> 4) >= 2) {
		char shown[200];

		keep_max_control_payload(packet);
		hex_string(packet + 3, packet[2], shown, sizeof(shown), NFC_SHOW_BYTES);
		say("2: NCI 2.%u, CORE_INIT_RSP payload: %s\n", version & 0xf, shown);
	} else if (length >= 9) {
		char shown[200];

		interfaces = packet[8];
		if (length < 20 + interfaces) {
			hex_string(packet + 3, packet[2], shown, sizeof(shown), NFC_SHOW_BYTES);
			say("2: CORE_INIT_RSP: %u bytes is short for %u RF interfaces: %s\n", length, interfaces, shown);
		} else {
			static char list[100];
			size_t used = 0;
			unsigned manufacturer, hardware, rom, firmware_major, firmware_minor, maximum;

			for (unsigned i = 0; i < interfaces; i++) {
				int wrote = snprintf(list + used, sizeof(list) - used, "%s%#x", i ? ", " : "",
				    packet[9 + i]);

				if (wrote < 0) {
					break;
				}
				used += (size_t)wrote;
				if (used >= sizeof(list)) {
					break;
				}
			}
			/* NCI 1.0: [status][NFCC features 4][n][interfaces n][max logical 1]
			 * [max routing table 2][max control packet payload 2][max large parameter 2]
			 * [manufacturer 1][specific]. Both of the two-byte fields are read as two bytes;
			 * the first form of this line took packet[12 + n] alone, i.e. the low byte of a
			 * 16-bit field, and this PN553 reports ff 02: 767 was read as 255.
			 */
			maximum = (unsigned)(packet[12 + interfaces] | (packet[13 + interfaces] << 8));
			manufacturer = packet[15 + interfaces];
			hardware = packet[16 + interfaces];
			rom = packet[17 + interfaces];
			firmware_major = packet[18 + interfaces];
			firmware_minor = packet[19 + interfaces];
			nci_max_control_payload = maximum;
			say("2: NCI %u.%u, manufacturer %#x, hw %#x rom %#x fw %02x.%02x, rf interfaces: %s\n",
			    version >> 4, version & 0xf, manufacturer, hardware, rom, firmware_major,
			    firmware_minor, list[0] ? list : "none");
			/*
			 * iOS's NXP stack maps the hardware byte to a platform group and compares the 2F 19
			 * answer with that group's firmware-interface version; its table (hw 6..8 -> 1,
			 * 0x42 -> 0x15, 0xa2..0xa4 -> 0x22, 0xb1/0xb2/0xba -> 0x26) is what the bridge
			 * (iokit/Kernel/MiniAppleStockholm.cpp) answers from. The PN553's own 0x41 is in none of
			 * its groups, so a run that wants nfcd past that check shows it another byte and keeps
			 * it for the whole handshake; this line is the chip's own report, next to the bridge's.
			 */
			say("2: hw 0x%02x is the PN553's own byte, fw %02x.%02x; the group iOS's stack answers "
			    "2F 19 for is the byte nfcd is shown (vayu_nfc_hwspoof, vayu_nfc_hwbyte)\n",
			    hardware, firmware_major, firmware_minor);
		}
	} else {
		char shown[200];

		hex_string(packet + 3, packet[2], shown, sizeof(shown), NFC_SHOW_BYTES);
		say("2: CORE_INIT_RSP: %u bytes, too short to decode: %s\n", packet[2], shown);
	}
	say("2: max control packet payload %u\n", nci_max_control_payload);

	/* 4. NXP proprietary extension on: 2F 02 00 (libnfc-nxp.conf:59 NXP_ACT_PROP_EXTN). */
	{
		static const uint8_t command[] = { 0x2F, 0x02, 0x00 };
		char shown[200];

		if (!nfc_write(command, sizeof(command))) {
			say("2: NXP_ACT_PROP_EXTN is not sent (not fatal)\n");
		} else {
			length = wait_rsp(NCI_MT_RSP | NCI_GID_PROP, 0x02, packet, sizeof(packet), 100);
			if (length == 0) {
				say("2: NXP_ACT_PROP_EXTN: no response within 100 ms (not fatal)\n");
			} else {
				hex_string(packet, length, shown, sizeof(shown), NFC_SHOW_BYTES);
				say("2: NXP_ACT_PROP_EXTN: %u bytes: %s\n", length, shown);
			}
		}
	}
	/* 5. The Listen parameters (plan §2.2), when vayu_nfc_listen=1 asks for the card's side. */
	if (nfc_listen && nfc_listen_configure() < 0) {
		say("2: the Listen parameters are not accepted: EMV L1 cannot hold without LI_FWI, stopping\n");
		return -1;
	}
	if (bus_dead) {
		say("2: the I2C bus failed 3 times in a row: stopping\n");
		return -1;
	}
	say("2: core up\n");
	return 0;
}

/* ---- tags -------------------------------------------------------------------------------------- */

struct tag_info {
	uint8_t tech;
	uint8_t protocol;
	uint8_t uid[10];
	unsigned uid_length;
	bool reverse_uid;               /* NFC-V: the UID is printed MSB first */
	bool have_sak;
	uint8_t sak;
	uint8_t atqa[2];
	uint8_t dsfid;
};

static const char *
tech_name(uint8_t tech)
{
	switch (tech) {
	case NCI_TECH_A: return "NFC-A poll";
	case NCI_TECH_B: return "NFC-B poll";
	case NCI_TECH_F: return "NFC-F poll";
	case NCI_TECH_V: return "NFC-V poll";
	case NCI_TECH_A_LISTEN: return "NFC-A listen";
	case NCI_TECH_B_LISTEN: return "NFC-B listen";
	}
	return "unknown";
}

static const char *
protocol_name(uint8_t protocol)
{
	static char unknown[16];

	switch (protocol) {
	case 0x01: return "T1T";
	case 0x02: return "T2T";
	case 0x03: return "T3T";
	case 0x04: return "ISO-DEP";
	case 0x05: return "NFC-DEP";
	case 0x06: return "T5T";
	case 0x80: return "MIFARE Classic";
	}
	snprintf(unknown, sizeof(unknown), "%#x", protocol);
	return unknown;
}

/*
 * Decode the technology-specific parameters of an activation or a discovery notification.
 * Every index is checked against the received length; false means "print the raw bytes".
 */
static bool
tag_decode(uint8_t tech, const uint8_t *parameters, unsigned length, struct tag_info *info)
{
	memset(info, 0, sizeof(*info));
	info->tech = tech;
	switch (tech) {
	case NCI_TECH_A: {
		unsigned id_length, offset, sel_length;

		/* SENS_RES (2), NFCID1 length (1), NFCID1, SEL_RES length (1), SEL_RES. */
		if (length < 3) {
			return false;
		}
		info->atqa[0] = parameters[0];
		info->atqa[1] = parameters[1];
		id_length = parameters[2];
		if (id_length > sizeof(info->uid) || 3 + id_length > length) {
			return false;
		}
		info->uid_length = id_length;
		memcpy(info->uid, parameters + 3, id_length);
		offset = 3 + id_length;
		if (offset >= length) {
			return false;
		}
		sel_length = parameters[offset];
		if (sel_length >= 1 && offset + 1 < length) {
			info->have_sak = true;
			info->sak = parameters[offset + 1];
		}
		return info->uid_length != 0;
	}
	case NCI_TECH_B: {
		unsigned res_length;

		/* SENSB_RES length (1), SENSB_RES: byte 0 is 0x50, bytes 1-4 the PUPI/NFCID0. */
		if (length < 1) {
			return false;
		}
		res_length = parameters[0];
		if (res_length < 5 || 1 + res_length > length || parameters[1] != 0x50) {
			return false;
		}
		info->uid_length = 4;
		memcpy(info->uid, parameters + 2, 4);
		return true;
	}
	case NCI_TECH_F: {
		unsigned res_length;

		/* Bit rate (1), SENSF_RES length (1), SENSF_RES (byte 0 = 0x01, NFCID2 = bytes 1..8). */
		if (length < 2) {
			return false;
		}
		res_length = parameters[1];
		if (res_length < 1 || 2 + res_length > length) {
			return false;
		}
		if (parameters[2] == 0x01 && res_length >= 9) {
			info->uid_length = 8;
			memcpy(info->uid, parameters + 3, 8);
			return true;
		}
		return false;
	}
	case NCI_TECH_V:
		/* RES_FLAG (1), DSFID (1), UID (8 bytes). */
		if (length < 10) {
			return false;
		}
		info->dsfid = parameters[1];
		info->uid_length = 8;
		memcpy(info->uid, parameters + 2, 8);
		info->reverse_uid = true;
		return true;
	}
	return false;
}

static void
format_uid(char *out, size_t capacity, const struct tag_info *info)
{
	size_t used = 0;

	if (info->uid_length == 0) {
		snprintf(out, capacity, "-");
		return;
	}
	out[0] = 0;
	for (unsigned i = 0; i < info->uid_length; i++) {
		unsigned index = info->reverse_uid ? info->uid_length - 1 - i : i;
		int wrote;

		if (used + 4 >= capacity) {
			break;
		}
		wrote = snprintf(out + used, capacity - used, "%s%02x", i ? " " : "", info->uid[index]);
		if (wrote < 0) {
			break;
		}
		used += (size_t)wrote;
	}
}

/* The task's line ends in "(sak %#x atqa %02x%02x)"; other technologies have neither. */
static void
format_extra(char *out, size_t capacity, const struct tag_info *info)
{
	snprintf(out, capacity, " (sak %#x atqa %02x%02x)",
	    info->have_sak ? info->sak : 0, info->atqa[0], info->atqa[1]);
}

/* The last UIDs printed, for the 5-second duplicate rule. */
#define RECENT_UID_COUNT        16
#define DISTINCT_UID_COUNT      32

static struct {
	uint8_t uid[10];
	unsigned length;
	uint64_t when;
} recent_uids[RECENT_UID_COUNT];
static unsigned recent_next;

static struct {
	uint8_t uid[10];
	unsigned length;
} distinct_uids[DISTINCT_UID_COUNT];
static unsigned distinct_seen;

static bool
uid_recently_printed(const struct tag_info *info)
{
	for (unsigned i = 0; i < RECENT_UID_COUNT; i++) {
		if (recent_uids[i].length == info->uid_length && info->uid_length != 0 &&
		    memcmp(recent_uids[i].uid, info->uid, info->uid_length) == 0 &&
		    ms_since(recent_uids[i].when) < 5000) {
			return true;
		}
	}
	return false;
}

static void
uid_remember(const struct tag_info *info)
{
	recent_uids[recent_next].length = info->uid_length;
	memcpy(recent_uids[recent_next].uid, info->uid, info->uid_length);
	recent_uids[recent_next].when = mach_absolute_time();
	recent_next = (recent_next + 1) % RECENT_UID_COUNT;
}

/* True the first time this UID is seen in the whole run. */
static bool
uid_first_seen(const struct tag_info *info)
{
	if (info->uid_length == 0) {
		return false;
	}
	for (unsigned i = 0; i < distinct_seen; i++) {
		if (distinct_uids[i].length == info->uid_length &&
		    memcmp(distinct_uids[i].uid, info->uid, info->uid_length) == 0) {
			return false;
		}
	}
	if (distinct_seen < DISTINCT_UID_COUNT) {
		distinct_uids[distinct_seen].length = info->uid_length;
		memcpy(distinct_uids[distinct_seen].uid, info->uid, info->uid_length);
		distinct_seen++;
	}
	return true;
}

/* ---- the activation remembered for step 4 ------------------------------------------------------ */

static struct {
	bool valid;
	uint8_t discovery_id;
	uint8_t interface;
	uint8_t protocol;
	uint8_t tech;
	uint8_t credits;
	uint8_t max_payload;            /* RF_INTF_ACTIVATED_NTF's packet[7]: one data packet's ceiling */
} activation;
static unsigned nci_credits;

static void
update_credits(const uint8_t *packet, unsigned length)
{
	if (length >= 6) {              /* 60 06 03 entries, conn id, credits */
		nci_credits = packet[5];
	} else if (length >= 5) {
		nci_credits = packet[4];
	}
}

/* ---- step 4: one READ of a Type 2 tag ---------------------------------------------------------- */

/*
 * Is this a data packet on the static RF connection? NCI 1.0 §3.4.2 puts the connection id in
 * byte 0 ([MT 000][PBF][conn id]), and byte 1 is RFU -- 0 on every NCI 1.0 data packet, so the
 * old test byte 1 == 0 passed packets of every connection and byte 0 == 0x00 only a single
 * frame. Connection 0, the static RF one, is (byte 0 & 0xef) == 0x00: 0x00 for one frame and
 * 0x10 for a PBF = 1 segment of a longer answer (VAYU_NFC_PAY_PLAN_v2.md §2.1, defect 1; the
 * bridge's filter does the same under vayu_nfc_connid, MiniAppleStockholm.cpp nciDataStaticRf).
 * With vayu_nfc_tag_fix=0 this is exactly the base's test.
 */
static bool
tag_data_packet(const uint8_t *packet)
{
	if (nfc_tag_fix != 0) {
		return (packet[0] & 0xef) == 0x00;
	}
	return packet[0] == NCI_MT_DATA && packet[1] == 0x00;
}

/*
 * 00 00 02 30 04: connection 0, a two-byte command, READ (0x30) page 4. The answer is a data
 * packet 00 00 len <16 bytes> status. Nothing but a READ is ever sent to a tag.
 */
static int
step4_read(void)
{
	static const uint8_t command[] = { 0x00, 0x00, 0x02, T2T_READ_PAGE4, 0x04 };
	uint8_t packet[NFC_BUF];
	uint64_t start;

	say("4: Type 2 tag: READ page 4 (16 bytes, read-only)\n");
	if (nci_credits == 0) {
		say("4: the chip reports no credits for the static RF connection\n");
		return -1;
	}
	if (!nfc_write(command, sizeof(command))) {
		say("4: the READ is not sent%s\n", bus_dead ? " (the bus failed 3 times in a row)" : "");
		return -1;
	}
	start = mach_absolute_time();
	while (ms_since(start) < 100) {
		unsigned length = nfc_recv(packet, sizeof(packet), 10);

		if (bus_dead) {
			say("4: the I2C bus failed 3 times in a row: stopping\n");
			return -1;
		}
		if (length == 0) {
			continue;
		}
		if (length >= 4 && packet[0] == (NCI_MT_NTF | NCI_GID_CORE) && packet[1] == 0x06) {
			update_credits(packet, length);
			continue;
		}
		if (length >= 4 && tag_data_packet(packet)) {
			unsigned payload = packet[2];
			char shown[100], ascii[17];

			if (payload < 17 || length < 3 + 17) {
				if (nfc_tag_fix != 0 && (packet[0] & 0x10) != 0) {
					say("4: the READ's answer comes in PBF = 1 segments (%u bytes here); "
					    "this probe does not join them\n", payload);
					return -1;
				}
				say("4: a data packet of %u bytes is too short for 16 bytes and a status\n", payload);
				return -1;
			}
			for (unsigned i = 0; i < 16; i++) {
				ascii[i] = (packet[3 + i] >= 0x20 && packet[3 + i] <= 0x7e) ? (char)packet[3 + i] : '.';
			}
			ascii[16] = 0;
			hex_string(packet + 3, 16, shown, sizeof(shown), 16);
			say("4: page 4: %s | %s | status %#x\n", shown, ascii, packet[19]);
			return packet[19] == 0x00 ? 1 : -1;
		}
		if (nfc_tag_fix != 0 && (packet[0] >> 5) == 0) {
			say("4: a data packet on conn %u (byte 0 %02x), not the static RF connection\n",
			    packet[0] & 0x0f, packet[0]);
			continue;
		}
		say("4: another packet while the READ is out: %u bytes\n", length);
	}
	say("4: no data within 100 ms\n");
	return -1;
}

/*
 * The event channel's publisher: the tag and card sessions announce what they found through it, and
 * its own section is far below.
 */
static void nfc_event_publish(const char *format, ...) __printflike(1, 2);
static unsigned nfc_parse_hex(const char *text, uint8_t *out, unsigned capacity);

/* ---- NDEF: the message a tag carries (NFC Forum NDEF 1.0) -------------------------------------- */

/*
 * No file in this tree carries an NDEF codec (the CoreNFC applications talk to nfcd, which has
 * Apple's own), so the records are encoded and walked here. The constants are NFC Forum NDEF 1.0's
 * and the RTDs' own: TNF values, the MB/ME/CF/SR/IL flags of a record header, the Text record's
 * status byte and the URI record's identifier-code table. Nothing here touches the chip.
 */

#define NDEF_MAX                1024
#define NDEF_LANGUAGE           "en"            /* the Text record's language code */
#define NDEF_TEXT_MAX           250             /* the longest text one record carries here */
#define NDEF_URI_MAX            250

#define NDEF_MB                 0x80            /* first record of the message */
#define NDEF_ME                 0x40            /* last record of the message */
#define NDEF_CF                 0x20            /* chunked record: refused, see ndef_record() */
#define NDEF_SR                 0x10            /* short record: a one-byte payload length */
#define NDEF_IL                 0x08            /* the record carries an id */
#define NDEF_TNF_MASK           0x07

#define NDEF_TNF_EMPTY          0x00
#define NDEF_TNF_WELL_KNOWN     0x01
#define NDEF_TNF_MIME           0x02
#define NDEF_TNF_ABSOLUTE_URI   0x03
#define NDEF_TNF_EXTERNAL       0x04
#define NDEF_TNF_UNKNOWN        0x05
#define NDEF_TNF_RESERVED       0x07

struct ndef_record {
	uint8_t flags;
	uint8_t tnf;
	uint8_t type_length;
	uint8_t id_length;
	unsigned payload_length;
	unsigned type_at;
	unsigned payload_at;
};

/*
 * The URI identifier codes of the URI record type (NFC Forum URI RTD, the table at the end of it):
 * one byte, then the rest of the URI as text.
 */
#define NDEF_URI_CODES          0x24

static const char * const ndef_uri_prefix[NDEF_URI_CODES] = {
	"", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:",
	"ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://", "smb://", "nfs://",
	"ftp://", "dav://", "news:", "telnet://", "imap:", "rtsp://", "urn:", "pop:", "sip:",
	"sips:", "tftp:", "btspp://", "btl2cap://", "btgoep://", "tcpobex://", "irdaobex://",
	"file://", "urn:epc:id:", "urn:epc:tag:", "urn:epc:pat:", "urn:epc:raw:", "urn:epc:",
	"urn:nfc:",
};

/*
 * One record at `at`: its header, its type, its id and where its payload is. *next is the first
 * byte of the record after it. False on anything the message cannot mean: a length past its end,
 * the reserved TNF, or a record set (CF) -- no payload in the field is chunked here.
 */
static bool
ndef_record(const uint8_t *message, unsigned length, unsigned at, struct ndef_record *record,
    unsigned *next)
{
	unsigned header = 3;

	if (at + 3 > length) {
		return false;
	}
	record->flags = message[at];
	record->tnf = message[at] & NDEF_TNF_MASK;
	record->type_length = message[at + 1];
	if ((record->flags & NDEF_CF) != 0 || record->tnf == NDEF_TNF_RESERVED) {
		return false;
	}
	if ((record->flags & NDEF_SR) != 0) {
		record->payload_length = message[at + 2];
	} else {
		if (at + 6 > length) {
			return false;
		}
		record->payload_length = (unsigned)message[at + 2] << 24 | (unsigned)message[at + 3] << 16 |
		    (unsigned)message[at + 4] << 8 | (unsigned)message[at + 5];
		header = 6;
	}
	record->id_length = 0;
	if ((record->flags & NDEF_IL) != 0) {
		if (at + header + 1 > length) {
			return false;
		}
		record->id_length = message[at + header];
		header++;
	}
	record->type_at = at + header;
	record->payload_at = record->type_at + record->type_length + record->id_length;
	if (record->payload_at + record->payload_length > length) {
		return false;
	}
	*next = record->payload_at + record->payload_length;
	return true;
}

/* A payload as one log line can carry it: printable bytes as themselves, the rest as '.'. */
static void
ndef_escape(const uint8_t *bytes, unsigned length, char *out, size_t capacity)
{
	size_t used = 0;

	out[0] = 0;
	for (unsigned i = 0; i < length; i++) {
		uint8_t byte = bytes[i];

		if (used + 3 >= capacity) {
			break;
		}
		if (byte == '"' || byte == '\\') {
			out[used++] = '\\';
			out[used++] = (char)byte;
		} else if (byte >= 0x20 && byte < 0x7f) {
			out[used++] = (char)byte;
		} else if (byte >= 0x80) {
			out[used++] = (char)byte;       /* UTF-8: the bytes are shown as they came */
		} else {
			out[used++] = '.';
		}
		out[used] = 0;
	}
}

/* A Text record's payload: the status byte (UTF-16 flag, language length), the language, the text. */
static int
ndef_text_payload(const uint8_t *payload, unsigned length, char *out, size_t capacity)
{
	unsigned language;

	if (length < 1) {
		return -1;
	}
	if ((payload[0] & 0x80) != 0) {
		snprintf(out, capacity, "UTF-16, %u bytes", length - 1);
		return 0;
	}
	language = payload[0] & 0x3f;
	if (1 + language > length) {
		return -1;
	}
	ndef_escape(payload + 1 + language, length - 1 - language, out, capacity);
	return 0;
}

/* A URI record's payload: the identifier code, then the rest of the URI. */
static int
ndef_uri_payload(const uint8_t *payload, unsigned length, char *out, size_t capacity)
{
	char rest[160];

	if (length < 1) {
		return -1;
	}
	if (payload[0] >= NDEF_URI_CODES) {
		ndef_escape(payload + 1, length - 1, rest, sizeof(rest));
		snprintf(out, capacity, "(code %#x) %s", payload[0], rest);
		return 0;
	}
	ndef_escape(payload + 1, length - 1, rest, sizeof(rest));
	snprintf(out, capacity, "%s%s", ndef_uri_prefix[payload[0]], rest);
	return 0;
}

/*
 * One message as one line: the text a Text record carries, the URI of a URI record, a MIME record's
 * type and size, the record count and whether the last record closed the message. Strings are
 * escaped, so a tag cannot break the line it is printed on.
 */
static void
ndef_describe(const uint8_t *message, unsigned length, char *out, size_t capacity)
{
	unsigned at = 0, records = 0;
	size_t used = 0;
	bool closed = false;

	out[0] = 0;
	while (at < length) {
		struct ndef_record record;
		char piece[200], shown[160];
		unsigned next;
		size_t piece_length;
		int wrote;

		if (!ndef_record(message, length, at, &record, &next)) {
			snprintf(piece, sizeof(piece), "%sbad record", records != 0 ? "; " : "");
			piece_length = strlen(piece);
			if (used + piece_length + 1 <= capacity) {
				memcpy(out + used, piece, piece_length + 1);
			}
			return;
		}
		if (record.tnf == NDEF_TNF_WELL_KNOWN && record.type_length == 1 &&
		    message[record.type_at] == 'T' &&
		    ndef_text_payload(message + record.payload_at, record.payload_length, shown,
		    sizeof(shown)) == 0) {
			wrote = snprintf(piece, sizeof(piece), "%stext=\"%s\"", records != 0 ? "; " : "",
			    shown);
		} else if (record.tnf == NDEF_TNF_WELL_KNOWN && record.type_length == 1 &&
		    message[record.type_at] == 'U' &&
		    ndef_uri_payload(message + record.payload_at, record.payload_length, shown,
		    sizeof(shown)) == 0) {
			wrote = snprintf(piece, sizeof(piece), "%suri=\"%s\"", records != 0 ? "; " : "",
			    shown);
		} else if (record.tnf == NDEF_TNF_MIME) {
			ndef_escape(message + record.type_at, record.type_length, shown, sizeof(shown));
			wrote = snprintf(piece, sizeof(piece), "%smime=\"%s\" %u bytes",
			    records != 0 ? "; " : "", shown, record.payload_length);
		} else {
			wrote = snprintf(piece, sizeof(piece), "%stnf %u, type %u bytes, %u bytes",
			    records != 0 ? "; " : "", record.tnf, record.type_length,
			    record.payload_length);
		}
		if (wrote < 0) {
			return;
		}
		piece_length = strlen(piece);
		if (used + piece_length + 1 > capacity) {
			return;                 /* the line is full: what is there is the whole answer */
		}
		memcpy(out + used, piece, piece_length + 1);
		used += piece_length;
		records++;
		closed = (record.flags & NDEF_ME) != 0;
		at = next;
	}
	if (used + 24 < capacity) {
		snprintf(out + used, capacity - used, " (%u record%s%s)", records, records == 1 ? "" : "s",
		    closed ? "" : ", not closed");
	}
}

/*
 * One record, the whole message: MB and ME set, the short form when the payload fits a byte.
 * Returns the message's length, 0 when it does not fit the buffer.
 */
static unsigned
ndef_record_build(uint8_t *out, unsigned capacity, uint8_t tnf, const char *type,
    const uint8_t *payload, unsigned payload_length)
{
	unsigned type_length = (unsigned)strlen(type);
	bool short_record = payload_length <= 255;
	unsigned header = short_record ? 3 : 6;
	unsigned total = header + type_length + payload_length;

	if (type_length == 0 || type_length > 255 || total > capacity) {
		return 0;
	}
	out[0] = (uint8_t)(NDEF_MB | NDEF_ME | tnf | (short_record ? NDEF_SR : 0x00));
	out[1] = (uint8_t)type_length;
	if (short_record) {
		out[2] = (uint8_t)payload_length;
	} else {
		out[2] = (uint8_t)(payload_length >> 24);
		out[3] = (uint8_t)(payload_length >> 16);
		out[4] = (uint8_t)(payload_length >> 8);
		out[5] = (uint8_t)payload_length;
	}
	memcpy(out + header, type, type_length);
	memcpy(out + header + type_length, payload, payload_length);
	return total;
}

/* A Text record in UTF-8 with the language code above. */
static unsigned
ndef_text_message(uint8_t *out, unsigned capacity, const char *text)
{
	static uint8_t payload[1 + sizeof(NDEF_LANGUAGE) + NDEF_TEXT_MAX];
	unsigned language = (unsigned)strlen(NDEF_LANGUAGE);
	unsigned length = (unsigned)strlen(text);

	if (length > NDEF_TEXT_MAX) {
		return 0;
	}
	payload[0] = (uint8_t)language;                 /* bit 7 clear: UTF-8 */
	memcpy(payload + 1, NDEF_LANGUAGE, language);
	memcpy(payload + 1 + language, text, length);
	return ndef_record_build(out, capacity, NDEF_TNF_WELL_KNOWN, "T", payload, 1 + language + length);
}

/*
 * A URI record, with the longest identifier code of the table that the URI starts with, so a table
 * entry and not a prefix is written where one fits.
 */
static unsigned
ndef_uri_message(uint8_t *out, unsigned capacity, const char *uri)
{
	static const struct {
		const char *prefix;
		uint8_t code;
	} table[] = {
		{ "https://www.", 0x02 }, { "https://", 0x04 }, { "http://www.", 0x01 },
		{ "http://", 0x03 }, { "mailto:", 0x06 }, { "tel:", 0x05 }, { "urn:nfc:", 0x23 },
	};
	static uint8_t payload[1 + NDEF_URI_MAX];
	unsigned length = (unsigned)strlen(uri), skip = 0, code = 0;

	if (length == 0 || length > NDEF_URI_MAX) {
		return 0;
	}
	for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		size_t prefix = strlen(table[i].prefix);

		if (length > prefix && strncmp(uri, table[i].prefix, prefix) == 0) {
			code = table[i].code;
			skip = (unsigned)prefix;
			break;
		}
	}
	payload[0] = (uint8_t)code;
	memcpy(payload + 1, uri + skip, length - skip);
	return ndef_record_build(out, capacity, NDEF_TNF_WELL_KNOWN, "U", payload, 1 + length - skip);
}

/* ---- the data connection of one activation ------------------------------------------------------ */

/*
 * A data connection is NCI's: RF_INTF_ACTIVATED_NTF carries the static RF connection's id (0) and
 * its first credits in packet[8], the largest payload in packet[7], and every later grant comes in
 * CORE_CONN_CREDITS_NTF as one byte of entry count and then (connection, credits) pairs (the plan's
 * §2.1 has the notification's layout). A data packet is
 * [MT 000][PBF][conn id] | RFU 0 | payload length | payload (NCI 1.0 §3.4.2, the plan's §2.1).
 */
#define NCI_DATA_PBF            0x10
#define RF_CREDIT_WAIT_MS       100             /* a grant the chip owes us: 100 ms, then it is lost */
#define RF_POLL_SLICE_MS        20              /* one look at the IRQ line inside a wait */

/* FWT = 256 * 16 / 13.56 MHz * 2^FWI (ISO/IEC 14443-4); FWI = 7 is the plan's 38.66 ms. */
#define RF_RESPONSE_MS          (FWT_US(LI_FWI_EMV_MAX) / 1000 + 100)

struct rf_link {
	bool open;
	uint8_t conn;                   /* the connection the data packets go to */
	uint8_t protocol;
	uint8_t interface;
	unsigned mtu;                   /* the largest payload one data packet may carry */
	unsigned credits;               /* data packets the chip takes before it reports more */
};

static struct rf_link rf;
static uint8_t rf_rx[NFC_BUF];
static unsigned rf_rx_length;

/* What the last packet of a session was. */
enum rf_packet {
	RF_PACKET_NONE,                 /* nothing within the timeout */
	RF_PACKET_SEGMENT,              /* a data packet with PBF = 1: more of it follows */
	RF_PACKET_LAST,                 /* a data packet with PBF = 0: the answer is complete */
	RF_PACKET_DEACTIVATED,          /* 61 06: the tag or the terminal left the field */
	RF_PACKET_ERROR                 /* the bus failed: nothing more can be sent */
};

/*
 * The chip's grants, kept apart per connection: nci_credits stays what step 4 reads, this is what
 * the session on the static (or the created) connection spends.
 */
static void
rf_credits_note(const uint8_t *packet, unsigned length)
{
	unsigned entries = length >= 4 ? packet[3] : 0;

	update_credits(packet, length);
	if (entries == 0 || length < 4 + 2 * entries) {
		return;
	}
	for (unsigned i = 0; i < entries; i++) {
		uint8_t conn = packet[4 + 2 * i];

		if (conn == rf.conn) {
			rf.credits = packet[5 + 2 * i];
		}
	}
}

/*
 * One look: a grant, a field notification or an error is handled here and the next packet is
 * looked at; a data packet of ours ends the call, and the line's own rules (a dead bus, 61 06) end
 * the session that asked.
 */
static enum rf_packet
rf_poll(unsigned timeout_ms)
{
	uint64_t start = mach_absolute_time();

	for (;;) {
		unsigned waited = (unsigned)ms_since(start), slice, length;
		char shown[200];

		if (waited >= timeout_ms) {
			return RF_PACKET_NONE;
		}
		slice = timeout_ms - waited;
		if (slice > RF_POLL_SLICE_MS) {
			slice = RF_POLL_SLICE_MS;
		}
		length = nfc_recv(rf_rx, sizeof(rf_rx), slice);
		if (bus_dead) {
			return RF_PACKET_ERROR;
		}
		if (length == 0) {
			continue;
		}
		if (length >= 5 && rf_rx[0] == (NCI_MT_NTF | NCI_GID_CORE) && rf_rx[1] == 0x06) {
			rf_credits_note(rf_rx, length);
			continue;
		}
		if (length >= 5 && rf_rx[0] == (NCI_MT_NTF | NCI_GID_RF) && rf_rx[1] == 0x06) {
			say("rf: RF_DEACTIVATE_NTF: type %#x, reason %#x\n", rf_rx[3], rf_rx[4]);
			return RF_PACKET_DEACTIVATED;
		}
		if (length >= 4 && rf_rx[0] == (NCI_MT_NTF | NCI_GID_RF) && rf_rx[1] == 0x07) {
			say("rf: RF_FIELD_INFO_NTF: the terminal's field %s\n", rf_rx[3] != 0 ? "is on" : "is gone");
			continue;
		}
		if (length >= 4 && rf_rx[0] == (NCI_MT_NTF | NCI_GID_CORE) &&
		    (rf_rx[1] == 0x07 || rf_rx[1] == 0x08)) {
			say("rf: %s: status %#x\n", rf_rx[1] == 0x07 ? "CORE_GENERIC_ERROR_NTF" :
			    "CORE_INTERFACE_ERROR_NTF", rf_rx[3]);
			continue;
		}
		if ((rf_rx[0] >> 5) == 0 && (rf_rx[0] & 0x0f) == rf.conn) {
			rf_rx_length = length;
			return (rf_rx[0] & NCI_DATA_PBF) != 0 ? RF_PACKET_SEGMENT : RF_PACKET_LAST;
		}
		hex_string(rf_rx, length, shown, sizeof(shown), NFC_SHOW_BYTES);
		say("rf: another packet while the session runs: %u bytes: %s\n", length, shown);
	}
}

/* One data packet toward the chip, with the segment flag this frame needs. */
static bool
rf_write_segment(bool more, const uint8_t *payload, unsigned length)
{
	uint8_t frame[3 + 255];

	if (length == 0 || length > sizeof(frame) - 3 || length > rf.mtu) {
		return false;
	}
	frame[0] = (uint8_t)(NCI_MT_DATA | (more ? NCI_DATA_PBF : 0x00) | (rf.conn & 0x0f));
	frame[1] = 0x00;                        /* RFU on every NCI 1.0 data packet */
	frame[2] = (uint8_t)length;
	memcpy(frame + 3, payload, length);
	return nfc_write(frame, 3 + length);
}

/* One data packet of credit, waited for: the chip reports them in 60 06 after we spend one. */
static int
rf_take_credit(unsigned timeout_ms)
{
	uint64_t start = mach_absolute_time();

	while (rf.credits == 0) {
		enum rf_packet packet;

		if (ms_since(start) >= timeout_ms) {
			return -1;
		}
		packet = rf_poll(20);
		if (packet == RF_PACKET_ERROR || packet == RF_PACKET_DEACTIVATED) {
			return -1;
		}
		if (packet == RF_PACKET_SEGMENT || packet == RF_PACKET_LAST) {
			say("rf: %u bytes arrived with no command out (dropped)\n", rf_rx[2]);
		}
	}
	rf.credits--;
	return 0;
}

/*
 * The answer to one command: the segments with PBF = 1 until the one with PBF = 0, joined in order.
 * The deadline is the frame waiting time of the chip's ATS plus this host's own share; a terminal's
 * S(WTX) is answered by the PN553's firmware, not here.
 */
static int
rf_response(uint8_t *response, unsigned capacity, unsigned *length, unsigned timeout_ms)
{
	unsigned used = 0;

	*length = 0;
	for (;;) {
		enum rf_packet packet = rf_poll(timeout_ms);

		if (packet == RF_PACKET_ERROR) {
			return -1;
		}
		if (packet == RF_PACKET_DEACTIVATED) {
			say("rf: the tag left the field before it answered\n");
			return -1;
		}
		if (packet != RF_PACKET_SEGMENT && packet != RF_PACKET_LAST) {
			say("rf: no answer within %u ms\n", timeout_ms);
			return -1;
		}
		if (used + rf_rx[2] > capacity) {
			say("rf: the answer does not fit %u bytes: %u here and %u more\n", capacity, used,
			    rf_rx[2]);
			return -1;
		}
		memcpy(response + used, rf_rx + 3, rf_rx[2]);
		used += rf_rx[2];
		if (packet == RF_PACKET_LAST) {
			*length = used;
			return 0;
		}
	}
}

/*
 * CORE_CONN_CREATE_CMD (20 03): a data connection for an RF interface, with the largest payload one
 * packet may carry (255, the PN553's own CORE_INIT_RSP figure). An ISO-DEP activation that comes
 * with no credits takes this path; the credits for the new connection arrive in 60 06.
 */
static int
rf_conn_create(void)
{
	static const unsigned wanted = 255;
	static const uint8_t command[] = {
		0x20, 0x03, 0x03, 0x00, (uint8_t)(wanted >> 8), (uint8_t)wanted
	};
	uint8_t packet[NFC_BUF];
	unsigned length;

	if (!nfc_write(command, sizeof(command))) {
		say("rf: CORE_CONN_CREATE_CMD is not sent%s\n",
		    bus_dead ? " (the bus failed 3 times in a row)" : "");
		return -1;
	}
	length = wait_rsp(NCI_MT_RSP | NCI_GID_CORE, 0x03, packet, sizeof(packet), 100);
	if (length < 5) {
		say("rf: CORE_CONN_CREATE_CMD: %s within 100 ms\n",
		    length == 0 ? "no response" : "a short response");
		return -1;
	}
	if (packet[3] != 0x00) {
		say("rf: CORE_CONN_CREATE_RSP: status %#x\n", packet[3]);
		return -1;
	}
	rf.conn = packet[4];
	rf.credits = 0;
	say("rf: CORE_CONN_CREATE_RSP: connection %u for %s\n", rf.conn, protocol_name(rf.protocol));
	return 0;
}

/* The activation's own values: the connection, the payload ceiling and the first credits. */
static int
rf_open(unsigned credits, unsigned max_payload, uint8_t interface, uint8_t protocol)
{
	rf.open = false;
	rf.conn = 0;
	rf.interface = interface;
	rf.protocol = protocol;
	rf.credits = credits;
	rf.mtu = nfc_frame_max > 3 ? nfc_frame_max - 3 : NFC_FRAME_MAX_OLD - 3;
	if (max_payload != 0 && max_payload < rf.mtu) {
		rf.mtu = max_payload;
	}
	if (rf.mtu > 255) {
		rf.mtu = 255;
	}
	if (rf.mtu < 4) {
		say("rf: a %u-byte payload is too small for any command\n", rf.mtu);
		return -1;
	}
	rf.open = true;
	if (rf.credits != 0) {
		return 0;
	}
	if (interface != NCI_IF_ISO_DEP) {
		say("rf: the activation gave no credits and the Frame interface cannot ask for more\n");
		rf.open = false;
		return -1;
	}
	if (rf_conn_create() < 0) {
		rf.open = false;
		return -1;
	}
	return 0;
}

/*
 * One command over the RF connection: as many segments as its length needs, each one waited for a
 * credit, then the answer -- so an APDU of 255 bytes goes out even where the chip allows 30 bytes a
 * packet, and the credits CORE_CONN_CREDITS_NTF reports are the only throttle.
 */
static int
rf_exchange(const uint8_t *command, unsigned command_length, uint8_t *response, unsigned capacity,
    unsigned *response_length)
{
	unsigned sent = 0;

	if (!rf.open || command_length == 0) {
		return -1;
	}
	while (sent < command_length) {
		unsigned chunk = command_length - sent;
		bool more;

		if (chunk > rf.mtu) {
			chunk = rf.mtu;
		}
		more = sent + chunk < command_length;
		if (rf_take_credit(RF_CREDIT_WAIT_MS) < 0) {
			say("rf: no credit for the next %u bytes within %u ms\n", chunk, RF_CREDIT_WAIT_MS);
			return -1;
		}
		if (!rf_write_segment(more, command + sent, chunk)) {
			say("rf: the %u-byte segment is not sent%s\n", chunk,
			    bus_dead ? " (the bus failed 3 times in a row)" : "");
			return -1;
		}
		sent += chunk;
	}
	return rf_response(response, capacity, response_length, RF_RESPONSE_MS);
}

/* ---- Type 2 tags (NFC-A in the Frame interface): READ 0x30 and WRITE 0xA2 ----------------------- */

/*
 * The command set is NFC Forum Type 2 Tag Operation's: READ (0x30) one page, whose answer is four
 * pages and a status nibble (step 4 above reads page 4 that way), and WRITE (0xA2) one page of four
 * bytes, whose answer is the four-bit ACK 0xA. A page number is a byte, so pages 4..255 are the
 * data area a session can reach; pages 0..3 hold the UID, the lock bytes and the capability
 * container and are never written by anything here.
 */

#define T2T_READ                0x30
#define T2T_WRITE               0xA2
#define T2T_ACK                 0x0A
#define T2T_PAGE                4
#define T2T_PAGES_PER_READ      4
#define T2T_WINDOW              (T2T_PAGES_PER_READ * T2T_PAGE)    /* one READ's sixteen bytes */
#define T2T_FIRST_DATA_PAGE     4
#define T2T_DATA_MAX            1008            /* pages 4..255 */
#define T2T_CC_MAGIC            0xE1
#define T2T_CC_PROHIBITS        0x0f            /* the write access nibble that forbids writing */

#define T2T_TLV_NULL            0x00
#define T2T_TLV_NDEF            0x03
#define T2T_TLV_TERMINATOR      0xFE

static uint8_t t2t_area[T2T_DATA_MAX];          /* pages 4 onward, as read */
static unsigned t2t_capacity;                   /* the data area's size, from the capability container */
static uint8_t t2t_write_access;                /* the access byte's low nibble */
static bool t2t_have_cc;

/* One READ: sixteen bytes of data and the status nibble, 0x00 when the read is good. */
static int
t2t_read_pages(unsigned page, uint8_t *sixteen)
{
	uint8_t command[2] = { T2T_READ, (uint8_t)page };
	uint8_t response[T2T_WINDOW + 8];
	unsigned length = 0;

	if (rf_exchange(command, sizeof(command), response, sizeof(response), &length) < 0) {
		return -1;
	}
	if (length < T2T_WINDOW + 1) {
		say("t2t: a READ of page %u answered %u bytes, too short for 16 and a status\n", page, length);
		return -1;
	}
	if (response[T2T_WINDOW] != 0x00) {
		say("t2t: a READ of page %u: status %#x\n", page, response[T2T_WINDOW]);
		return -1;
	}
	memcpy(sixteen, response, T2T_WINDOW);
	return 0;
}

/* One WRITE: four bytes to one page, acknowledged with the four-bit ACK 0xA. */
static int
t2t_write_page(unsigned page, const uint8_t *four)
{
	uint8_t command[2 + T2T_PAGE], response[8];
	unsigned length = 0;

	command[0] = T2T_WRITE;
	command[1] = (uint8_t)page;
	memcpy(command + 2, four, T2T_PAGE);
	if (rf_exchange(command, sizeof(command), response, sizeof(response), &length) < 0) {
		return -1;
	}
	if (length < 1 || response[0] != T2T_ACK) {
		say("t2t: a WRITE of page %u: %s\n", page,
		    length < 1 ? "no status at all" : "not acknowledged");
		return -1;
	}
	return 0;
}

/* The capability container in page 3: magic, version 1.x, the data area's size and the access byte. */
static int
t2t_cc_read(void)
{
	uint8_t window[T2T_WINDOW];
	uint32_t version;

	t2t_have_cc = false;
	if (t2t_read_pages(0, window) < 0) {
		return -1;
	}
	if (window[12] != T2T_CC_MAGIC) {
		say("t2t: page 3 starts %#x, not the capability container's %#x\n", window[12], T2T_CC_MAGIC);
		return -1;
	}
	version = (uint32_t)window[13] >> 4;
	if (version != 1) {
		say("t2t: the capability container's version %#x is not 1.x\n", window[13]);
		return -1;
	}
	t2t_capacity = (unsigned)window[14] * 8;
	if (t2t_capacity < T2T_WINDOW || t2t_capacity > T2T_DATA_MAX) {
		say("t2t: the capability container's size %#x (%u bytes) is outside 8..%u\n", window[14],
		    t2t_capacity, T2T_DATA_MAX);
		t2t_capacity = 0;
		return -1;
	}
	t2t_write_access = window[15] & 0x0f;
	t2t_have_cc = true;
	return 0;
}

/*
 * The whole data area: four pages a READ, the last one taken from the window that ends with the
 * area, so a size that is not a multiple of sixteen still gets every byte.
 */
static int
t2t_area_read(void)
{
	unsigned pages = t2t_capacity / T2T_PAGE, done = 0;

	while (done < pages) {
		uint8_t window[T2T_WINDOW];
		unsigned left = pages - done, take, start = T2T_FIRST_DATA_PAGE + done;

		if (left >= T2T_PAGES_PER_READ) {
			if (t2t_read_pages(start, window) < 0) {
				return -1;
			}
			memcpy(t2t_area + done * T2T_PAGE, window, T2T_WINDOW);
			done += T2T_PAGES_PER_READ;
			continue;
		}
		start = T2T_FIRST_DATA_PAGE + pages - T2T_PAGES_PER_READ;
		if (t2t_read_pages(start, window) < 0) {
			return -1;
		}
		take = left * T2T_PAGE;
		memcpy(t2t_area + done * T2T_PAGE, window + T2T_WINDOW - take, take);
		done = pages;
	}
	return 0;
}

/* A TLV's length field: one byte, or 0xFF and then two (big endian). */
static bool
t2t_tlv_length(const uint8_t *area, unsigned size, unsigned *at, unsigned *length)
{
	if (*at >= size) {
		return false;
	}
	if (area[*at] != 0xFF) {
		*length = area[*at];
		(*at)++;
		return true;
	}
	if (*at + 3 > size) {
		return false;
	}
	*length = (unsigned)area[*at + 1] << 8 | area[*at + 2];
	*at += 3;
	return true;
}

/* The NDEF TLV of the area: where its value is and how long it is. */
static int
t2t_tlv_find(const uint8_t *area, unsigned size, unsigned *offset, unsigned *length)
{
	unsigned at = 0;

	while (at < size) {
		uint8_t type = area[at++];
		unsigned value = 0;

		if (type == T2T_TLV_NULL) {
			continue;
		}
		if (type == T2T_TLV_TERMINATOR) {
			return -1;                      /* the area was written without an NDEF TLV */
		}
		if (!t2t_tlv_length(area, size, &at, &value) || at + value > size) {
			say("t2t: the TLV at %u does not fit the %u-byte data area\n", at - 1, size);
			return -1;
		}
		if (type == T2T_TLV_NDEF) {
			*offset = at;
			*length = value;
			return 0;
		}
		at += value;
	}
	return -1;
}

/* The area a write makes: the NDEF TLV, its message and the terminator TLV the standard asks for. */
static unsigned
t2t_tlv_build(uint8_t *out, unsigned capacity, const uint8_t *message, unsigned length)
{
	unsigned at = 0, total = 1 + (length < 0xFF ? 1 : 3) + length + 1;

	if (total > capacity) {
		return 0;
	}
	out[at++] = T2T_TLV_NDEF;
	if (length < 0xFF) {
		out[at++] = (uint8_t)length;
	} else {
		out[at++] = 0xFF;
		out[at++] = (uint8_t)(length >> 8);
		out[at++] = (uint8_t)length;
	}
	memcpy(out + at, message, length);
	at += length;
	out[at++] = T2T_TLV_TERMINATOR;
	return at;
}

static int
t2t_ndef_read(uint8_t *message, unsigned capacity, unsigned *length)
{
	unsigned offset = 0, found = 0;

	if (t2t_cc_read() < 0) {
		return -1;
	}
	say("t2t: the capability container: version 1.x, %u-byte data area, write access %#x\n",
	    t2t_capacity, t2t_write_access);
	if (t2t_area_read() < 0) {
		return -1;
	}
	if (t2t_tlv_find(t2t_area, t2t_capacity, &offset, &found) < 0) {
		say("t2t: the %u-byte data area carries no NDEF TLV\n", t2t_capacity);
		return -1;
	}
	if (found > capacity) {
		say("t2t: the NDEF of %u bytes does not fit %u bytes of buffer\n", found, capacity);
		return -1;
	}
	memcpy(message, t2t_area + offset, found);
	*length = found;
	return 0;
}

/*
 * The write: the message as one NDEF TLV from page 4 on, page by page, the last page padded with
 * null TLVs. Pages 0..3 (UID, lock bytes, capability container) are never written -- the lock bytes
 * in page 2 are what would make an NTAG permanently read-only.
 */
static int
t2t_ndef_write(const uint8_t *message, unsigned length)
{
	static uint8_t area[T2T_DATA_MAX];
	unsigned built, pages;

	if (!t2t_have_cc) {
		say("t2t: the capability container was not read in this session: nothing written\n");
		return -1;
	}
	if (t2t_write_access == T2T_CC_PROHIBITS) {
		say("t2t: the capability container's write access %#x forbids writing\n", t2t_write_access);
		return -1;
	}
	built = t2t_tlv_build(area, t2t_capacity, message, length);
	if (built == 0) {
		say("t2t: a %u-byte NDEF and its TLV do not fit the %u-byte data area\n", length,
		    t2t_capacity);
		return -1;
	}
	pages = (built + T2T_PAGE - 1) / T2T_PAGE;
	memset(area + built, T2T_TLV_NULL, pages * T2T_PAGE - built);
	for (unsigned page = 0; page < pages; page++) {
		if (t2t_write_page(T2T_FIRST_DATA_PAGE + page, area + page * T2T_PAGE) < 0) {
			say("t2t: the write stopped at page %u of %u\n", T2T_FIRST_DATA_PAGE + page, pages);
			return -1;
		}
	}
	say("t2t: %u bytes written to %u page%s from page %u\n", built, pages, pages == 1 ? "" : "s",
	    T2T_FIRST_DATA_PAGE);
	return 0;
}

/* ---- Type 3 tags (NFC-F): the NDEF area of a FeliCa card ---------------------------------------- */

/*
 * The command codes are NFC Forum Type 3 Tag Operation's, as are the NDEF system code, the two
 * services and the attribute block's version: Request Service (0x02) asks which services and how
 * many blocks a read takes, Read Without Encryption (0x06) answers sixteen bytes a block, Write
 * Without Encryption (0x08) takes them, and a block list element is [0x80, block, service index]
 * -- the two-byte block number form. No file in this tree carries these numbers (there is no
 * FeliCa code in it at all), so they are named here as the standard's own, and a write is read back
 * before it is reported.
 */

#define T3T_REQUEST_SERVICE     0x02
#define T3T_REQUEST_RESPONSE    0x03
#define T3T_READ                0x06
#define T3T_READ_RESPONSE       0x07
#define T3T_WRITE               0x08
#define T3T_WRITE_RESPONSE      0x09
#define T3T_SYSTEM_NDEF         0x12FC          /* the NFC Forum system code */
#define T3T_SERVICE_READ        0x000B          /* read-only */
#define T3T_SERVICE_WRITE       0x0009          /* read and write, with the checksum */
#define T3T_BLOCK               16
#define T3T_FIRST_BLOCK         1               /* block 0 is the attribute information */
#define T3T_BLOCKS_PER_READ     8               /* 2 + 8 * 16 bytes of answer in one packet */
#define T3T_BLOCKS_PER_WRITE    13              /* 2 + 13 * 19 bytes of command in one packet */
#define T3T_BLOCK_LIST          3
#define T3T_ATTRIBUTE_VERSION   0x10
#define T3T_AREA_MAX            (4 * T3T_BLOCKS_PER_READ * T3T_BLOCK)

static void
t3t_block_list(uint8_t *out, unsigned block)
{
	out[0] = 0x80;                          /* the two-byte block number form */
	out[1] = (uint8_t)block;
	out[2] = 0x00;                          /* service 0 of the request's list */
}

static int
t3t_request_service(uint16_t service, unsigned *max_blocks)
{
	uint8_t command[4];
	uint8_t response[32];
	unsigned length = 0;

	command[0] = T3T_REQUEST_SERVICE;
	command[1] = 0x01;
	command[2] = (uint8_t)service;
	command[3] = (uint8_t)(service >> 8);
	if (rf_exchange(command, sizeof(command), response, sizeof(response), &length) < 0) {
		return -1;
	}
	if (length < 5 || response[0] != T3T_REQUEST_RESPONSE) {
		say("t3t: Request Service %#x answered %u bytes%s\n", service, length,
		    length >= 1 ? "" : " (nothing)");
		return -1;
	}
	if (response[1] != 1) {
		say("t3t: service %#x is not served on this card\n", service);
		return -1;
	}
	*max_blocks = response[4];
	if (*max_blocks == 0) {
		say("t3t: the card reports no block in one read\n");
		return -1;
	}
	return 0;
}

static int
t3t_read_blocks(unsigned first, unsigned count, uint8_t *out)
{
	uint8_t command[2 + T3T_BLOCKS_PER_READ * T3T_BLOCK_LIST];
	uint8_t response[2 + T3T_BLOCKS_PER_READ * T3T_BLOCK];
	unsigned length = 0, at = 2;

	if (count == 0 || count > T3T_BLOCKS_PER_READ) {
		return -1;
	}
	command[0] = T3T_READ;
	command[1] = (uint8_t)count;
	for (unsigned i = 0; i < count; i++) {
		t3t_block_list(command + at, first + i);
		at += T3T_BLOCK_LIST;
	}
	if (rf_exchange(command, at, response, sizeof(response), &length) < 0) {
		return -1;
	}
	if (length != 2 + count * T3T_BLOCK || response[0] != T3T_READ_RESPONSE ||
	    response[1] != count) {
		say("t3t: Read of %u block%s from %u answered %u bytes\n", count, count == 1 ? "" : "s",
		    first, length);
		return -1;
	}
	memcpy(out, response + 2, count * T3T_BLOCK);
	return 0;
}

/* The NDEF area's checksum: the 16-bit sum of its big-endian words, negated (the checksum's own
 * two bytes read as 0x0000, which is how the card computes it too). */
static uint16_t
t3t_checksum(const uint8_t *data, unsigned length)
{
	uint32_t sum = 0;

	for (unsigned i = 0; i + 1 < length; i += 2) {
		sum += (uint32_t)data[i] << 8 | data[i + 1];
	}
	if ((length & 1) != 0) {
		sum += (uint32_t)data[length - 1] << 8;
	}
	return (uint16_t)(0x10000 - (sum & 0xffff));
}

static int
t3t_ndef_read(uint8_t *message, unsigned capacity, unsigned *length)
{
	static uint8_t area[T3T_AREA_MAX];
	unsigned max_blocks = 0, blocks, needed, size, at;

	if (t3t_request_service(T3T_SERVICE_READ, &max_blocks) < 0) {
		return -1;
	}
	if (max_blocks > T3T_BLOCKS_PER_READ) {
		max_blocks = T3T_BLOCKS_PER_READ;
	}
	if (t3t_read_blocks(T3T_FIRST_BLOCK, 1, area) < 0) {
		return -1;
	}
	size = (unsigned)area[0] << 8 | area[1];
	if (size == 0) {
		say("t3t: the NDEF area's length is 0\n");
		return -1;
	}
	if (2 + size > sizeof(area)) {
		say("t3t: the NDEF area announces %u bytes, more than the %u this session reads\n", size,
		    (unsigned)sizeof(area) - 2);
		return -1;
	}
	if (size > capacity) {
		say("t3t: the NDEF of %u bytes does not fit %u bytes of buffer\n", size, capacity);
		return -1;
	}
	needed = 2 + size;
	blocks = 1;
	while (blocks * T3T_BLOCK < needed) {
		unsigned ask = max_blocks, left = (needed + T3T_BLOCK - 1) / T3T_BLOCK - blocks;

		if (ask > left) {
			ask = left;
		}
		if (t3t_read_blocks(T3T_FIRST_BLOCK + blocks, ask, area + blocks * T3T_BLOCK) < 0) {
			return -1;
		}
		blocks += ask;
	}
	at = blocks * T3T_BLOCK;
	if (at >= 2 + size + 2) {
		uint16_t stored = (uint16_t)(area[2 + size] << 8 | area[2 + size + 1]);
		uint16_t computed;

		area[2 + size] = 0x00;          /* the checksum reads as 0x0000 in its own sum */
		area[2 + size + 1] = 0x00;
		computed = t3t_checksum(area, 2 + size + 2);
		if (stored != computed) {
			say("t3t: the area's checksum %04x is not the %04x of its %u bytes (read on anyway)\n",
			    stored, computed, size);
		}
	}
	memcpy(message, area + 2, size);
	*length = size;
	return 0;
}

/*
 * The write: the length, the message and, right after the message, the checksum -- in whole blocks,
 * one Write Without Encryption to the read/write service. Thirteen blocks is what one data packet takes (2 + 13 * 19 bytes), so a
 * longer NDEF is refused here rather than cut: a FeliCa area is normally 13 blocks for this.
 */
static int
t3t_ndef_write(const uint8_t *message, unsigned length)
{
	static uint8_t area[T3T_BLOCKS_PER_WRITE * T3T_BLOCK];
	uint8_t attribute[T3T_BLOCK];
	uint8_t command[2 + T3T_BLOCKS_PER_WRITE * T3T_BLOCK_LIST + T3T_BLOCKS_PER_WRITE * T3T_BLOCK];
	uint8_t response[16];
	unsigned max_blocks = 0, total, blocks, at = 2, answered = 0;
	uint16_t checksum;

	if (length == 0 || 2 + length + 2 > sizeof(area)) {
		say("t3t: %u bytes do not fit the %u-byte area this session writes\n", length,
		    (unsigned)sizeof(area) - 4);
		return -1;
	}
	if (t3t_request_service(T3T_SERVICE_READ, &max_blocks) < 0) {
		return -1;
	}
	if (t3t_request_service(T3T_SERVICE_WRITE, &max_blocks) < 0) {
		say("t3t: the card offers no read/write service: nothing written\n");
		return -1;
	}
	if (t3t_read_blocks(0, 1, attribute) < 0) {
		return -1;
	}
	if ((attribute[0] & 0xf0) != T3T_ATTRIBUTE_VERSION) {
		say("t3t: the attribute block's version %#x is not 1.0\n", attribute[0]);
		return -1;
	}
	total = ((2 + length + 2 + T3T_BLOCK - 1) / T3T_BLOCK) * T3T_BLOCK;
	blocks = total / T3T_BLOCK;
	memset(area, 0x00, sizeof(area));
	area[0] = (uint8_t)(length >> 8);
	area[1] = (uint8_t)length;
	memcpy(area + 2, message, length);
	checksum = t3t_checksum(area, 2 + length + 2);
	area[2 + length] = (uint8_t)(checksum >> 8);
	area[2 + length + 1] = (uint8_t)checksum;

	command[0] = T3T_WRITE;
	command[1] = (uint8_t)blocks;
	for (unsigned i = 0; i < blocks; i++) {
		t3t_block_list(command + at, T3T_FIRST_BLOCK + i);
		at += T3T_BLOCK_LIST;
	}
	memcpy(command + at, area, total);
	at += total;
	if (at > rf.mtu) {
		say("t3t: a %u-byte write does not fit the %u-byte data packet this connection takes\n", at,
		    rf.mtu);
		return -1;
	}
	if (rf_exchange(command, at, response, sizeof(response), &answered) < 0) {
		return -1;
	}
	if (answered < 2 || response[0] != T3T_WRITE_RESPONSE || response[1] != blocks) {
		say("t3t: Write Without Encryption answered %u bytes without the block count\n", answered);
		return -1;
	}
	if (answered > 2) {
		say("t3t: the card refused the write: status %02x %02x\n", response[2],
		    answered > 3 ? response[3] : 0);
		return -1;
	}
	say("t3t: %u bytes written to %u block%s from block %u, checksum %04x\n", length, blocks,
	    blocks == 1 ? "" : "s", T3T_FIRST_BLOCK, checksum);
	return 0;
}

/* ---- Type 4 tags and the APDUs of ISO 7816-4 ---------------------------------------------------- */

/*
 * The command APDUs, the status words and the two files of a Type 4 tag are NFC Forum Type 4 Tag
 * Operation's and ISO 7816-4's: SELECT by name (P1 = 04h) for the NDEF application's AID
 * D2760000850101, SELECT by file id (P1 = 00h, P2 = 0Ch) for the CC (E103h) and the NDEF file
 * (E104h), READ BINARY (B0h) and UPDATE BINARY (D6h) for their contents, and the status words used
 * below. A response that comes back with 61xx or 6Cxx is followed up here, so every caller above
 * sees one answer and one status.
 */

#define APDU_CLA_ISO            0x00
#define APDU_INS_SELECT         0xA4
#define APDU_INS_READ_BINARY    0xB0
#define APDU_INS_UPDATE_BINARY  0xD6
#define APDU_INS_GET_RESPONSE   0xC0

#define SW_OK                   0x9000
#define SW_END_OF_FILE          0x6282
#define SW_WRONG_LENGTH         0x6700
#define SW_NOT_ALLOWED          0x6986
#define SW_CONDITIONS_NOT_SAT   0x6985
#define SW_FILE_NOT_FOUND       0x6A82
#define SW_RECORD_NOT_FOUND     0x6A83
#define SW_NOT_OURS             0xffff
#define SW_WRONG_P1P2           0x6B00
#define SW_INS_NOT_SUPPORTED    0x6D00
#define SW_CLA_NOT_SUPPORTED    0x6E00

#define APDU_MAX                (5 + 255)       /* the longest command APDU built here */
#define T4T_CC_FILE             0xE103
#define T4T_NDEF_FILE           0xE104
#define T4T_CC_MAX              64
#define T4T_CHUNK               128             /* the most one READ BINARY asks for */

static const uint8_t t4t_ndef_aid[7] = { 0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01 };

struct t4t_info {
	uint8_t version;
	unsigned mle;
	unsigned mlc;
	uint16_t file;
	unsigned max_ndef;
	uint8_t read_access;
	uint8_t write_access;
};

static struct t4t_info t4t;

/*
 * One command, its answer and its status word. le_at is the position of the command's Le byte (0
 * when the command has none): a 6Cxx answer asks for the command again with the Le it wants, and a
 * 61xx one is followed by GET RESPONSE, up to four rounds, so a card that answers in pieces is not a
 * failure here.
 */
static int
apdu_transmit(const uint8_t *command, unsigned command_length, unsigned le_at, uint8_t *response,
    unsigned capacity, unsigned *response_length, uint16_t *status)
{
	uint8_t attempt[APDU_MAX];
	uint8_t answer[NFC_BUF];
	unsigned length = 0, used = 0, rounds = 0;

	*response_length = 0;
	if (command_length == 0 || command_length > sizeof(attempt)) {
		return -1;
	}
	memcpy(attempt, command, command_length);
	for (;;) {
		uint16_t sw;

		if (rf_exchange(attempt, command_length, answer, sizeof(answer), &length) < 0) {
			return -1;
		}
		if (length < 2) {
			say("apdu: an answer of %u bytes has no status word\n", length);
			return -1;
		}
		sw = (uint16_t)(answer[length - 2] << 8 | answer[length - 1]);
		if (used + length - 2 > capacity) {
			say("apdu: the answer does not fit %u bytes: %u here and %u more\n", capacity, used,
			    length - 2);
			return -1;
		}
		memcpy(response + used, answer, length - 2);
		used += length - 2;
		if ((sw & 0xff00) == 0x6c00 && le_at != 0 && rounds < 2) {
			attempt[command_length - 1] = (uint8_t)(sw & 0xff);
			rounds++;
			continue;
		}
		if ((sw & 0xff00) == 0x6100 && rounds < 4) {
			uint8_t more[] = { APDU_CLA_ISO, APDU_INS_GET_RESPONSE, 0x00, 0x00,
					   (uint8_t)(sw & 0xff) };

			memcpy(attempt, more, sizeof(more));
			command_length = sizeof(more);
			le_at = sizeof(more) - 1;
			rounds++;
			continue;
		}
		*status = sw;
		*response_length = used;
		return 0;
	}
}

/* SELECT by name (P1 = 04h) or by file id (P1 = 00h, P2 = 0Ch); the FCI is asked for and dropped. */
static int
apdu_select(bool by_name, const uint8_t *id, unsigned id_length)
{
	uint8_t command[5 + 16 + 1];
	uint8_t response[64];
	unsigned length, got = 0;
	uint16_t status = 0;

	if (id_length == 0 || id_length > 16) {
		return -1;
	}
	command[0] = APDU_CLA_ISO;
	command[1] = APDU_INS_SELECT;
	command[2] = by_name ? 0x04 : 0x00;
	command[3] = by_name ? 0x00 : 0x0c;
	command[4] = (uint8_t)id_length;
	memcpy(command + 5, id, id_length);
	command[5 + id_length] = 0x00;                  /* Le: 256, the FCI's whole length */
	length = 6 + id_length;
	if (apdu_transmit(command, length, length - 1, response, sizeof(response), &got, &status) < 0) {
		return -1;
	}
	if (status != SW_OK) {
		say("apdu: SELECT %s: status %04x\n", by_name ? "by name" : "by file id", status);
		return -1;
	}
	return 0;
}

static int
apdu_select_file(uint16_t file)
{
	uint8_t id[2] = { (uint8_t)(file >> 8), (uint8_t)file };

	return apdu_select(false, id, sizeof(id));
}

/* READ BINARY: an answer that stops at the file's end is a warning, not a failure. */
static int
apdu_read_binary(unsigned offset, unsigned length, uint8_t *out, unsigned capacity, unsigned *got)
{
	uint8_t command[5];
	unsigned le = length > 256 ? 256 : length, taken = 0;
	uint16_t status = 0;

	if (offset > 0x7fff || le == 0) {
		say("apdu: READ BINARY at %u of %u bytes is outside what a short APDU addresses\n", offset,
		    le);
		return -1;
	}
	command[0] = APDU_CLA_ISO;
	command[1] = APDU_INS_READ_BINARY;
	command[2] = (uint8_t)(offset >> 8);
	command[3] = (uint8_t)offset;
	command[4] = (uint8_t)(le == 256 ? 0 : le);
	if (apdu_transmit(command, sizeof(command), sizeof(command) - 1, out, capacity, &taken,
	    &status) < 0) {
		return -1;
	}
	if (status == SW_END_OF_FILE) {
		say("apdu: READ BINARY at %u: the file ends after %u bytes\n", offset, taken);
		*got = taken;
		return 0;
	}
	if (status != SW_OK) {
		say("apdu: READ BINARY at %u of %u bytes: status %04x\n", offset, le, status);
		return -1;
	}
	*got = taken;
	return 0;
}

static int
apdu_update_binary(unsigned offset, const uint8_t *data, unsigned length)
{
	uint8_t command[APDU_MAX];
	uint8_t response[NFC_BUF];
	unsigned got = 0;
	uint16_t status = 0;

	if (length == 0 || length > 255 || offset > 0x7fff) {
		say("apdu: UPDATE BINARY of %u bytes at %u is outside what a short APDU addresses\n", length,
		    offset);
		return -1;
	}
	command[0] = APDU_CLA_ISO;
	command[1] = APDU_INS_UPDATE_BINARY;
	command[2] = (uint8_t)(offset >> 8);
	command[3] = (uint8_t)offset;
	command[4] = (uint8_t)length;
	memcpy(command + 5, data, length);
	if (apdu_transmit(command, 5 + length, 0, response, sizeof(response), &got, &status) < 0) {
		return -1;
	}
	if (status != SW_OK) {
		say("apdu: UPDATE BINARY of %u bytes at %u: status %04x\n", length, offset, status);
		return -1;
	}
	return 0;
}

/* The capability container: CCLEN, the mapping version, MLe, MLc and the NDEF file control TLV. */
static int
t4t_cc_read(void)
{
	uint8_t cc[T4T_CC_MAX];
	unsigned got = 0, cclen;

	memset(&t4t, 0, sizeof(t4t));
	if (apdu_select(true, t4t_ndef_aid, sizeof(t4t_ndef_aid)) < 0) {
		say("t4t: the NDEF application's AID is not selected\n");
		return -1;
	}
	if (apdu_select_file(T4T_CC_FILE) < 0) {
		return -1;
	}
	if (apdu_read_binary(0, 2, cc, sizeof(cc), &got) < 0 || got < 2) {
		say("t4t: the capability container's CCLEN is not read\n");
		return -1;
	}
	cclen = (unsigned)cc[0] << 8 | cc[1];
	if (cclen < 7 || cclen > sizeof(cc)) {
		say("t4t: the capability container's CCLEN %u is outside 7..%u\n", cclen,
		    (unsigned)sizeof(cc));
		return -1;
	}
	if (apdu_read_binary(0, cclen, cc, sizeof(cc), &got) < 0 || got < 7) {
		say("t4t: the %u-byte capability container is not read (%u bytes)\n", cclen, got);
		return -1;
	}
	t4t.version = cc[2];
	t4t.mle = (unsigned)cc[3] << 8 | cc[4];
	t4t.mlc = (unsigned)cc[5] << 8 | cc[6];
	for (unsigned at = 7; at + 2 <= got; ) {
		uint8_t type = cc[at++], size = cc[at++];

		if (at + size > got) {
			break;
		}
		if ((type == 0x04 && size >= 6) || (type == 0x06 && size >= 8)) {
			t4t.file = (uint16_t)(cc[at] << 8 | cc[at + 1]);
			t4t.max_ndef = (unsigned)cc[at + 2] << 8 | cc[at + 3];
			t4t.read_access = cc[at + 4];
			t4t.write_access = cc[at + 5];
		}
		at += size;
	}
	if (t4t.file == 0 || t4t.max_ndef == 0) {
		say("t4t: the capability container carries no NDEF file control TLV\n");
		return -1;
	}
	say("t4t: mapping version %#x, MLe %u, MLc %u, file %04x, up to %u bytes, read %#x, write %#x\n",
	    t4t.version, t4t.mle, t4t.mlc, t4t.file, t4t.max_ndef, t4t.read_access, t4t.write_access);
	return 0;
}

static int
t4t_ndef_read(uint8_t *message, unsigned capacity, unsigned *length)
{
	uint8_t nlen[2];
	unsigned got = 0, size, chunk;

	if (t4t_cc_read() < 0) {
		return -1;
	}
	if (t4t.read_access == 0xff) {
		say("t4t: the NDEF file's read access %#x forbids reading\n", t4t.read_access);
		return -1;
	}
	if (apdu_select_file(t4t.file) < 0) {
		return -1;
	}
	if (apdu_read_binary(0, 2, nlen, sizeof(nlen), &got) < 0 || got < 2) {
		say("t4t: the NDEF file's NLEN is not read\n");
		return -1;
	}
	size = (unsigned)nlen[0] << 8 | nlen[1];
	if (size == 0) {
		say("t4t: the NDEF file's NLEN is 0\n");
		return -1;
	}
	if (size > t4t.max_ndef) {
		say("t4t: the NDEF of %u bytes is more than the %u the CC allows\n", size, t4t.max_ndef);
		return -1;
	}
	if (size > capacity) {
		say("t4t: the NDEF of %u bytes does not fit %u bytes of buffer\n", size, capacity);
		return -1;
	}
	chunk = t4t.mle < T4T_CHUNK ? t4t.mle : T4T_CHUNK;
	if (chunk < 16) {
		chunk = 16;
	}
	for (unsigned at = 0; at < size; ) {
		unsigned ask = size - at < chunk ? size - at : chunk;

		if (apdu_read_binary(2 + at, ask, message + at, capacity - at, &got) < 0) {
			return -1;
		}
		if (got == 0) {
			say("t4t: the read stopped at %u of %u bytes\n", at, size);
			return -1;
		}
		at += got;
	}
	*length = size;
	return 0;
}

static int
t4t_ndef_write(const uint8_t *message, unsigned length)
{
	uint8_t nlen[2];
	unsigned chunk;

	if (!t4t.file) {
		say("t4t: the capability container was not read in this session: nothing written\n");
		return -1;
	}
	if (t4t.write_access == 0xff) {
		say("t4t: the NDEF file's write access %#x forbids writing\n", t4t.write_access);
		return -1;
	}
	if (length == 0 || length > t4t.max_ndef) {
		say("t4t: %u bytes are outside the %u the CC allows\n", length, t4t.max_ndef);
		return -1;
	}
	if (apdu_select_file(t4t.file) < 0) {
		return -1;
	}
	nlen[0] = (uint8_t)(length >> 8);
	nlen[1] = (uint8_t)length;
	if (apdu_update_binary(0, nlen, sizeof(nlen)) < 0) {
		return -1;
	}
	chunk = t4t.mlc < T4T_CHUNK ? t4t.mlc : T4T_CHUNK;
	if (chunk < 16) {
		chunk = 16;
	}
	for (unsigned at = 0; at < length; ) {
		unsigned piece = length - at < chunk ? length - at : chunk;

		if (apdu_update_binary(2 + at, message + at, piece) < 0) {
			return -1;
		}
		at += piece;
	}
	say("t4t: %u bytes written to the NDEF file %04x\n", length, t4t.file);
	return 0;
}

/* ---- the card's side: a Type 4 NDEF tag the terminal talks to (vayu_nfc_tag_hce & 4) ----------- */

/*
 * With vayu_nfc_listen=1 the chip's firmware does REQA, the anti-collision and RATS/ATS by itself and
 * hands the host the APDUs the terminal sends as data packets on the static RF connection
 * (RF_INTF_ACTIVATED_NTF: interface 02h, protocol 04h, tech and mode 80h; the plan's §2.2 has the
 * sequence). What is missing is the NDEF application on top, and that is this: the CC file E103h,
 * the NDEF file E104h, SELECT, READ BINARY and UPDATE BINARY, with the message in RAM, so nothing
 * here reaches the PN553's flash, its configuration or its fuses.
 *
 * The CC follows NFC Forum Type 4 Tag Operation: CCLEN, mapping version 2.0, MLe, MLc, then the
 * NDEF file control TLV (04h, six bytes: file id, the largest NDEF, free read and write access).
 */

#define HCE_CC_LENGTH           15
#define HCE_CC_VERSION          0x20
#define HCE_MLE                 0x78            /* 120-byte answers and commands */
#define HCE_MLC                 0x78

static uint8_t hce_cc[HCE_CC_LENGTH] = {
	0x00, HCE_CC_LENGTH, HCE_CC_VERSION,
	0x00, HCE_MLE, 0x00, HCE_MLC,
	0x04, 0x06, (uint8_t)(T4T_NDEF_FILE >> 8), (uint8_t)T4T_NDEF_FILE, 0x03, 0xe8, 0x00, 0x00,
};

static uint8_t hce_message[NDEF_MAX];
static unsigned hce_message_length;
static uint8_t hce_file[2 + NDEF_MAX];          /* NLEN, then the message */
static unsigned hce_file_length;
static uint8_t hce_selected;                    /* 0: nothing, 1: the CC, 2: the NDEF file */

/*
 * One session at a time owns the bus and the emulated card's message, so a client's "ndef ..." line
 * waits: the buffer it would rewrite is the one a terminal may be reading at that moment.
 */
static volatile bool nfc_session_running;

static void
hce_build_file(void)
{
	if (hce_message_length > sizeof(hce_file) - 2) {
		hce_message_length = (unsigned)sizeof(hce_file) - 2;
	}
	hce_file[0] = (uint8_t)(hce_message_length >> 8);
	hce_file[1] = (uint8_t)hce_message_length;
	memcpy(hce_file + 2, hce_message, hce_message_length);
	hce_file_length = 2 + hce_message_length;
}

/* The message is one Text record of the text given, or nothing when it does not fit. */
static void
hce_set_text(const char *text)
{
	unsigned length = ndef_text_message(hce_message, sizeof(hce_message), text);

	if (length == 0) {
		return;
	}
	hce_message_length = length;
	hce_build_file();
}

static void
hce_set_uri(const char *uri)
{
	unsigned length = ndef_uri_message(hce_message, sizeof(hce_message), uri);

	if (length == 0) {
		return;
	}
	hce_message_length = length;
	hce_build_file();
}

/* ---- EMV L2 demo card (vayu_nfc_hce_card & HCE_CARD_EMV) --------------------------------------- */
#define HCE_CARD_NDEF           0x1u
#define HCE_CARD_EMV            0x2u
#define HCE_CARD_TRANSIT        0x4u
#define EMV_AID_MAX             3u
#define EMV_AID_LENGTH          7u
#define EMV_BUF                 240u

struct emv_aid {
	uint8_t aid[EMV_AID_LENGTH];
	const char *label;
	uint8_t priority;
};

static const struct emv_aid emv_aids[EMV_AID_MAX] = {
	{ { 0xa0, 0x00, 0x00, 0x06, 0x58, 0x10, 0x10 }, "MIR DEMO",   0x01 },
	{ { 0xa0, 0x00, 0x00, 0x00, 0x04, 0x10, 0x10 }, "MASTERCARD", 0x02 },
	{ { 0xa0, 0x00, 0x00, 0x00, 0x03, 0x10, 0x10 }, "VISA",       0x03 },
};
static const uint8_t emv_ppse_name[14] = {
	'2', 'P', 'A', 'Y', '.', 'S', 'Y', 'S', '.', 'D', 'D', 'F', '0', '1'
};

static uint8_t  emv_ppse[EMV_BUF];
static unsigned emv_ppse_length;
static uint8_t  emv_fci[EMV_AID_MAX][EMV_BUF];
static unsigned emv_fci_length[EMV_AID_MAX];
static uint8_t  emv_record[EMV_BUF];
static unsigned emv_record_length;
static uint8_t  emv_selected;
static uint8_t  emv_atc[2] = { 0x00, 0x01 };

struct emv_buf {
	uint8_t bytes[EMV_BUF];
	unsigned length;
};

static bool
emv_tlv1(struct emv_buf *out, uint8_t tag, const uint8_t *val, unsigned len)
{
	if (len > 0x7fu || out->length + 2u + len > sizeof(out->bytes)) return false;
	out->bytes[out->length++] = tag;
	out->bytes[out->length++] = (uint8_t)len;
	if (len != 0) memcpy(out->bytes + out->length, val, len);
	out->length += len;
	return true;
}

static bool
emv_tlv2(struct emv_buf *out, uint8_t t1, uint8_t t2, const uint8_t *val, unsigned len)
{
	if (len > 0x7fu || out->length + 3u + len > sizeof(out->bytes)) return false;
	out->bytes[out->length++] = t1;
	out->bytes[out->length++] = t2;
	out->bytes[out->length++] = (uint8_t)len;
	if (len != 0) memcpy(out->bytes + out->length, val, len);
	out->length += len;
	return true;
}

static bool
emv_build(void)
{
	struct emv_buf dir = { .length = 0 }, prop = { .length = 0 };
	struct emv_buf fci = { .length = 0 }, wrapped = { .length = 0 };

	for (unsigned i = 0; i < EMV_AID_MAX; i++) {
		struct emv_buf entry = { .length = 0 };
		if (!emv_tlv1(&entry, 0x4f, emv_aids[i].aid, EMV_AID_LENGTH) ||
		    !emv_tlv1(&entry, 0x50, (const uint8_t *)emv_aids[i].label, (unsigned)strlen(emv_aids[i].label)) ||
		    !emv_tlv1(&entry, 0x87, &emv_aids[i].priority, 1) ||
		    !emv_tlv1(&dir, 0x61, entry.bytes, entry.length)) {
			return false;
		}
	}
	if (!emv_tlv2(&prop, 0xbf, 0x0c, dir.bytes, dir.length) ||
	    !emv_tlv1(&fci, 0x84, emv_ppse_name, sizeof(emv_ppse_name)) ||
	    !emv_tlv1(&fci, 0xa5, prop.bytes, prop.length) ||
	    !emv_tlv1(&wrapped, 0x6f, fci.bytes, fci.length)) {
		return false;
	}
	memcpy(emv_ppse, wrapped.bytes, wrapped.length);
	emv_ppse_length = wrapped.length;

	for (unsigned i = 0; i < EMV_AID_MAX; i++) {
		struct emv_buf body = { .length = 0 }, inner = { .length = 0 }, out = { .length = 0 };
		static const uint8_t lang[2] = { 'r', 'u' };
		if (!emv_tlv1(&body, 0x50, (const uint8_t *)emv_aids[i].label, (unsigned)strlen(emv_aids[i].label)) ||
		    !emv_tlv1(&body, 0x87, &emv_aids[i].priority, 1) ||
		    !emv_tlv2(&body, 0x5f, 0x2d, lang, sizeof(lang)) ||
		    !emv_tlv1(&inner, 0x84, emv_aids[i].aid, EMV_AID_LENGTH) ||
		    !emv_tlv1(&inner, 0xa5, body.bytes, body.length) ||
		    !emv_tlv1(&out, 0x6f, inner.bytes, inner.length)) {
			return false;
		}
		memcpy(emv_fci[i], out.bytes, out.length);
		emv_fci_length[i] = out.length;
	}

	/* SFI 1, record 1: unassigned Luhn-valid demo PAN 9999000000000004 (BCD), Track-2 BCD, HAKIOS/DEMO */
	{
		struct emv_buf body = { .length = 0 }, rec = { .length = 0 };
		static const uint8_t pan[8] = { 0x99, 0x99, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04 };
		static const uint8_t track2[19] = {
			0x99, 0x99, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04,
			0xd2, 0x91, 0x22, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f
		};
		static const uint8_t cdol1[9] = { 0x9f, 0x02, 0x06, 0x9f, 0x03, 0x06, 0x9f, 0x1a, 0x02 };
		static const uint8_t expiry[3] = { 0x29, 0x12, 0x31 };
		static const uint8_t country[2] = { 0x06, 0x43 };
		static const uint8_t currency[2] = { 0x06, 0x43 };
		static const uint8_t auc[2] = { 0xff, 0x00 };

		if (!emv_tlv1(&body, 0x5a, pan, sizeof(pan)) ||
		    !emv_tlv1(&body, 0x57, track2, sizeof(track2)) ||
		    !emv_tlv2(&body, 0x5f, 0x20, (const uint8_t *)"HAKIOS/DEMO", 11) ||
		    !emv_tlv2(&body, 0x5f, 0x24, expiry, sizeof(expiry)) ||
		    !emv_tlv2(&body, 0x5f, 0x28, country, sizeof(country)) ||
		    !emv_tlv2(&body, 0x9f, 0x42, currency, sizeof(currency)) ||
		    !emv_tlv2(&body, 0x9f, 0x07, auc, sizeof(auc)) ||
		    !emv_tlv1(&body, 0x8c, cdol1, sizeof(cdol1)) ||
		    !emv_tlv1(&rec, 0x70, body.bytes, body.length)) {
			return false;
		}
		memcpy(emv_record, rec.bytes, rec.length);
		emv_record_length = rec.length;
	}
	return true;
}

static uint16_t
emv_command(const uint8_t *apdu, unsigned length, uint8_t *response, unsigned capacity,
    unsigned *response_length)
{
	uint8_t cla, ins, p1, p2;
	const uint8_t *data = NULL;
	unsigned lc = 0;

	*response_length = 0;
	if (length < 4) return SW_WRONG_LENGTH;
	cla = apdu[0]; ins = apdu[1]; p1 = apdu[2]; p2 = apdu[3];
	if (length > 5) {
		lc = apdu[4];
		if (5 + lc > length) return SW_WRONG_LENGTH;
		data = apdu + 5;
	}
	/* SELECT by DF name (PPSE or ADF) */
	if (cla == 0x00 && ins == 0xa4 && p1 == 0x04 && data != NULL) {
		if (lc == sizeof(emv_ppse_name) && memcmp(data, emv_ppse_name, lc) == 0) {
			emv_selected = 0;
			if (emv_ppse_length > capacity) return SW_WRONG_LENGTH;
			memcpy(response, emv_ppse, emv_ppse_length);
			*response_length = emv_ppse_length;
			say("hce: EMV SELECT PPSE -> %u B\n", emv_ppse_length);
			return SW_OK;
		}
		for (unsigned i = 0; i < EMV_AID_MAX; i++) {
			if (lc == EMV_AID_LENGTH && memcmp(data, emv_aids[i].aid, lc) == 0) {
				emv_selected = (uint8_t)(i + 1);
				if (emv_fci_length[i] > capacity) return SW_WRONG_LENGTH;
				memcpy(response, emv_fci[i], emv_fci_length[i]);
				*response_length = emv_fci_length[i];
				say("hce: EMV SELECT %s -> %u B\n", emv_aids[i].label, emv_fci_length[i]);
				return SW_OK;
			}
		}
		return SW_NOT_OURS;
	}
	/* GET PROCESSING OPTIONS (EMV Book 3: CLA 80, INS A8) */
	if (cla == 0x80 && ins == 0xa8) {
		static const uint8_t gpo[] = { 0x80, 0x06, 0x18, 0x00, 0x08, 0x01, 0x01, 0x00 };
		if (emv_selected == 0) return SW_CONDITIONS_NOT_SAT;
		if (sizeof(gpo) > capacity) return SW_WRONG_LENGTH;
		memcpy(response, gpo, sizeof(gpo));
		*response_length = sizeof(gpo);
		say("hce: EMV GPO -> AIP 1800 AFL 08010100\n");
		return SW_OK;
	}
	/* READ RECORD (CLA 00, INS B2): SFI 1, record 1 */
	if (cla == 0x00 && ins == 0xb2) {
		if (emv_selected == 0) return SW_CONDITIONS_NOT_SAT;
		if ((p2 >> 3) != 0x01 || p1 != 0x01) return SW_RECORD_NOT_FOUND;
		if (emv_record_length > capacity) return SW_WRONG_LENGTH;
		memcpy(response, emv_record, emv_record_length);
		*response_length = emv_record_length;
		say("hce: EMV READ RECORD 1/1 -> %u B\n", emv_record_length);
		return SW_OK;
	}
	/* GET DATA (CLA 80, INS CA) */
	if (cla == 0x80 && ins == 0xca) {
		if (p1 == 0x9f && p2 == 0x36 && capacity >= 5) {
			response[0] = 0x9f; response[1] = 0x36; response[2] = 0x02;
			response[3] = emv_atc[0]; response[4] = emv_atc[1];
			*response_length = 5;
			return SW_OK;
		}
		if (p1 == 0x9f && p2 == 0x17 && capacity >= 4) {
			response[0] = 0x9f; response[1] = 0x17; response[2] = 0x01; response[3] = 0x03;
			*response_length = 4;
			return SW_OK;
		}
		return SW_FILE_NOT_FOUND;
	}
	/* GENERATE AC (CLA 80, INS AE): honest refusal (no SE / no issuer keys) */
	if (cla == 0x80 && ins == 0xae) {
		say("hce: EMV GENERATE AC refused (6985): no SE / no issuer keys\n");
		return SW_CONDITIONS_NOT_SAT;
	}
	return SW_NOT_OURS;
}

static uint16_t
hce_select(const uint8_t *id, unsigned id_length, uint8_t p1)
{
	if (nfc_hce_profile != 0 && (nfc_hce_profile & HCE_CARD_NDEF) == 0) {
		return SW_FILE_NOT_FOUND;
	}
	if (p1 == 0x04) {                       /* by name: the NDEF application, and nothing else */
		if (id_length == sizeof(t4t_ndef_aid) && memcmp(id, t4t_ndef_aid, id_length) == 0) {
			hce_selected = 0;
			return SW_OK;
		}
		return SW_FILE_NOT_FOUND;
	}
	if (p1 != 0x00 || id_length != 2) {     /* by file id: the two files of the application */
		return SW_WRONG_P1P2;
	}
	if (((unsigned)id[0] << 8 | id[1]) == T4T_CC_FILE) {
		hce_selected = 1;
		return SW_OK;
	}
	if (((unsigned)id[0] << 8 | id[1]) == T4T_NDEF_FILE) {
		hce_selected = 2;
		return SW_OK;
	}
	return SW_FILE_NOT_FOUND;
}

/*
 * One command APDU, its answer's data and its status word. Only the short forms of Lc and Le are
 * taken (the files here are 1000 bytes at most), and the emulated file is the RAM one: UPDATE
 * BINARY writes it, NLEN follows the first two bytes, and a reboot puts the boot-arg's text back.
 */
static uint16_t
hce_command(const uint8_t *apdu, unsigned length, uint8_t *response, unsigned capacity,
    unsigned *response_length)
{
	uint8_t ins, p1, p2;
	const uint8_t *data = NULL;
	unsigned lc = 0, le = 0;

	*response_length = 0;
	if (length < 4) {
		return SW_WRONG_LENGTH;
	}
	if ((nfc_hce_profile & HCE_CARD_EMV) != 0) {
		uint16_t emv = emv_command(apdu, length, response, capacity, response_length);
		if (emv != SW_NOT_OURS) {
			return emv;
		}
		*response_length = 0;
	}
	if ((nfc_hce_profile & HCE_CARD_TRANSIT) != 0 && length >= 4) {
		static const uint8_t aid_desfire[7] = { 0xd2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x00 };
		static const uint8_t aid_mifare[8]  = { 0xa0, 0x00, 0x00, 0x03, 0x96, 0x56, 0x43, 0x41 };
		static const uint8_t aid_troika[7]  = { 0xf0, 0x54, 0x52, 0x4f, 0x49, 0x4b, 0x41 };
		static const uint8_t fci_tr[14] = {
			0x6f, 0x0c, 0x84, 0x07, 0xf0, 0x54, 0x52, 0x4f, 0x49, 0x4b, 0x41, 0xa5, 0x01, 0x01
		};
		static const uint8_t tkt_bin[16] = {
			'H', 'K', 'T', 'R', 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x20, 0x26, 0x12, 0x31
		};
		if (apdu[0] == 0x00 && apdu[1] == 0xa4 && apdu[2] == 0x04 && length > 5) {
			unsigned tlc = apdu[4];
			if (5u + tlc <= length &&
			    ((tlc == sizeof(aid_desfire) && memcmp(apdu + 5, aid_desfire, tlc) == 0) ||
			     (tlc == sizeof(aid_mifare)  && memcmp(apdu + 5, aid_mifare,  tlc) == 0) ||
			     (tlc == sizeof(aid_troika)  && memcmp(apdu + 5, aid_troika,  tlc) == 0))) {
				transit_selected = 1;
				if (sizeof(fci_tr) <= capacity) {
					memcpy(response, fci_tr, sizeof(fci_tr));
					*response_length = (unsigned)sizeof(fci_tr);
					say("hce: transit SELECT -> %u B\n", (unsigned)sizeof(fci_tr));
					return SW_OK;
				}
			}
		} else if (apdu[0] == 0x00 && apdu[1] == 0xb0 && transit_selected != 0) {
			unsigned toff = ((unsigned)apdu[2] << 8) | apdu[3];
			unsigned tle = (length >= 5 && apdu[4] != 0) ? apdu[4] : (unsigned)sizeof(tkt_bin);
			if (toff < sizeof(tkt_bin)) {
				if (tle > sizeof(tkt_bin) - toff) tle = (unsigned)sizeof(tkt_bin) - toff;
				if (tle <= capacity) {
					memcpy(response, tkt_bin + toff, tle);
					*response_length = tle;
					return SW_OK;
				}
			}
		}
	}
	if (apdu[0] != APDU_CLA_ISO) {
		return SW_CLA_NOT_SUPPORTED;
	}
	ins = apdu[1];
	p1 = apdu[2];
	p2 = apdu[3];
	if (length == 4) {
		le = 256;
	} else if (length == 5) {
		le = apdu[4] == 0 ? 256 : apdu[4];
	} else {
		lc = apdu[4];
		if (5 + lc > length) {
			return SW_WRONG_LENGTH;
		}
		data = apdu + 5;
		if (length == 6 + lc) {
			le = apdu[5 + lc] == 0 ? 256 : apdu[5 + lc];
		}
	}
	switch (ins) {
	case APDU_INS_SELECT:
		if (data == NULL || lc == 0) {
			return SW_WRONG_LENGTH;
		}
		return hce_select(data, lc, p1);
	case APDU_INS_READ_BINARY: {
		const uint8_t *file;
		unsigned size, offset = (unsigned)p1 << 8 | p2, count;

		if (hce_selected == 1) {
			file = hce_cc;
			size = HCE_CC_LENGTH;
		} else if (hce_selected == 2) {
			file = hce_file;
			size = hce_file_length;
		} else {
			return SW_NOT_ALLOWED;
		}
		if (offset > size) {
			return SW_WRONG_P1P2;
		}
		count = size - offset < le ? size - offset : le;
		if (count > capacity) {
			return SW_WRONG_LENGTH;
		}
		memcpy(response, file + offset, count);
		*response_length = count;
		return count < le ? SW_END_OF_FILE : SW_OK;
	}
	case APDU_INS_UPDATE_BINARY: {
		unsigned offset = (unsigned)p1 << 8 | p2;

		if (hce_selected != 2) {
			return SW_NOT_ALLOWED;
		}
		if (lc == 0 || offset + lc > sizeof(hce_file)) {
			return SW_WRONG_LENGTH;
		}
		memcpy(hce_file + offset, data, lc);
		if (offset + lc > hce_file_length) {
			hce_file_length = offset + lc;
		}
		if (offset < 2) {
			hce_message_length = (unsigned)hce_file[0] << 8 | hce_file[1];
			if (hce_message_length > sizeof(hce_file) - 2) {
				hce_message_length = (unsigned)sizeof(hce_file) - 2;
			}
			hce_file_length = 2 + hce_message_length;
		}
		return SW_OK;
	}
	}
	return SW_INS_NOT_SUPPORTED;
}

/* The answer: the data and its status word, in as many data packets as the connection needs. */
static int
hce_answer(const uint8_t *response, unsigned length)
{
	unsigned sent = 0;

	while (sent < length) {
		unsigned chunk = length - sent;
		bool more;

		if (chunk > rf.mtu) {
			chunk = rf.mtu;
		}
		more = sent + chunk < length;
		if (rf_take_credit(RF_CREDIT_WAIT_MS) < 0) {
			say("hce: no credit for the next %u bytes within %u ms\n", chunk, RF_CREDIT_WAIT_MS);
			return -1;
		}
		if (!rf_write_segment(more, response + sent, chunk)) {
			say("hce: the %u-byte answer is not sent%s\n", chunk,
			    bus_dead ? " (the bus failed 3 times in a row)" : "");
			return -1;
		}
		sent += chunk;
	}
	return 0;
}

/* One command from the terminal, read to its last segment, answered, and the traffic written down. */
static void
hce_session(void)
{
	static uint8_t command[2 + 255 + 1];
	static uint8_t response[NFC_BUF];
	uint64_t start = mach_absolute_time();
	unsigned commands = 0;

	if (hce_message_length == 0) {
		hce_set_text(nfc_text);
	}
	hce_build_file();
	say("hce: the terminal is in the field; a Type 4 tag with a %u-byte NDEF (%u-byte CC, MLe %u, "
	    "MLc %u)\n", hce_message_length, HCE_CC_LENGTH, HCE_MLE, HCE_MLC);
	if (rf_open(activation.credits, activation.max_payload, NCI_IF_ISO_DEP, 0x04) < 0) {
		return;
	}
	nfc_session_running = true;
	nfc_event_publish("hce start ndef=%u", hce_message_length);
	while (ms_since(start) < (uint64_t)nfc_secs * 1000) {
		enum rf_packet packet = rf_poll(200);
		unsigned used = 0, answered = 0, response_length = 0;
		uint8_t answer[NFC_BUF];
		uint16_t status;
		char shown[200];

		if (packet == RF_PACKET_ERROR) {
			break;
		}
		if (packet == RF_PACKET_DEACTIVATED) {
			say("hce: the terminal left the field after %u command%s\n", commands,
			    commands == 1 ? "" : "s");
			break;
		}
		if (packet != RF_PACKET_SEGMENT && packet != RF_PACKET_LAST) {
			continue;
		}
		for (;;) {
			if (used + rf_rx[2] > sizeof(command)) {
				say("hce: a %u-byte command does not fit this session's buffer\n", rf_rx[2]);
				used = 0;
				break;
			}
			memcpy(command + used, rf_rx + 3, rf_rx[2]);
			used += rf_rx[2];
			if (packet == RF_PACKET_LAST) {
				break;
			}
			packet = rf_poll(200);
			if (packet == RF_PACKET_ERROR || packet == RF_PACKET_DEACTIVATED) {
				used = 0;
				break;
			}
			if (packet != RF_PACKET_SEGMENT && packet != RF_PACKET_LAST) {
				used = 0;
				break;
			}
		}
		if (used < 4) {
			continue;
		}
		commands++;
		status = hce_command(command, used, answer, sizeof(answer) - 2, &response_length);
		hex_string(command, used, shown, sizeof(shown), NFC_SHOW_BYTES);
		say("hce: %u bytes in: %s\n", used, shown);
		hex_string(answer, response_length, shown, sizeof(shown), NFC_SHOW_BYTES);
		say("hce: %u bytes out, status %04x: %s\n", response_length, status, shown);
		nfc_event_publish("hce command=%u response=%u sw=%04x", used, response_length, status);
		answered = response_length;
		response[answered++] = (uint8_t)(status >> 8);
		response[answered++] = (uint8_t)status;
		if (hce_answer(response, answered) < 0) {
			break;
		}
	}
	rf.open = false;
	nfc_session_running = false;
	nfc_event_publish("hce stop commands=%u", commands);
}

/* ---- the event channel: tag and APDU events for userland ---------------------------------------- */

/*
 * Nothing else can see what a session found: the packets go to the log, and nfcd is not running
 * while the probe owns the bus. This kernel control is the channel userland opens -- the same
 * construction as the H4 transport of vayu_bt.c ("com.vayu.bt.uart", ctl_register with
 * CTL_FLAG_REG_SOCK_STREAM and no CTL_FLAG_PRIVILEGED, one client, ctl_enqueuedata toward it):
 * one line an event, and four lines back in ("ndef text ...", "ndef uri ...", "hce HEX", "status") to
 * say what the emulated card carries before a terminal is put on it -- and to hand the card one command
 * APDU without a terminal at all, which is how the tester src/vayu_nfc_ctl.c checks the NDEF
 * application's answers.
 */

#define NFC_EVENT_CTL           "com.vayu.nfc.events"
#define NFC_EVENT_LINE          512
#define NFC_EVENT_RECV          (8 * 1024)
#define NFC_EVENT_LOG_EVERY     100

static LCK_GRP_DECLARE(nfc_event_group, "vayu-nfc-events");
static LCK_MTX_DECLARE(nfc_event_lock, &nfc_event_group);

static kern_ctl_ref nfc_event_ctlref;
static bool nfc_event_registered;
static bool nfc_event_connected;
static kern_ctl_ref nfc_event_client;
static uint32_t nfc_event_unit;
static uint32_t nfc_event_sent;
static uint32_t nfc_event_refused;
static char nfc_event_line[NFC_EVENT_LINE];
static unsigned nfc_event_length;

/* One line to the client, when there is one: "verb key=value ..." and a newline. */
static void
nfc_event_publish(const char *format, ...)
{
	char line[NFC_EVENT_LINE + 2];
	va_list list;
	int length;
	errno_t error;
	uint32_t refused = 0, sent = 0;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line) - 1, format, list);
	va_end(list);
	if (length < 0) {
		return;
	}
	if ((unsigned)length > sizeof(line) - 2) {
		length = (int)sizeof(line) - 2;
	}
	line[length++] = '\n';
	line[length] = 0;

	/*
	 * The lock is held across ctl_enqueuedata(), so a disconnect cannot clear the client between
	 * the test and the enqueue; the callbacks are always invoked with the socket lock dropped, so
	 * nfc_event_lock -> socket lock is the only order.
	 */
	lck_mtx_lock(&nfc_event_lock);
	if (!nfc_event_connected) {
		lck_mtx_unlock(&nfc_event_lock);
		return;
	}
	error = ctl_enqueuedata(nfc_event_client, nfc_event_unit, line, (size_t)length, 0);
	sent = ++nfc_event_sent;
	if (error != 0) {
		refused = ++nfc_event_refused;
	}
	lck_mtx_unlock(&nfc_event_lock);

	if (error != 0 && (refused == 1 || refused % NFC_EVENT_LOG_EVERY == 0)) {
		say("events: %u lines were refused by the client (%d) of %u sent\n", refused, error, sent);
	}
}

/* The client's lines: what the emulated card carries, and what the driver's modes are. */
static void
nfc_event_command(const char *line)
{
	if (nfc_session_running) {
		nfc_event_publish("error busy");
		return;
	}
	if (strncmp(line, "ndef text ", 10) == 0) {
		hce_set_text(line + 10);
		if (hce_message_length == 0) {
			nfc_event_publish("error text-too-long");
			return;
		}
		say("events: the emulated card's NDEF is a Text record of %u bytes\n", hce_message_length);
		nfc_event_publish("ndef text bytes=%u", hce_message_length);
		return;
	}
	if (strncmp(line, "ndef uri ", 9) == 0) {
		hce_set_uri(line + 9);
		if (hce_message_length == 0) {
			nfc_event_publish("error uri-too-long");
			return;
		}
		say("events: the emulated card's NDEF is a URI record of %u bytes\n", hce_message_length);
		nfc_event_publish("ndef uri bytes=%u", hce_message_length);
		return;
	}
	if (strncmp(line, "card profile ", 13) == 0) {
		unsigned profile = (unsigned)strtoul(line + 13, NULL, 0);
		nfc_hce_profile = profile & (HCE_CARD_NDEF | HCE_CARD_EMV);
		if ((nfc_hce_profile & HCE_CARD_EMV) != 0 && emv_ppse_length == 0) {
			(void)emv_build();
		}
		say("events: hce profile=%#x (NDEF=%u EMV=%u)\n", nfc_hce_profile,
		    (nfc_hce_profile & HCE_CARD_NDEF) != 0, (nfc_hce_profile & HCE_CARD_EMV) != 0);
		nfc_event_publish("card profile=%u", nfc_hce_profile);
		return;
	}
	if (strncmp(line, "card uid ", 9) == 0) {
		unsigned got = nfc_parse_hex(line + 9, nfc_hce_uid, sizeof(nfc_hce_uid));
		if (got != 4 && got != 7 && got != 10) {
			nfc_event_publish("error uid-length");
			return;
		}
		nfc_hce_uid_length = got;
		nfc_event_publish("card uid=%s", line + 9);
		return;
	}
	if (strncmp(line, "hce ", 4) == 0) {
		/*
		 * The answer is bounded by the card's own MLe (HCE_MLE, the CC's 120 bytes): one event line
		 * carries its whole hex form, so what the tester reads back is the card's answer byte for
		 * byte and never a truncation. A reader that asks for more than MLe gets 6700, as the radio
		 * path does.
		 */
		uint8_t command[5 + 255], answer[HCE_MLE];
		unsigned length, response_length = 0;
		uint16_t status;
		char shown[2 * HCE_MLE + 4];

		length = nfc_parse_hex(line + 4, command, sizeof(command));
		if (length < 4) {
			nfc_event_publish("error apdu-not-hex");
			return;
		}
		if (hce_message_length == 0) {
			hce_set_text(nfc_text);
		}
		hce_build_file();
		/*
		 * The card's own answer to one C-APDU, with no terminal and no PN553 in the way: the same
		 * hce_command() a Listen activation hands the terminal's APDUs to, so the tester sees exactly
		 * what a reader would (its status word included: 9000, 6282, 6A82, 6D00, 6E00).
		 */
		status = hce_command(command, length, answer, sizeof(answer), &response_length);
		hex_string(answer, response_length, shown, sizeof(shown), HCE_MLE);
		say("events: hce: %u-byte command, %u-byte answer, status %04x: %s\n", length,
		    response_length, status, shown);
		nfc_event_publish("hce command=%u response=%u sw=%04x data=%s", length, response_length,
		    status, shown);
		return;
	}
	if (strcmp(line, "status") == 0) {
		nfc_event_publish("status tag_hce=%u rw=%u write=%u card=%u listen=%u ndef=%u apdu=%u "
		    "nci_user=%u profile=%u uid=%u", nfc_tag_hce, nfc_rw, nfc_ndef_write, nfc_hce, nfc_listen,
		    hce_message_length, nfc_apdu_length, nfc_nci_user, nfc_hce_profile, nfc_hce_uid_length);
		return;
	}
	nfc_event_publish("error unknown-command");
}

static errno_t
nfc_event_connect(kern_ctl_ref ref, struct sockaddr_ctl *sac, void **unitinfo)
{
	char name[64];
	uint32_t busy;

	*unitinfo = NULL;
	lck_mtx_lock(&nfc_event_lock);
	if (nfc_event_connected) {
		if (nfc_event_client == ref && nfc_event_unit == sac->sc_unit) {
			lck_mtx_unlock(&nfc_event_lock);
			return 0;                       /* the same socket, not a second client */
		}
		busy = nfc_event_unit;
		lck_mtx_unlock(&nfc_event_lock);
		say("events: a second client (unit %u) is refused: unit %u has the channel\n",
		    (unsigned)sac->sc_unit, (unsigned)busy);
		return EBUSY;
	}
	nfc_event_client = ref;
	nfc_event_unit = sac->sc_unit;
	nfc_event_connected = true;
	nfc_event_length = 0;
	lck_mtx_unlock(&nfc_event_lock);

	name[0] = 0;
	proc_selfname(name, sizeof(name));
	say("events: client unit %u, pid %d (%s)\n", (unsigned)sac->sc_unit, proc_selfpid(), name);
	return 0;
}

static errno_t
nfc_event_disconnect(kern_ctl_ref ref, u_int32_t unit, __unused void *unitinfo)
{
	bool ours = false;

	lck_mtx_lock(&nfc_event_lock);
	if (nfc_event_connected && nfc_event_client == ref && nfc_event_unit == unit) {
		nfc_event_client = NULL;
		nfc_event_unit = 0;
		nfc_event_connected = false;
		nfc_event_length = 0;
		ours = true;
	}
	lck_mtx_unlock(&nfc_event_lock);
	if (ours) {
		say("events: unit %u is gone\n", (unsigned)unit);
	}
	return 0;
}

/* The client's bytes: lines split on '\n', and the mbuf chain freed as kern_control.h asks. */
static errno_t
nfc_event_send(__unused kern_ctl_ref ref, __unused u_int32_t unit, __unused void *unitinfo, mbuf_t m,
    __unused int flags)
{
	uint8_t chunk[NFC_EVENT_LINE + 1];
	unsigned count = 0;

	if (m == NULL) {
		return 0;
	}
	for (mbuf_t n = m; n != NULL; n = mbuf_next(n)) {
		const uint8_t *bytes = (const uint8_t *)mbuf_data(n);
		size_t length = mbuf_len(n);

		for (size_t i = 0; bytes != NULL && i < length && count < sizeof(chunk); i++) {
			chunk[count++] = bytes[i];
		}
	}
	mbuf_freem(m);

	for (unsigned i = 0; i < count; i++) {
		char line[NFC_EVENT_LINE];
		bool complete = false;

		lck_mtx_lock(&nfc_event_lock);
		if (chunk[i] == '\n') {
			if (nfc_event_length != 0) {
				nfc_event_line[nfc_event_length] = 0;
				memcpy(line, nfc_event_line, nfc_event_length + 1);
				complete = true;
			}
			nfc_event_length = 0;
		} else if (chunk[i] != '\r' && nfc_event_length + 1 < sizeof(nfc_event_line)) {
			nfc_event_line[nfc_event_length++] = (char)chunk[i];
		}
		lck_mtx_unlock(&nfc_event_lock);
		if (complete) {
			nfc_event_command(line);
		}
	}
	return 0;
}

static bool
nfc_event_register(void)
{
	struct kern_ctl_reg reg;
	errno_t error;

	if (nfc_event_registered) {
		return true;
	}
	bzero(&reg, sizeof(reg));
	strlcpy(reg.ctl_name, NFC_EVENT_CTL, sizeof(reg.ctl_name));
	reg.ctl_name[sizeof(reg.ctl_name) - 1] = 0;
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
	reg.ctl_sendsize = NFC_EVENT_LINE;
	reg.ctl_recvsize = NFC_EVENT_RECV;
	reg.ctl_connect = nfc_event_connect;
	reg.ctl_disconnect = nfc_event_disconnect;
	reg.ctl_send = nfc_event_send;
	error = ctl_register(&reg, &nfc_event_ctlref);
	if (error != 0) {
		say("events: ctl_register(\"%s\") failed: %d\n", NFC_EVENT_CTL, error);
		nfc_event_ctlref = NULL;
		return false;
	}
	nfc_event_registered = true;
	say("events: \"%s\" registered (SOCK_STREAM: events out, \"ndef text|uri ...\", \"hce HEX\" and "
	    "\"status\" in)\n", NFC_EVENT_CTL);
	return true;
}

/* ---- the read/write session of one activation (vayu_nfc_tag_hce & 1) --------------------------- */

static uint8_t ndef_read_buffer[NDEF_MAX];
static uint8_t ndef_write_message[NDEF_MAX];
static unsigned ndef_write_length;

/* Which mapping the activation's protocol has: T2T and T3T in the Frame interface, T4T over ISO-DEP. */
static int
tag_ndef_read(uint8_t *message, unsigned capacity, unsigned *length)
{
	if (activation.interface == NCI_IF_ISO_DEP) {
		return t4t_ndef_read(message, capacity, length);
	}
	switch (activation.protocol) {
	case 0x02:
		return t2t_ndef_read(message, capacity, length);
	case 0x03:
		return t3t_ndef_read(message, capacity, length);
	}
	say("rw: %s in interface %#x has no NDEF mapping this session carries (T2T, T3T, ISO-DEP)\n",
	    protocol_name(activation.protocol), activation.interface);
	return -1;
}

static int
tag_ndef_write(void)
{
	static uint8_t verify[NDEF_MAX];
	unsigned verified = 0;
	int error;

	if (ndef_write_length == 0) {
		say("rw: nothing to write: the Text record of vayu_nfc_text is empty\n");
		nfc_event_publish("write empty");
		return -1;
	}
	if (activation.interface == NCI_IF_ISO_DEP) {
		error = t4t_ndef_write(ndef_write_message, ndef_write_length);
	} else if (activation.protocol == 0x02) {
		error = t2t_ndef_write(ndef_write_message, ndef_write_length);
	} else if (activation.protocol == 0x03) {
		error = t3t_ndef_write(ndef_write_message, ndef_write_length);
	} else {
		say("rw: %s: nothing is written for this protocol\n", protocol_name(activation.protocol));
		nfc_event_publish("write unsupported protocol=%u", activation.protocol);
		return -1;
	}
	if (error < 0) {
		nfc_event_publish("write failed");
		return -1;
	}
	if (tag_ndef_read(verify, sizeof(verify), &verified) < 0) {
		say("rw: the tag took the write but its NDEF cannot be read back\n");
		nfc_event_publish("write unverified");
		return -1;
	}
	if (verified == ndef_write_length && memcmp(verify, ndef_write_message, verified) == 0) {
		say("rw: %u bytes written and read back byte for byte\n", verified);
		nfc_event_publish("write ok bytes=%u", verified);
		return 0;
	}
	say("rw: the tag reads back %u bytes, not the %u that were written\n", verified, ndef_write_length);
	nfc_event_publish("write mismatch read=%u", verified);
	return -1;
}

/* The one APDU of vayu_nfc_apdu, answered by the tag the activation found. */
static void
tag_apdu(void)
{
	static uint8_t response[NFC_BUF];
	unsigned got = 0;
	uint16_t status = 0;
	char shown[200];

	if (apdu_transmit(nfc_apdu, nfc_apdu_length, nfc_apdu_length - 1, response, sizeof(response) - 2,
	    &got, &status) < 0) {
		say("rw: the APDU of vayu_nfc_apdu is not answered\n");
		nfc_event_publish("apdu failed");
		return;
	}
	hex_string(nfc_apdu, nfc_apdu_length, shown, sizeof(shown), NFC_SHOW_BYTES);
	say("rw: APDU %s\n", shown);
	hex_string(response, got, shown, sizeof(shown), NFC_SHOW_BYTES);
	say("rw: %u bytes back, status %04x: %s\n", got, status, shown);
	nfc_event_publish("apdu bytes=%u sw=%04x response=%s", got, status, shown);
}

/*
 * One activation's session: the NDEF is read, written when vayu_nfc_tag_hce bit 1 asks for it (and read
 * back), and the APDU of vayu_nfc_apdu is exchanged. The connection is opened here and given back by
 * the caller's RF_DEACTIVATE.
 */
static int
tag_session(void)
{
	unsigned length = 0;
	char described[240];
	bool read_ok;

	if (rf_open(activation.credits, activation.max_payload, activation.interface,
	    activation.protocol) < 0) {
		nfc_event_publish("session refused protocol=%u interface=%u", activation.protocol,
		    activation.interface);
		return 0;
	}
	nfc_session_running = true;
	read_ok = tag_ndef_read(ndef_read_buffer, sizeof(ndef_read_buffer), &length) == 0;
	if (read_ok) {
		ndef_describe(ndef_read_buffer, length, described, sizeof(described));
		say("rw: NDEF %u bytes: %s\n", length, described);
		nfc_event_publish("ndef bytes=%u %s", length, described);
	} else {
		say("rw: no NDEF was read\n");
		nfc_event_publish("ndef failed");
	}
	if (nfc_ndef_write != 0) {
		(void)tag_ndef_write();
	}
	if (nfc_apdu_length != 0) {
		if (activation.interface == NCI_IF_ISO_DEP) {
			tag_apdu();
		} else {
			say("rw: vayu_nfc_apdu needs an ISO-DEP activation; %s here\n",
			    protocol_name(activation.protocol));
		}
	}
	rf.open = false;
	nfc_session_running = false;
	return read_ok ? 1 : 0;
}

/* "aabbcc" (or "aa:bb:cc") -> bytes; 0 on a non-hex character, a half byte, or too long a field. */
static unsigned
nfc_parse_hex(const char *text, uint8_t *out, unsigned capacity)
{
	unsigned digits = 0, length = 0;

	for (const char *c = text; *c != 0; c++) {
		unsigned value;

		if (*c >= '0' && *c <= '9') {
			value = (unsigned)(*c - '0');
		} else if (*c >= 'a' && *c <= 'f') {
			value = (unsigned)(*c - 'a' + 10);
		} else if (*c >= 'A' && *c <= 'F') {
			value = (unsigned)(*c - 'A' + 10);
		} else if (*c == ':' || *c == '-') {
			continue;
		} else {
			return 0;
		}
		if (length == capacity) {
			return 0;
		}
		if (digits == 0) {
			out[length] = (uint8_t)(value << 4);
		} else {
			out[length++] |= (uint8_t)value;
		}
		digits = (digits + 1) & 1;
	}
	return digits == 0 ? length : 0;
}

/* ---- step 3's commands ------------------------------------------------------------------------- */

static int
rf_deactivate(uint8_t type, bool report)
{
	uint8_t command[4] = { 0x21, 0x06, 0x01, type };
	uint8_t packet[NFC_BUF];
	uint8_t status = 0xff;
	bool have_response = false, have_notification = false;
	uint64_t start;

	if (!nfc_write(command, sizeof(command))) {
		say("3: RF_DEACTIVATE_CMD(%#x) is not sent%s\n", type,
		    bus_dead ? " (the bus failed 3 times in a row)" : "");
		return -1;
	}
	start = mach_absolute_time();
	while (ms_since(start) < 100 && (!have_response || !have_notification)) {
		unsigned length = nfc_recv(packet, sizeof(packet), 20);

		if (bus_dead) {
			return -1;
		}
		if (length == 0) {
			continue;
		}
		if (length >= 4 && packet[0] == (NCI_MT_RSP | NCI_GID_RF) && packet[1] == 0x06) {
			have_response = true;
			status = packet[3];
			if (report || status != 0) {
				say("3: RF_DEACTIVATE_RSP(%#x): status %#x (raw above)\n", type, status);
			}
		} else if (length >= 5 && packet[0] == (NCI_MT_NTF | NCI_GID_RF) && packet[1] == 0x06) {
			have_notification = true;
			if (report || status != 0) {
				say("3: RF_DEACTIVATE_NTF: type %#x, reason %#x (raw above)\n", packet[3], packet[4]);
			}
		}
	}
	if (!have_response) {
		say("3: RF_DEACTIVATE_CMD(%#x): no response within 100 ms\n", type);
		return -1;
	}
	if (!have_notification && (report || status != 0)) {
		say("3: RF_DEACTIVATE_CMD(%#x): no notification within 100 ms\n", type);
	}
	if (status != 0x00) {
		say("3: RF_DEACTIVATE_CMD(%#x): status %#x\n", type, status);
		return -1;
	}
	return 0;
}

/* 21 03 len n [tech 0x01]*n */
static unsigned
build_discover(uint8_t *command, const unsigned *tech, unsigned count)
{
	command[0] = 0x21;
	command[1] = 0x03;
	command[2] = (uint8_t)(1 + 2 * count);     /* n + n (tech, frequency) pairs; nfc1 sent 1 + n: status 0x05 (run 034430) */
	command[3] = (uint8_t)count;
	for (unsigned i = 0; i < count; i++) {
		command[4 + 2 * i] = (uint8_t)tech[i];
		command[5 + 2 * i] = 0x01;
	}
	return 4 + 2 * count;
}

/* ---- step 3 ------------------------------------------------------------------------------------ */

static int
step3(void)
{
	uint8_t packet[NFC_BUF], command[32];
	unsigned tech[4], tech_count = 0;
	unsigned length, activations = 0, errors = 0, generic_streak = 0;
	uint64_t start, beat;
	uint8_t status = 0xff;
	bool with_mifare = true, with_v;
	bool have_selected = false, step4_done = false, step4_attempted = false, step4_skip_said = false;
	bool stop_after_step4 = false;
	int result = 0;

	if (nfc_listen) {
		say("3: listen: Listen-A (%#x) only, the poll technologies of vayu_nfc_tech are not used\n",
		    NCI_TECH_A_LISTEN);
	} else if (nfc_tech == 0) {
		say("3: vayu_nfc_tech=%#x selects no technology\n", nfc_tech);
		return -1;
	}

	/* 1. RF_DISCOVER_MAP_CMD: protocol 0x01..0x04 and NXP's 0x80, all in poll mode; the card's
	 *    side maps ISO-DEP in Listen mode alone (the plan's §2.1: 04 02 02). */
	{
		static const uint8_t entries[5][3] = {
			{ 0x01, 0x01, NCI_IF_FRAME },           /* T1T -> Frame */
			{ 0x02, 0x01, NCI_IF_FRAME },           /* T2T -> Frame */
			{ 0x03, 0x01, NCI_IF_FRAME },           /* T3T -> Frame */
			{ 0x04, 0x01, NCI_IF_ISO_DEP },         /* ISO-DEP -> ISO-DEP */
			{ 0x80, 0x01, NCI_IF_TAG_CMD },         /* NXP MIFARE Classic -> tag command (HYPOTHESIS) */
		};
		static const uint8_t listen_entries[1][3] = {
			{ 0x04, 0x02, NCI_IF_ISO_DEP },         /* ISO-DEP -> ISO-DEP, Listen mode (plan §2.1) */
		};
		const uint8_t (*chosen)[3] = nfc_listen ? listen_entries : entries;
		unsigned count;

	retry_map:
		count = nfc_listen ? 1 : with_mifare ? 5 : 4;
		command[0] = 0x21;
		command[1] = 0x00;
		command[2] = (uint8_t)(1 + 3 * count);
		command[3] = (uint8_t)count;
		for (unsigned i = 0; i < count; i++) {
			memcpy(command + 4 + 3 * i, chosen[i], 3);
		}
		if (!nfc_write(command, 4 + 3 * count)) {
			say("3: RF_DISCOVER_MAP_CMD is not sent%s\n",
			    bus_dead ? " (the bus failed 3 times in a row)" : "");
			return -1;
		}
		length = wait_rsp(NCI_MT_RSP | NCI_GID_RF, 0x00, packet, sizeof(packet), 100);
		if (length < 4) {
			say("3: RF_DISCOVER_MAP_CMD: no response within 100 ms%s\n",
			    bus_dead ? " (the bus failed 3 times)" : "");
			return -1;
		}
		status = packet[3];
		if (status != 0x00 && with_mifare && !nfc_listen) {
			say("3: RF_DISCOVER_MAP_CMD: status %#x with the MIFARE Classic entry: retrying without it\n",
			    status);
			with_mifare = false;
			goto retry_map;
		}
		if (status != 0x00) {
			say("3: RF_DISCOVER_MAP_CMD: status %#x: failed\n", status);
			return -1;
		}
	}

	/* 2. RF_DISCOVER_CMD with the technologies vayu_nfc_tech asks for -- or Listen-A alone. */
	if (nfc_listen) {
		tech[tech_count++] = NCI_TECH_A_LISTEN;         /* the card's side: no poll technology beside it */
		with_v = false;
	} else {
		if (nfc_tech & 0x1) {
			tech[tech_count++] = NCI_TECH_A;
		}
		if (nfc_tech & 0x2) {
			tech[tech_count++] = NCI_TECH_B;
		}
		if (nfc_tech & 0x4) {
			tech[tech_count++] = NCI_TECH_F;
		}
		with_v = (nfc_tech & 0x8) != 0;
		if (with_v) {
			tech[tech_count++] = NCI_TECH_V;
		}
	}
retry_discover:
	if (tech_count == 0) {
		say("3: RF_DISCOVER_CMD: no technology left after dropping NFC-V\n");
		return -1;
	}
	length = build_discover(command, tech, tech_count);
	if (!nfc_write(command, length)) {
		say("3: RF_DISCOVER_CMD is not sent%s\n", bus_dead ? " (the bus failed 3 times in a row)" : "");
		return -1;
	}
	length = wait_rsp(NCI_MT_RSP | NCI_GID_RF, 0x03, packet, sizeof(packet), 100);
	if (length < 4) {
		say("3: RF_DISCOVER_CMD: no response within 100 ms%s\n",
		    bus_dead ? " (the bus failed 3 times)" : "");
		return -1;
	}
	status = packet[3];
	if (status != 0x00 && with_v) {
		say("3: RF_DISCOVER_CMD: status %#x with NFC-V: retrying without it\n", status);
		with_v = false;
		tech_count--;
		goto retry_discover;
	}
	if (status != 0x00) {
		say("3: RF_DISCOVER_CMD: status %#x: failed\n", status);
		return -1;
	}

	if (nfc_listen) {
		say("3: listen for %u s: waiting for a terminal's field\n", nfc_secs);
	} else {
		say("3: polling for %u s, tech mask %#x\n", nfc_secs, nfc_tech);
	}
	i2c_quiet = true;               /* the long polling: no per-transaction pin line, packets still logged */
	start = mach_absolute_time();
	beat = start;
	while (result == 0 && ms_since(start) < (uint64_t)nfc_secs * 1000) {
		length = nfc_recv(packet, sizeof(packet), 200);
		if (bus_dead) {
			say("3: the I2C bus failed 3 times in a row: stopping\n");
			result = -1;
			break;
		}
		if (length != 0) {
			if (packet[0] == (NCI_MT_NTF | NCI_GID_RF) && packet[1] == 0x05) {
				/* 61 05 RF_INTF_ACTIVATED_NTF. */
				bool activated_here = false;

				if (length < 10 || packet[2] < 7 || 10 + (unsigned)packet[9] > length) {
					say("3: RF_INTF_ACTIVATED_NTF of %u bytes: short, not decoded\n", length);
				} else {
					struct tag_info info;
					uint8_t id = packet[3], interface = packet[4], protocol = packet[5];
					uint8_t tech_and_mode = packet[6], credits = packet[8];
					unsigned parameters = packet[9];
					char uid[64], extra[64];
					bool first_time = false;

					activated_here = true;
					activations++;
					activation.valid = true;
					activation.discovery_id = id;
					activation.interface = interface;
					activation.protocol = protocol;
					activation.tech = tech_and_mode;
					activation.credits = credits;
					activation.max_payload = packet[7];
					nci_credits = credits;
					have_selected = false;
					if (tag_decode(tech_and_mode, packet + 10, parameters, &info)) {
						format_uid(uid, sizeof(uid), &info);
						format_extra(extra, sizeof(extra), &info);
						first_time = uid_first_seen(&info);
						if (!uid_recently_printed(&info)) {
							say("3: TAG #%u: tech %s, protocol %s, interface %#x, uid %s%s\n",
							    activations, tech_name(tech_and_mode), protocol_name(protocol),
							    interface, uid, extra);
							uid_remember(&info);
						}
					} else {
						char shown[200];

						hex_string(packet + 10, parameters, shown, sizeof(shown),
						    NFC_SHOW_BYTES);
						say("3: TAG #%u: tech %s, protocol %s, interface %#x, parameters: %s\n",
						    activations, tech_name(tech_and_mode), protocol_name(protocol),
						    interface, shown);
					}

					if (nfc_rw != 0) {
						/*
						 * vayu_nfc_tag_hce bit 0: the whole NDEF of this activation --
						 * read, written when asked, and the APDU of
						 * vayu_nfc_apdu exchanged -- instead of step 4's one
						 * page. Once per UID: a tag left in the field is not
						 * read again at every activation.
						 */
						if (first_time) {
							step4_attempted = true;
							if (tag_session() > 0) {
								step4_done = true;
								nfc_step4_read_ok = true;
							} else if (!nfc_step4_read_ok) {
								nfc_step4_failed = true;
							}
						}
					} else if (nfc_level >= 4 && !step4_done && !step4_attempted &&
					    activation.protocol == 0x02 &&
					    activation.interface == NCI_IF_FRAME) {
						if (activation.credits == 0) {
							if (!step4_skip_said) {
								step4_skip_said = true;
								say("4: no credits for the static RF connection: not read\n");
							}
						} else {
							int read;

							step4_attempted = true;
							read = step4_read();
							if (read > 0) {
								step4_done = true;
								nfc_step4_read_ok = true;
							} else {
								nfc_step4_failed = true;
								stop_after_step4 = true;
							}
						}
					} else if (nfc_level >= 4 && !step4_done && !step4_skip_said) {
						step4_skip_said = true;
						say("4: not a Type 2 tag in the Frame interface (protocol %s, "
						    "interface %#x): not read\n", protocol_name(protocol), interface);
					}
				}
				generic_streak = 0;
				if (activated_here && nfc_listen && nfc_hce != 0) {
					/*
					 * vayu_nfc_tag_hce bit 2: the card's side answers. The NDEF
					 * takes the terminal's APDUs on this connection until the field
					 * goes (61 06) or the polling time ends; the connection is still
					 * never deactivated from here.
					 */
					hce_session();
				} else if (activated_here && nfc_listen) {
					/*
					 * The card's side, measured only: the terminal drives the
					 * exchange now, so the connection is left alone and the traffic
					 * is only logged until the field goes (61 06) or the polling time
					 * ends.
					 */
					say("3: listen: the terminal is talking to us, no deactivation from here\n");
				} else if (activated_here) {
					/* Deactivate back to discovery; during the long polling only a refusal is shown. */
					if (rf_deactivate(0x03, !i2c_quiet) < 0 && result == 0) {
						result = -1;
					}
					have_selected = false;
					if (result < 0 || stop_after_step4) {
						break;
					}
				}
			} else if (packet[0] == (NCI_MT_NTF | NCI_GID_RF) && packet[1] == 0x03) {
				/* 61 03 RF_DISCOVER_NTF: several tags in the field. */
				if (length < 8 || 7 + (unsigned)packet[6] >= length) {
					say("3: RF_DISCOVER_NTF of %u bytes: short, not decoded\n", length);
				} else {
					struct tag_info info;
					uint8_t id = packet[3], protocol = packet[4], tech_and_mode = packet[5];
					unsigned parameters = packet[6];
					uint8_t notification_type = packet[7 + parameters];
					char uid[64], extra[64];

					if (tag_decode(tech_and_mode, packet + 7, parameters, &info)) {
						format_uid(uid, sizeof(uid), &info);
						format_extra(extra, sizeof(extra), &info);
						say("3: RF_DISCOVER_NTF: id %u, protocol %s, tech %s, uid %s%s\n", id,
						    protocol_name(protocol), tech_name(tech_and_mode), uid, extra);
					} else {
						char shown[200];

						hex_string(packet + 7, parameters, shown, sizeof(shown),
						    NFC_SHOW_BYTES);
						say("3: RF_DISCOVER_NTF: id %u, protocol %s, tech %s, "
						    "parameters: %s\n", id, protocol_name(protocol),
						    tech_name(tech_and_mode), shown);
					}
					if ((notification_type == 0x00 || notification_type == 0x01) && !have_selected) {
						uint8_t select[6] = { 0x21, 0x04, 0x03, id, protocol,
							protocol == 0x04 ? NCI_IF_ISO_DEP :
							protocol == 0x80 ? NCI_IF_TAG_CMD : NCI_IF_FRAME };

						if (!nfc_write(select, sizeof(select))) {
							say("3: RF_DISCOVER_SELECT_CMD is not sent%s\n",
							    bus_dead ? " (the bus failed 3 times in a row)" : "");
							result = -1;
						} else {
							length = wait_rsp(NCI_MT_RSP | NCI_GID_RF, 0x04,
							    packet, sizeof(packet), 100);
							if (length < 4) {
								say("3: RF_DISCOVER_SELECT_CMD: no response\n");
							} else if (packet[3] != 0x00) {
								say("3: RF_DISCOVER_SELECT_CMD: status %#x\n",
								    packet[3]);
							} else {
								have_selected = true;
							}
						}
					}
				}
				generic_streak = 0;
			} else if (packet[0] == (NCI_MT_NTF | NCI_GID_CORE) && packet[1] == 0x07) {
				/* 60 07 CORE_GENERIC_ERROR_NTF. */
				errors++;
				generic_streak++;
				say("3: CORE_GENERIC_ERROR_NTF: status %#x%s\n",
				    length >= 4 ? packet[3] : 0xff, generic_streak >= 20 ? " (20 in a row: stopping)" : "");
				if (generic_streak >= 20) {
					result = -1;
					break;
				}
			} else if (packet[0] == (NCI_MT_NTF | NCI_GID_CORE) && packet[1] == 0x08) {
				/* 60 08 CORE_INTERFACE_ERROR_NTF. */
				errors++;
				generic_streak = 0;
				say("3: CORE_INTERFACE_ERROR_NTF: status %#x\n", length >= 4 ? packet[3] : 0xff);
			} else if (packet[0] == (NCI_MT_NTF | NCI_GID_CORE) && packet[1] == 0x06) {
				/* 60 06 CORE_CONN_CREDITS_NTF: update silently. */
				update_credits(packet, length);
				generic_streak = 0;
			} else if (packet[0] == (NCI_MT_NTF | NCI_GID_RF) && packet[1] == 0x07) {
				/* 61 07 RF_FIELD_INFO_NTF: the terminal's field came (01) or went (00). */
				say("3: RF_FIELD_INFO_NTF: the terminal's field %s\n",
				    length >= 4 && packet[3] != 0 ? "is on" : "is gone");
				generic_streak = 0;
			} else {
				generic_streak = 0;
				say("3: another packet: %u bytes (raw above)\n", length);
			}
		}
		if (ms_since(beat) >= 10000) {
			unsigned elapsed = (unsigned)ms_since(start);
			unsigned left = (unsigned)nfc_secs * 1000 > elapsed ?
			    ((unsigned)nfc_secs * 1000 - elapsed) / 1000 : 0;

			say("3: polling, %u s left, %u tags seen, %u errors\n", left, activations, errors);
			beat = mach_absolute_time();
		}
	}
	i2c_quiet = false;

	/* 4. Back to idle, then the summary. */
	if (!bus_dead) {
		(void)rf_deactivate(0x00, true);
	}
	if (nfc_level >= 4 && !step4_done && !step4_attempted && !step4_skip_said) {
		say("4: no Type 2 tag was activated in the Frame interface: nothing read\n");
	}
	say("3: %u activations, %u distinct uids\n", activations, distinct_seen);
	return result;
}

/* ---- the I2C lock, shared by steps 2-4 and the nfcd bridge ------------------------------------- */

static lck_grp_t *nfc_lock_group;
static lck_mtx_t nfc_lock;
static bool nfc_lock_ready;

static bool
nfc_lock_init(void)
{
	if (nfc_lock_ready) {
		return true;
	}
	nfc_lock_group = lck_grp_alloc_init("vayu_nfc", LCK_GRP_ATTR_NULL);
	if (nfc_lock_group == NULL) {
		say("the I2C lock's group cannot be allocated\n");
		return false;
	}
	lck_mtx_init(&nfc_lock, nfc_lock_group, LCK_ATTR_NULL);
	nfc_lock_ready = true;
	return true;
}

static void
nfc_bus_lock(void)
{
	if (nfc_lock_ready) {
		lck_mtx_lock(&nfc_lock);
	}
}

static void
nfc_bus_unlock(void)
{
	if (nfc_lock_ready) {
		lck_mtx_unlock(&nfc_lock);
	}
}

/* ---- the thread -------------------------------------------------------------------------------- */

static bool nfc_nci_register(void);     /* the raw NCI channel, defined with the nfcd bridge below */

static bool
map_pins(void)
{
	bool ok = true;

	north_i2c = ml_io_map(TLMM_NORTH_PHYS + TLMM_PIN_STRIDE * PIN_SDA, 2 * TLMM_PIN_STRIDE);
	if (north_i2c == 0) {
		say("cannot map the TLMM window for gpio%u/%u at %#lx\n", PIN_SDA, PIN_SCL,
		    (unsigned long)(TLMM_NORTH_PHYS + TLMM_PIN_STRIDE * PIN_SDA));
		ok = false;
	}
	north_ven = ml_io_map(TLMM_NORTH_PHYS + TLMM_PIN_STRIDE * PIN_VEN, TLMM_PIN_STRIDE);
	if (north_ven == 0) {
		say("cannot map the TLMM window for gpio%u at %#lx\n", PIN_VEN,
		    (unsigned long)(TLMM_NORTH_PHYS + TLMM_PIN_STRIDE * PIN_VEN));
		ok = false;
	}
	east_nfc = ml_io_map(TLMM_EAST_PHYS + TLMM_PIN_STRIDE * PIN_IRQ, 2 * TLMM_PIN_STRIDE);
	if (east_nfc == 0) {
		say("cannot map the TLMM window for gpio%u/%u at %#lx\n", PIN_IRQ, PIN_FIRM,
		    (unsigned long)(TLMM_EAST_PHYS + TLMM_PIN_STRIDE * PIN_IRQ));
		ok = false;
	}
	return ok;
}

static void
nfc_thread(__unused void *parameter, __unused wait_result_t result_thread)
{
	unsigned reached = 0;
	bool bus_locked = false;

	say("starting: %u step%s asked, xnu_tlmm %u, secs %u, tech %#x, pause %u ms, listen %u\n", nfc_level_wanted,
	    nfc_level_wanted == 1 ? "" : "s", nfc_xnu_tlmm, nfc_secs, nfc_tech, nfc_pause, nfc_listen);
	if (nfc_pause != 0) {
		delay_for_interval(nfc_pause, NSEC_PER_MSEC);
	}

	if (!map_pins()) {
		say("1: the pin windows are not mapped: nothing read\n");
		goto out;
	}
	if (step1() < 0) {
		goto out;
	}
	reached = 1;

	if (nfc_level >= 2) {
		if (!nfc_xnu_tlmm) {
			say("steps >= 2 need vayu_nfc_xnu_tlmm=1 (this port's TLMM exception): stopping after step 1\n");
			goto out;
		}
		if (!ven_is_on() || !firm_is_low() || !i2c_pins_are_gpio()) {
			say("2: refused: ven %s, firm %s, i2c pins %s (need ven on, firm low and both I2C pins "
			    "function 0; loader vayu_nfc_pins=1)\n", ven_is_on() ? "on" : "off", firm_state(),
			    i2c_pins_are_gpio() ? "gpio (function 0)" : "not gpio");
			goto out;
		}
		/*
		 * Steps 2-4 own the bus from here: the bridge's per-transaction lock waits until
		 * step 3's polling (and step 4 inside it) is over.
		 */
		nfc_bus_lock();
		bus_locked = nfc_lock_ready;
		if (step2() < 0) {
			goto out;
		}
		reached = 2;
	}

	if (nfc_level >= 3) {
		if (step3() < 0) {
			goto out;
		}
		reached = 3;
		if (nfc_level >= 4 && nfc_step4_read_ok) {
			reached = 4;    /* step3() performed the read inside the first Type 2 activation */
		} else if (nfc_level >= 4 && nfc_step4_failed) {
			say("4: the Type 2 read failed; stopping at step 3\n");
		}
	}

out:
	if (bus_locked) {
		nfc_bus_unlock();
	}
	say("done (reached step %u of %u)\n", reached, nfc_level_wanted);
	thread_terminate(current_thread());
}

void
vayu_nfc_init(void)
{
	thread_t thread;
	uint32_t value;

	/* The bridge may be asked for even when the probe is not running. */
	(void)nfc_lock_init();
	if (PE_parse_boot_argn("vayu_nfc_xnu_tlmm", &value, sizeof(value))) {
		nfc_xnu_tlmm = value;
	}
	{
		uint32_t f20 = 0;
		if (PE_parse_boot_argn("vayu_f20", &f20, sizeof(f20)) && f20 != 0) {
			nfc_frame_max = NFC_FRAME_MAX_NCI;
			nfc_fastirq = 1;
			nfc_nci_user = 1;
			nfc_tag_hce = TAG_HCE_CARD;
			nfc_hce_profile = HCE_CARD_NDEF | HCE_CARD_EMV;
			nfc_verbose = 0;
			nfc_fast_i2c = 1;
			nfc_owner_fix = 1;
		}
	}
	if (PE_parse_boot_argn("vayu_nfc_f15", &value, sizeof(value)) && value != 0) {
		nfc_frame_max = NFC_FRAME_MAX_NCI;
		nfc_fastirq = 1;
		nfc_nci_user = 1;
		nfc_tag_hce = TAG_HCE_CARD;
		nfc_hce_profile = HCE_CARD_NDEF | HCE_CARD_EMV;
	}
	if ((PE_parse_boot_argn("vayu_f38", &value, sizeof(value)) && value != 0) ||
	    (PE_parse_boot_argn("vayu_f39_hw", &value, sizeof(value)) && value != 0)) {
		nfc_frame_max = NFC_FRAME_MAX_NCI;
		nfc_tag_fix = 1;
		nfc_ndef = 1;
	}
	if (PE_parse_boot_argn("vayu_f38", &value, sizeof(value)) && value != 0) {
		nfc_frame_max = NFC_FRAME_MAX_NCI;
		nfc_tag_fix = 1;
		nfc_ndef = 1;
	}
	if (PE_parse_boot_argn("vayu_nfc_frame258", &value, sizeof(value))) {
		nfc_frame_max = value != 0 ? NFC_FRAME_MAX_NCI : NFC_FRAME_MAX_OLD;
	}
	if (PE_parse_boot_argn("vayu_nfc_tag_fix", &value, sizeof(value))) {
		nfc_tag_fix = value;
	}
	if (PE_parse_boot_argn("vayu_nfc_ndef", &value, sizeof(value))) {
		nfc_ndef = value != 0 ? 1 : 0;  /* the shared NCI/NDEF decoders: off unless asked for */
	}
	if (nfc_ndef != 0) {
		say("ndef: the decoders of sys/vayu_nfc_ndef.h are on (vayu_nfc_ndef=1): every 61 03/"
		    "61 05/61 06 and the CORE_RESET_NTF as one line each; nothing is written\n");
	}
	if (nfc_tag_fix != 0) {
		nfc_frame_max = NFC_FRAME_MAX_NCI;      /* 3 + 255, the same ceiling vayu_nfc_frame258 raises */
	}
	if (PE_parse_boot_argn("vayu_nfc_verbose", &value, sizeof(value))) {
		nfc_verbose = value;
	}
	if (PE_parse_boot_argn("vayu_nfc_fast_i2c", &value, sizeof(value))) {
		nfc_fast_i2c = value != 0 ? 1 : 0;
	}
	if (nfc_fast_i2c != 0) {
		say("i2c: Fast-Mode bit-bang on (vayu_nfc_fast_i2c=1, half-bit 2 us, clock-stretch kept)\n");
	}
	if (PE_parse_boot_argn("vayu_nfc_hce_fast", &value, sizeof(value)) && value != 0) {
		nfc_hce_fast = 1;
		say("hce: fast RF pacing on (vayu_nfc_hce_fast=1)\n");
	}
	if (PE_parse_boot_argn("vayu_nfc_owner_fix", &value, sizeof(value))) {
		nfc_owner_fix = value != 0 ? 1 : 0;
	}
	if (nfc_owner_fix != 0) {
		say("owner: deterministic bridge arbitration on (vayu_nfc_owner_fix=1)\n");
	}
	if (PE_parse_boot_argn("vayu_nfc_listen", &value, sizeof(value)) && value != 0) {
		nfc_listen = 1;         /* the bridge reads it too, so it is parsed even without vayu_nfc */
	}
	if (PE_parse_boot_argn("vayu_nfc_tag_hce", &value, sizeof(value))) {
		nfc_tag_hce = value & (TAG_HCE_READ | TAG_HCE_WRITE | TAG_HCE_CARD);
	}
	nfc_rw = (nfc_tag_hce & TAG_HCE_READ) != 0;
	nfc_ndef_write = (nfc_tag_hce & TAG_HCE_WRITE) != 0;
	nfc_hce = (nfc_tag_hce & TAG_HCE_CARD) != 0;
	if (nfc_ndef_write != 0) {
		nfc_rw = 1;             /* the write is the read session with a WRITE after the read */
	}
	if (PE_parse_boot_argn("vayu_nfc_nci_user", &value, sizeof(value))) {
		nfc_nci_user = value != 0 ? 1 : 0; /* the raw NCI channel: no other boot-arg is needed for it */
	}
	if (PE_parse_boot_argn("vayu_nfc_fastirq", &value, sizeof(value))) {
		nfc_fastirq = value != 0 ? 1 : 0;
	}
	if (PE_parse_boot_argn("vayu_nfc_hce_fwi", &value, sizeof(value)) && value <= 8) {
		nfc_hce_fwi = value;
	}
	if (PE_parse_boot_argn("vayu_nfc_hce_card", &value, sizeof(value))) {
		nfc_hce_profile = value & (HCE_CARD_NDEF | HCE_CARD_EMV | HCE_CARD_TRANSIT);
	}
	if (PE_parse_boot_argn("vayu_nfc_hce_transit", &value, sizeof(value)) && value != 0) {
		nfc_hce_profile |= HCE_CARD_TRANSIT;
	}
	{
		char hhex[2 * sizeof(nfc_hce_uid) + 1];
		if (PE_parse_boot_argn("vayu_nfc_hce_uid", hhex, sizeof(hhex))) {
			unsigned got = nfc_parse_hex(hhex, nfc_hce_uid, sizeof(nfc_hce_uid));
			if (got == 4 || got == 7 || got == 10) {
				nfc_hce_uid_length = got;
			} else {
				say("vayu_nfc_hce_uid: invalid len %u, ignored\n", got);
			}
		}
		if (PE_parse_boot_argn("vayu_nfc_hce_atqa", hhex, sizeof(hhex))) {
			unsigned got = nfc_parse_hex(hhex, nfc_hce_atqa, sizeof(nfc_hce_atqa));
			if (got == 2) nfc_hce_atqa_length = got;
		}
	}
	if ((nfc_hce_profile & HCE_CARD_EMV) != 0) {
		if (emv_build()) {
			say("hce: EMV demo card ready (profile=%#x, %u AIDs, PPSE %u B, rec %u B)\n",
			    nfc_hce_profile, EMV_AID_MAX, emv_ppse_length, emv_record_length);
		}
	}
	if (PE_parse_boot_argn("vayu_nfc_text", nfc_text, sizeof(nfc_text))) {
		nfc_text[sizeof(nfc_text) - 1] = 0;
	}
	{
		char hex[2 * sizeof(nfc_apdu) + 1];

		if (PE_parse_boot_argn("vayu_nfc_apdu", hex, sizeof(hex))) {
			nfc_apdu_length = nfc_parse_hex(hex, nfc_apdu, sizeof(nfc_apdu));
			if (nfc_apdu_length < 4) {
				say("vayu_nfc_apdu: %u byte(s) parsed, not a command APDU (four at least): "
				    "nothing will be sent\n", nfc_apdu_length);
				nfc_apdu_length = 0;
			} else if (nfc_rw == 0) {
				say("vayu_nfc_apdu without vayu_nfc_tag_hce=1: nothing will be sent\n");
				nfc_apdu_length = 0;
			}
		}
	}
	if (nfc_hce != 0 && nfc_listen == 0) {
		say("vayu_nfc_tag_hce bit 2: the card answers a terminal only with vayu_nfc_listen=1; "
		    "\"hce HEX\" on the event channel needs neither\n");
	}
	if (nfc_tag_hce != 0) {
		ndef_write_length = ndef_text_message(ndef_write_message, sizeof(ndef_write_message),
		    nfc_text);
		if (ndef_write_length == 0) {
			say("vayu_nfc_text is too long for one Text record: nothing will be written\n");
		}
		hce_set_text(nfc_text);
		(void)nfc_event_register();
		say("tag side: mask %u (read %u, write %u, card %u), %u-byte Text record, %u-byte APDU\n",
		    nfc_tag_hce, nfc_rw, nfc_ndef_write, nfc_hce, ndef_write_length, nfc_apdu_length);
	}
	/*
	 * The raw NCI channel exists with or without vayu_nfc: it is userland that drives the chip, and
	 * the transport starts when a client connects (the nfcd bridge's own, with this channel as its
	 * receiver). A kernel-side tag session would want the same chip, so it gives way here.
	 */
	if (nfc_nci_user != 0) {
		(void)nfc_nci_register();
		if (nfc_rw != 0 || nfc_apdu_length != 0) {
			say("vayu_nfc_nci_user=1 and vayu_nfc_tag_hce=%u both want the chip: the tag side's "
			    "radio sessions are off, userland has it (the card's table stays for \"hce HEX\")\n",
			    nfc_tag_hce);
			nfc_rw = 0;
			nfc_ndef_write = 0;
			nfc_apdu_length = 0;
		}
	}
	if (!PE_parse_boot_argn("vayu_nfc", &nfc_level_wanted, sizeof(nfc_level_wanted)) ||
	    nfc_level_wanted == 0) {
		if (nfc_rw == 0 && (nfc_hce == 0 || nfc_listen == 0)) {
			return;         /* the channels, when they were asked for, are registered already */
		}
		nfc_level_wanted = 3;   /* the tag side needs step 2's core and step 3's discovery */
		say("vayu_nfc_tag_hce without vayu_nfc: the probe runs steps 1..3 for it\n");
	}
	if (nfc_nci_user != 0 && nfc_level_wanted > 1) {
		say("vayu_nfc_nci_user=1: the probe reads the pins (step 1) only; steps 2..%u are "
		    "userland's\n", nfc_level_wanted);
		nfc_level_wanted = 1;
	}
	nfc_level = nfc_level_wanted;
	if (nfc_level > 4) {
		say("only steps 1-4 exist: %u steps asked, treating it as 4\n", nfc_level);
		nfc_level = 4;
		nfc_level_wanted = 4;
	}
	if (PE_parse_boot_argn("vayu_nfc_secs", &value, sizeof(value))) {
		nfc_secs = value > 3600 ? 3600 : value;
	}
	if (PE_parse_boot_argn("vayu_nfc_tech", &value, sizeof(value))) {
		nfc_tech = value & 0xf;
	}
	if (PE_parse_boot_argn("vayu_nfc_pause", &value, sizeof(value))) {
		nfc_pause = value > 60000 ? 60000 : value;
	}
	if (kernel_thread_start(nfc_thread, NULL, &thread) != KERN_SUCCESS) {
		say("the probe's thread cannot be started\n");
		return;
	}
	thread_deallocate(thread);
}

/* ---- the nfcd bridge (boot-arg vayu_nfc_ios >= 2) ---------------------------------------------- */

static vayu_nfc_rx_fn bridge_rx;
static volatile unsigned bridge_generation;      /* a stop makes every older thread exit */
static uint32_t bridge_packets_in, bridge_packets_out;
static uint32_t bridge_idle_ms;                  /* vayu_nfc_idle_ms (0: every 2 ms) */
static uint64_t bridge_idle_after_abs;           /* ... after vayu_nfc_idle_after_ms with no packet */
static volatile uint64_t bridge_last_abs;        /* the last packet either way */

/*
 * One packet at a time while the IRQ is high: the receive helper already returns at once when
 * the line is high, and the timeout of 0 never waits. The step thread's lock keeps steps 2-4
 * and these transactions apart.
 */
static void
bridge_thread(void *parameter, __unused wait_result_t result_thread)
{
	unsigned generation = (unsigned)(uintptr_t)parameter;
	uint8_t packet[NFC_BUF];
	unsigned failures = 0, backoff_ms = 10;
	uint64_t last_error = 0;
	bool error_logged = false;

	while (bridge_running && generation == bridge_generation) {
		if (irq_high()) {
			unsigned length = 0;
			bool dead;

			nfc_bus_lock();
			if (bridge_running && generation == bridge_generation) {
				i2c_quiet = true;
				length = nfc_recv(packet, sizeof(packet), 0);
			}
			dead = bus_dead;
			nfc_bus_unlock();
			if (!bridge_running || generation != bridge_generation) {
				break;
			}
			if (length == 0) {
				/*
				 * IRQ high and nothing read (no ACK, a header that is not NCI): it used to be read again at
				 * once, for ever, and over a dead bus that is a core spinning and a line per try (R2.6). Now
				 * 10, 20 .. 160 ms between tries, a line at most once a second, and over a dead bus (latched:
				 * nothing will be read again) the bridge stops; sends then return EIO.
				 */
				failures++;
				if (!error_logged || ms_since(last_error) >= 1000) {
					last_error = mach_absolute_time();
					error_logged = true;
					say("bridge: RX failed (%u in a row, bus dead %u): %s\n", failures, dead ? 1U : 0U,
					    dead ? "the bridge stops" : "backing off");
				}
				if (dead) {
					bridge_running = false;
					break;
				}
				delay_for_interval(backoff_ms, NSEC_PER_MSEC);
				if (backoff_ms < 160) {
					backoff_ms *= 2;
				}
				continue;
			}
			failures = 0;
			backoff_ms = 10;
			if (length != 0 && bridge_running && generation == bridge_generation) {
				vayu_nfc_rx_fn rx = bridge_rx;

				bridge_packets_in++;
				bridge_last_abs = mach_absolute_time();
				if (rx != NULL) {
					rx(packet, length);
				}
			}
		} else if (irq_is_fast() || bridge_rf_active) {
			failures = 0;
			backoff_ms = 10;
			delay_for_interval(IRQ_FAST_US, NSEC_PER_USEC);    /* Listen / active CoreNFC RF */
		} else if (bridge_idle_ms != 0 && mach_absolute_time() > bridge_last_abs + bridge_idle_after_abs) {
			delay_for_interval(bridge_idle_ms, NSEC_PER_MSEC);
		} else {
			failures = 0;
			backoff_ms = 10;
			delay_for_interval(2, NSEC_PER_MSEC);
		}
	}
	thread_terminate(current_thread());
}

int
vayu_nfc_bridge_start(vayu_nfc_rx_fn rx)
{
	thread_t thread;
	unsigned generation;
	bool dead;

	if (rx == NULL) {
		return EINVAL;
	}
	if (!nfc_lock_init()) {
		return ENODEV;
	}
	if (!nfc_xnu_tlmm) {
		say("bridge: refused: vayu_nfc_xnu_tlmm=1 is not given\n");
		return EPERM;
	}
	if (north_i2c == 0 || north_ven == 0 || east_nfc == 0) {
		if (!map_pins()) {
			say("bridge: refused: the pin windows are not mapped\n");
			return ENODEV;
		}
	}
	if (!ven_is_on() || !firm_is_low() || !i2c_pins_are_gpio()) {
		say("bridge: refused: ven %s, firm %s, i2c pins %s (need ven on, firm low and both I2C pins "
		    "function 0)\n", ven_is_on() ? "on" : "off", firm_state(),
		    i2c_pins_are_gpio() ? "gpio (function 0)" : "not gpio");
		return ENODEV;
	}
	if (bridge_running) {
		return EBUSY;
	}
	nfc_bus_lock();
	dead = bus_dead;
	nfc_bus_unlock();
	if (dead) {
		return EIO;
	}

	{
		uint32_t idle = 0, after = 1000, f37 = 0, f38 = 0, pwr = 0;
		if ((PE_parse_boot_argn("vayu_f37", &f37, sizeof(f37)) && f37 != 0) ||
		    (PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) ||
		    (PE_parse_boot_argn("vayu_i16_power_save", &pwr, sizeof(pwr)) && pwr != 0)) idle = 50;
		PE_parse_boot_argn("vayu_nfc_idle_ms", &idle, sizeof(idle));
		PE_parse_boot_argn("vayu_nfc_idle_after_ms", &after, sizeof(after));
		bridge_idle_ms = idle == 0 ? 0 : idle < 3 ? 3 : idle > 100 ? 100 : idle;
		nanoseconds_to_absolutetime((uint64_t)(after > 60000 ? 60000 : after) * NSEC_PER_MSEC, &bridge_idle_after_abs);
		bridge_last_abs = mach_absolute_time();
		if (bridge_idle_ms != 0) {
			say("bridge: the IRQ line every %u ms after %u ms with no packet (vayu_nfc_idle_ms), every 2 ms otherwise\n",
			    bridge_idle_ms, after);
		}
		if (nfc_frame_max != NFC_FRAME_MAX_OLD || nfc_verbose == 0) {
			say("bridge: frames up to %u bytes (vayu_nfc_frame258), packet lines %s (vayu_nfc_verbose)\n",
			    nfc_frame_max, nfc_verbose ? "on" : "off");
		}
		if (nfc_listen) {
			say("bridge: listen: the IRQ line every %u us between a Listen 61 05 and 61 06 "
			    "(watchdog %u ms), every 2 ms otherwise\n", IRQ_FAST_US, IRQ_FAST_WATCHDOG_MS);
		}
		if (nfc_tag_fix != 0) {
			say("bridge: tag read/write fixes on (vayu_nfc_tag_fix=1): data conn id from byte 0, "
			    "static RF (byte 0 & 0xef) == 0, frames up to %u bytes\n", nfc_frame_max);
		}
	}
	bridge_generation++;
	generation = bridge_generation;
	bridge_rx = rx;
	bridge_packets_in = 0;
	bridge_packets_out = 0;
	bridge_running = true;
	i2c_quiet = true;
	if (kernel_thread_start(bridge_thread, (void *)(uintptr_t)generation, &thread) != KERN_SUCCESS) {
		bridge_running = false;
		bridge_rx = NULL;
		i2c_quiet = false;
		say("bridge: the thread cannot be started\n");
		return EIO;
	}
	thread_deallocate(thread);
	say("bridge: started\n");
	return 0;
}

/*
 * One whole NCI frame: the header and exactly the payload its length byte announces, at most
 * nfc_frame_max bytes. Segments (PBF = 1) are frames of their own here; nfcd and the PN553 put
 * them together, the bridge never does.
 */
static bool
bridge_frame_ok(const uint8_t *packet, unsigned length)
{
	return packet != NULL && length >= 3 && length <= nfc_frame_max && length == 3 + (unsigned)packet[2];
}

int
vayu_nfc_bridge_send(const uint8_t *packet, unsigned length)
{
	bool sent;

	if (!bridge_running) {
		return EIO;
	}
	if (!bridge_frame_ok(packet, length)) {
		return EIO;
	}
	nfc_bus_lock();
	if (!bridge_running) {
		nfc_bus_unlock();
		return EIO;
	}
	i2c_quiet = true;
	sent = nfc_write(packet, length);
	if (sent) {
		bridge_packets_out++;
		bridge_last_abs = mach_absolute_time();
	}
	nfc_bus_unlock();
	return sent ? 0 : EIO;
}

void
vayu_nfc_bridge_stop(void)
{
	if (!bridge_running) {
		bridge_owner = VAYU_NFC_OWNER_NONE;
		return;
	}
	bridge_running = false;
	bridge_generation++;                    /* the running thread sees this and exits */
	bridge_rx = NULL;
	i2c_quiet = false;
	bridge_owner = VAYU_NFC_OWNER_NONE;
	say("bridge: stopped (%u packets in, %u out)\n", bridge_packets_in, bridge_packets_out);
}

int
vayu_nfc_bridge_open(unsigned owner, vayu_nfc_rx_fn rx)
{
	int error;

	if (owner == VAYU_NFC_OWNER_NONE) {
		return EINVAL;
	}
	if (bridge_running) {
		if (bridge_owner == owner) {
			return 0;
		}
		say("bridge: owner %u holds PN553; owner %u gets EBUSY\n", bridge_owner, owner);
		return EBUSY;
	}
	error = vayu_nfc_bridge_start(rx);
	if (error == 0) {
		bridge_owner = owner;
	}
	return error;
}

void
vayu_nfc_bridge_close(unsigned owner)
{
	if (!bridge_running || (bridge_owner != VAYU_NFC_OWNER_NONE && bridge_owner != owner)) {
		return;
	}
	vayu_nfc_bridge_stop();
}

/* ---- the raw NCI channel of userland (vayu_nfc_nci_user=1) -------------------------------------- */

/*
 * What the nfcd bridge does for iOS, this does for a test tool: one whole NCI frame each way. The
 * client writes a frame -- the header and exactly the payload its length byte announces, at most
 * nfc_frame_max -- and gets every frame the chip raised the IRQ for back as one read(). The bus, the
 * TLMM exception, the per-transaction lock and the Listen fast-poll of vayu_nfc_listen=1 are the
 * bridge's own (vayu_nfc_bridge_start/send above, the same functions nfcd's transport calls), so a
 * client and nfcd can never hold the chip at the same time: the second of them gets EBUSY.
 *
 * Nothing is decoded or answered on this path. CORE_RESET, CORE_INIT, RF_DISCOVER_MAP, RF_DISCOVER
 * and the APDUs are the client's own frames (src/vayu_nfc_ctl.c sends them): a 61 05 that comes back
 * here is the PN553's, not a stand-in's.
 */

#define NFC_NCI_CTL             "com.vayu.nfc.nci"

static LCK_GRP_DECLARE(nfc_nci_group, "vayu-nfc-nci");
static LCK_MTX_DECLARE(nfc_nci_lock, &nfc_nci_group);

static kern_ctl_ref nfc_nci_ctlref;
static bool nfc_nci_registered;
static bool nfc_nci_connected;
static kern_ctl_ref nfc_nci_client;
static uint32_t nfc_nci_unit;
static uint32_t nfc_nci_frames_in;
static uint32_t nfc_nci_frames_out;
static uint32_t nfc_nci_refused;

/* The bridge's receiver: one frame the chip raised the IRQ for, to the client as it came. */
static void
nfc_nci_rx(const uint8_t *packet, unsigned length)
{
	errno_t error;
	uint32_t refused = 0, received = 0;

	if (packet == NULL || length == 0) {
		return;
	}
	lck_mtx_lock(&nfc_nci_lock);
	if (!nfc_nci_connected) {
		lck_mtx_unlock(&nfc_nci_lock);
		return;
	}
	error = ctl_enqueuedata(nfc_nci_client, nfc_nci_unit, packet, (size_t)length, 0);
	received = ++nfc_nci_frames_in;
	if (error != 0) {
		refused = ++nfc_nci_refused;
	}
	lck_mtx_unlock(&nfc_nci_lock);

	if (error != 0 && (refused == 1 || refused % NFC_EVENT_LOG_EVERY == 0)) {
		say("nci: %u frames were refused by the client (%d) of %u read\n", refused, error,
		    received);
	}
}

/*
 * The client's connect is what puts the chip in userland's hands: the transport is the nfcd
 * bridge's, so the pin exception, the chip's verdict (ven on, firm low, both I2C pins function 0)
 * and a dead bus are all checked where they are checked for nfcd.
 */
static errno_t
nfc_nci_connect(kern_ctl_ref ref, struct sockaddr_ctl *sac, void **unitinfo)
{
	char name[64];
	uint32_t busy;
	int error;

	*unitinfo = NULL;
	lck_mtx_lock(&nfc_nci_lock);
	if (nfc_nci_connected) {
		if (nfc_nci_client == ref && nfc_nci_unit == sac->sc_unit) {
			lck_mtx_unlock(&nfc_nci_lock);
			return 0;                       /* the same socket, not a second client */
		}
		busy = nfc_nci_unit;
		lck_mtx_unlock(&nfc_nci_lock);
		say("nci: a second client (unit %u) is refused: unit %u has the channel\n",
		    (unsigned)sac->sc_unit, (unsigned)busy);
		return EBUSY;
	}
	nfc_nci_client = ref;
	nfc_nci_unit = sac->sc_unit;
	nfc_nci_connected = true;
	lck_mtx_unlock(&nfc_nci_lock);

	error = nfc_owner_fix != 0 ? vayu_nfc_bridge_open(VAYU_NFC_OWNER_USER, nfc_nci_rx) :
	    vayu_nfc_bridge_start(nfc_nci_rx);
	if (error != 0) {
		lck_mtx_lock(&nfc_nci_lock);
		nfc_nci_client = NULL;
		nfc_nci_unit = 0;
		nfc_nci_connected = false;
		lck_mtx_unlock(&nfc_nci_lock);
		say("nci: unit %u: the transport is not started (%d): ven, firm, the pins, the bus or "
		    "vayu_nfc_xnu_tlmm=1 (nfcd may hold the chip)\n", (unsigned)sac->sc_unit, error);
		return error;
	}
	name[0] = 0;
	proc_selfname(name, sizeof(name));
	say("nci: client unit %u, pid %d (%s): the chip is userland's\n", (unsigned)sac->sc_unit,
	    proc_selfpid(), name);
	return 0;
}

static errno_t
nfc_nci_disconnect(kern_ctl_ref ref, u_int32_t unit, __unused void *unitinfo)
{
	bool ours = false;

	lck_mtx_lock(&nfc_nci_lock);
	if (nfc_nci_connected && nfc_nci_client == ref && nfc_nci_unit == unit) {
		nfc_nci_client = NULL;
		nfc_nci_unit = 0;
		nfc_nci_connected = false;
		ours = true;
	}
	lck_mtx_unlock(&nfc_nci_lock);
	if (ours) {
		if (nfc_owner_fix != 0) {
			vayu_nfc_bridge_close(VAYU_NFC_OWNER_USER);
		} else {
			vayu_nfc_bridge_stop();         /* the chip is nobody's until the next client */
		}
		say("nci: unit %u is gone, %u frames in, %u out\n", (unsigned)unit, nfc_nci_frames_in,
		    nfc_nci_frames_out);
	}
	return 0;
}

/* The client's write: one whole NCI frame to the chip, as the nfcd bridge would send it. */
static errno_t
nfc_nci_send(__unused kern_ctl_ref ref, __unused u_int32_t unit, __unused void *unitinfo, mbuf_t m,
    __unused int flags)
{
	uint8_t frame[NFC_BUF];
	unsigned count = 0;
	int error;

	if (m == NULL) {
		return 0;
	}
	for (mbuf_t n = m; n != NULL; n = mbuf_next(n)) {
		const uint8_t *bytes = (const uint8_t *)mbuf_data(n);
		size_t length = mbuf_len(n);

		for (size_t i = 0; bytes != NULL && i < length; i++) {
			if (count == sizeof(frame)) {
				mbuf_freem(m);
				say("nci: a write of more than %u bytes is not one frame\n",
				    (unsigned)sizeof(frame));
				return EINVAL;
			}
			frame[count++] = bytes[i];
		}
	}
	mbuf_freem(m);

	if (!bridge_frame_ok(frame, count)) {
		say("nci: a %u-byte write is not one frame (3 + the length byte, at most %u)\n", count,
		    nfc_frame_max);
		return EINVAL;
	}
	error = vayu_nfc_bridge_send(frame, count);
	if (error == 0) {
		nfc_nci_frames_out++;
	}
	return error;
}

static bool
nfc_nci_register(void)
{
	struct kern_ctl_reg reg;
	errno_t error;

	if (nfc_nci_registered) {
		return true;
	}
	bzero(&reg, sizeof(reg));
	strlcpy(reg.ctl_name, NFC_NCI_CTL, sizeof(reg.ctl_name));
	reg.ctl_name[sizeof(reg.ctl_name) - 1] = 0;
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
	reg.ctl_sendsize = NFC_BUF;
	reg.ctl_recvsize = NFC_BUF;
	reg.ctl_connect = nfc_nci_connect;
	reg.ctl_disconnect = nfc_nci_disconnect;
	reg.ctl_send = nfc_nci_send;
	error = ctl_register(&reg, &nfc_nci_ctlref);
	if (error != 0) {
		say("nci: ctl_register(\"%s\") failed: %d\n", NFC_NCI_CTL, error);
		nfc_nci_ctlref = NULL;
		return false;
	}
	nfc_nci_registered = true;
	say("nci: \"%s\" registered (SOCK_STREAM: whole NCI frames each way)\n", NFC_NCI_CTL);
	return true;
}
