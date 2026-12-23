/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * The side fingerprint scanner of the POCO X3 Pro (vayu, SM8150-AC): a Goodix in the power button, on its own GENI
 * SPI SE, behind Qualcomm's secure world. This file is the kernel's end of it -- /dev/vayu-fp, a read-only probe, a
 * polled full-duplex transfer, the qseecom image and the SCM calls, and the event stream a daemon polls.
 *
 * What the phone's device trees say (both were parsed read-only for this file):
 *
 *   ADT/FDT   /soc/fingerprint_goodix, compatible "goodix,fingerprint",
 *                 goodix,gpio-reset = <&tlmm 37 0>, goodix,gpio-irq = <&tlmm 120 0>, status "ok";
 *             /soc/fingerprint_fpc, compatible "fpc,fpc1020", the same two pins (Xiaomi's vayu-sm8150.dtsi:449-455
 *             enables both). The two control pins are GPIO 37 (FP_RESET_N) and GPIO 120 (FP_INT_N); which TLMM tile
 *             each lives in is stated by no source this tree holds -- neither the pins nor their neighbours 35-38 and
 *             119-121 are in a driver's table -- so a tile base is given (vayu_fp_rst_tile / vayu_fp_irq_tile) or, with
 *             vayu_fp_tile_scan=1, read out of the pin itself (fp_pin_tile_scan), and never guessed. The tiles
 *             themselves are the four of pinctrl-sm8150.c:28-31 (WEST 0x03100000, EAST 0x03500000,
 *             NORTH 0x03900000, SOUTH 0x03d00000; bsd/sys/vayu_camera.h:152, bsd/dev/vayu_nfc.c:135-137).
 *   the bus   alias spi0 = /soc/spi@88c000 = qupv3_se3_spi (QUP wrapper 0): SE registers at 0x88c000, 0x4000 bytes;
 *             GIC SPI 0x25c; spi-max-frequency 50 MHz; no child node -- the only enabled SPI bus of this phone with
 *             no REE device on it (spi@884000 is the IR blaster, spi@c80000 the touch panel).
 *   secure    /soc/qseecom@87900000 (reg 0x87900000 0x3e00000, memory-region qseecom_region@0x9e400000 0x1400000)
 *             and /soc/smcinvoke@87900000 (ds_sm8150.dtsi:681, :3021). The vendor's TrustZone app for this sensor is
 *             "gfvayu" (gfvayu.mdt + gfvayu.b00-.b07 in the phone's firmware image, named by libgf_ca.so).
 *   power     the vendor driver votes pm8150_l17 at 3.0 V when it opens the sensor. This file never writes the PMIC;
 *             the LDO is the loader's or Android's business and here it is only reported.
 *
 * Boot-args (every one is off, or the device tree's value, by default; nothing is invented):
 *   vayu_fp_real=N        0 or absent: nothing at all. 1: the read-only probe and /dev/vayu-fp. 2: also
 *                         VAYU_FP_IOC_XFER and VAYU_FP_IOC_CAPTURE, full-duplex SPI through the SE (writes the SE's
 *                         own registers only). 3: also VAYU_FP_IOC_TA and VAYU_FP_IOC_SCM, the secure world's half,
 *                         and with vayu_fp_qsee=1 VAYU_FP_IOC_QSEE, the trusted app's channel.
 *   vayu_fp_se_phys=A     the SE's register base (default 0x88c000, the device tree's spi@88c000).
 *   vayu_fp_se_size=S     its reg size (default 0x4000).
 *   vayu_fp_spi_hz=HZ     0 (default): leave the SE's clock divider as the loader left it and only report it.
 *                         HZ > 0: write M_CLK_CFG = 19.2 MHz / HZ (the loader's TCXO; the device tree caps 50 MHz).
 *   vayu_fp_gpio_reset=G  the reset pin (default 37, goodix,gpio-reset).
 *   vayu_fp_gpio_irq=G    the interrupt pin (default 120, goodix,gpio-irq). Never written, only read.
 *   vayu_fp_rst_tile=T    TLMM tile of the reset pin (default 0: unknown, the pin is not mapped). A base, or one of
 *                         the device tree's names: west, east, north, south (ml-sm8150.dtsi:2381-2385).
 *   vayu_fp_irq_tile=T    TLMM tile of the interrupt pin, the same values (default 0: unknown, not mapped).
 *   vayu_fp_tile_scan=1   find a pin's tile when neither one is given: read its cfg and io out of the four windows the
 *                         device tree gives pinctrl@3100000 and take the one that answers, the same read the self-test
 *                         makes (fp_pin_tile_read). Reads only -- the only pin write in this file stays the reset pulse
 *                         below -- and a pin that no window answers for, or two, is left alone. Default 0: a pin whose
 *                         tile is not given stays unmapped, as before.
 *   vayu_fp_rst=1         at level >= 2: pulse the reset pin before a transfer (low 3 ms, high, 10 ms -- the vendor's
 *                         sequence), writing only that pin's cfg output-enable bit and io output bit, both given back
 *                         as found right after. Default 0: no GPIO write at all, at any level.
 *   vayu_fp_irq_poll=MS   watch the interrupt pin every MS (0, the default: not watched). Needs the pin's tile
 *                         (vayu_fp_irq_tile=, or vayu_fp_tile_scan=1 to find it);
 *                         each change of the line becomes an event, which is how a daemon learns of a touch.
 *   vayu_fp_wait=MS       how long read() waits for an event (0, the default: until one arrives or a signal comes).
 *   vayu_fp_pause=MS      sleep before the probe, for the loader's log (default 2000).
 *   vayu_fp_ta_name=S     the TrustZone app's image in /fw (default "gfvayu").
 *   vayu_fp_ta_base=A     where to place its ELF image in the qseecom region. Default 0: nothing is placed and
 *                         VAYU_FP_TA_LOAD answers ENXIO -- this region belongs to the secure world, so writing it is
 *                         the operator's decision (the device tree's qseecom_region is 0x9e400000, 0x1400000).
 *   vayu_fp_ta_vmid=V     with the image placed: give its pages to that VMID as well, read/write, besides HLOS (3),
 *                         through TrustZone's MEM_PROT_ASSIGN (vayu_scm_assign_shared(), sys/vayu_pas.h).
 *                         Default 0: the assignment is not made.
 *   vayu_fp_ta_args=W     the x1 argument-type word for the image's own call (default 0: the caller's).
 *   vayu_fp_scm_fn=0x..   the whole SMC function word (convention bits included) of the sensor's app-start /
 *                         command call. Default 0: only the generic IS_CALL_AVAILABLE question is asked.
 *   vayu_fp_scm_arg0..3=A x2..x5 of that call (default 0).
 *   vayu_fp_scm_send=1    send that call, not only ask whether it is available (default 0).
 *   vayu_fp_selftest=1    after the probe: the read-only self-test -- the SE3's identity registers, its wrapper's
 *                         QUPV3_HW_VER, the two device-tree pins and TrustZone's IS_CALL_AVAILABLE -- one verdict line
 *                         and the record VAYU_FP_IOC_SELFTEST answers with. Default 0: no read beyond the probe's own.
 *   vayu_fp_qup_phys=A    the wrapper that owns the SE (default 0x8c0000, the device tree's geniqup@8c0000, as long as
 *                         the SE is the device tree's spi@88c000); 0 with a moved SE: the wrapper is not read.
 *   vayu_fp_qsee=1        at level 3: open the trusted app's channel (bsd/dev/vayu_fp_ta.c) -- one page given to the
 *                         secure world with MEM_PROT_ASSIGN, "gfvayu" looked up in QSEEOS, QSEECOM's version asked,
 *                         then VAYU_FP_IOC_QSEE. Default 0: no page and no call.
 *   vayu_fp_qsee_app=ID   the app's id, when it is already known (default 0: looked up by name).
 *   vayu_fp_qsee_code=C   the dispatch code VAYU_FP_IOC_QSEE sends when the caller gives none (default 0: refused).
 *   vayu_fp_qsee_cap=C    the dispatch code the IOKit service's StartCapture hands to the app (default 0: refused).
 *   vayu_fp_dummy=N       clocks between the read frame's address and its data, 0..3 (default 0).
 *
 * What is real here and what is not: the probe, the transfer, the ELF/MDT handling and every SCM call are the phone's
 * hardware and TrustZone answering. The one thing this tree does not know is the secure app's own command numbers
 * (the "gfvayu" TA's table and the QSEEOS app-start word: reports/P/BIO-FINGERPRINT-STUDY.md records them as
 * unknown), so those come from the boot-args above as a whole function word and are never invented here.
 *
 * The SE's register offsets and the polled flow are bsd/dev/vayu_qup_spi.c's (its packing at :2317-2350, its
 * configure at :2481-2597, its transfer at :2625-2760) and the cancel-then-abort is bsd/dev/vayu_ir.c's (:318-360);
 * the QUP here is wrapper 0 SE3, not wrapper 2 SE17 or SE1, so this file keeps its own SE base. Clocks and pins
 * outside the SE are the loader's: XNU writes no TLMM here (except the one reset pulse above) and no GCC. Every wait
 * is bounded and a timeout runs the cancel-then-abort sequence. All output is prefixed "vayu-fp: " and copied to the
 * loader's log as bsd/dev/vayu_nfc.c does, so the last line of a dead kernel says where it stopped.
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/hakios.xnu.h>            /* FlushPoC_DcacheRegion() */
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_dma_compat.h>        /* ml_io_map(), kvtophys() */
#include <sys/vayu_fp.h>
#include <sys/vayu_fp_ta.h>             /* the trusted app's channel, bsd/dev/vayu_fp_ta.c */
#include <sys/vayu_fp_f46_logic.h>      /* F46-03: 'P'-group 120B ABI + F45-01 safety logic */
#include <sys/vayu_loader.h>
#include <sys/vayu_pas.h>               /* vayu_scm_assign_shared() */
#include <sys/vayu_scm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>

#ifndef IO_NDELAY
#define IO_NDELAY               0x0010
#endif

/* The records of sys/vayu_fp.h are the ABI between this file, userland and the IOKit service: their sizes hold. */
_Static_assert(sizeof(struct vayu_fp_status) == 136, "the record of the probe");
_Static_assert(sizeof(struct vayu_fp_event) == 80, "one event as read() returns it");
_Static_assert(sizeof(struct vayu_fp_xfer) == 24, "VAYU_FP_IOC_XFER's argument");
_Static_assert(sizeof(struct vayu_fp_ta) == 88, "VAYU_FP_IOC_TA's argument");
_Static_assert(sizeof(struct vayu_fp_scm) == 64, "VAYU_FP_IOC_SCM's argument");
_Static_assert(sizeof(struct vayu_fp_report) == 16, "VAYU_FP_IOC_REPORT's argument");
_Static_assert(sizeof(struct vayu_fp_selftest) == 120, "VAYU_FP_IOC_SELFTEST's argument and record");
_Static_assert(sizeof(struct vayu_fp_capture) == 40, "VAYU_FP_IOC_CAPTURE's argument");
_Static_assert(sizeof(struct vayu_fp_qsee) == 48, "VAYU_FP_IOC_QSEE's argument");

/* ---- the SE's register block (offsets inside spi@88c000, bsd/dev/vayu_qup_spi.c:131-188) ---------------- */

#define GENI_FORCE_DEFAULT_REG  0x020
#define GENI_OUTPUT_CTRL        0x024
#define GENI_CGC_CTRL           0x028
#define SE_GENI_STATUS          0x040
#define GENI_SER_M_CLK_CFG      0x048
#define GENI_IF_FIFO_DISABLE_RO 0x064
#define GENI_FW_REVISION_RO     0x068
#define SE_GENI_CLK_SEL         0x07c
#define SE_SPI_CPHA             0x224
#define SE_SPI_LOOPBACK         0x22c
#define SE_SPI_CPOL             0x230
#define SE_SPI_DEMUX_OUTPUT_INV 0x24c
#define SE_SPI_DEMUX_SEL        0x250
#define SE_GENI_BYTE_GRAN       0x254
#define SE_GENI_DMA_MODE_EN     0x258
#define SE_SPI_TRANS_CFG        0x25c
#define SE_GENI_TX_PACKING_CFG0 0x260
#define SE_GENI_TX_PACKING_CFG1 0x264
#define SE_SPI_WORD_LEN         0x268
#define SE_SPI_TX_TRANS_LEN     0x26c
#define SE_SPI_RX_TRANS_LEN     0x270
#define SE_SPI_PRE_POST_CMD_DLY 0x274
#define SE_SPI_DELAY_COUNTERS   0x278
#define SE_GENI_RX_PACKING_CFG0 0x284
#define SE_GENI_RX_PACKING_CFG1 0x288
#define SE_GENI_M_CMD0          0x600
#define SE_GENI_M_CMD_CTRL_REG  0x604
#define SE_GENI_M_IRQ_STATUS    0x610
#define SE_GENI_M_IRQ_EN        0x614
#define SE_GENI_M_IRQ_CLEAR     0x618
#define SE_GENI_S_IRQ_CLEAR     0x648
#define SE_GENI_TX_FIFOn        0x700
#define SE_GENI_RX_FIFOn        0x780
#define SE_GENI_TX_FIFO_STATUS  0x800
#define SE_GENI_RX_FIFO_STATUS  0x804
#define SE_GENI_TX_WATERMARK_REG 0x80c
#define SE_GENI_RX_WATERMARK    0x810
#define SE_GENI_RX_RFR_WATERMARK 0x814
#define SE_GSI_EVENT_EN         0xe18
#define SE_IRQ_EN               0xe1c
#define SE_HW_PARAM_0           0xe24
#define SE_HW_PARAM_1           0xe28
#define SE_DMA_GENERAL_CFG      0xe30

#define FW_REV_PROTOCOL_MSK     (0xffu << 8)
#define FW_REV_PROTOCOL_SHFT    8
#define FW_REV_VERSION_MSK      0xffu
#define SE_PROTO_SPI            1

#define SPI_CPHA_BIT            (1u << 0)
#define SPI_CPOL_BIT            (1u << 2)
#define SPI_LOOPBACK_MSK        0x3u
#define SPI_CS_TOGGLE           (1u << 0)
#define SPI_WORD_LEN_MSK        0x3ffu
#define SPI_MIN_WORD_LEN        4
#define SPI_TRANS_LEN_MSK       0xffffffu

#define SPI_TX_ONLY             1
#define SPI_RX_ONLY             2
#define SPI_FULL_DUPLEX         3
#define M_OPCODE_SHFT           27
#define M_CMD_CANCEL            (1u << 2)
#define M_CMD_ABORT             (1u << 1)

#define M_CMD_DONE              (1u << 0)
#define M_CMD_OVERRUN           (1u << 1)
#define M_ILLEGAL_CMD           (1u << 2)
#define M_CMD_FAILURE           (1u << 3)
#define M_IRQ_CMD_CANCEL        (1u << 4)
#define M_IRQ_CMD_ABORT         (1u << 5)
#define M_RX_FIFO_RD_ERR        (1u << 24)
#define M_RX_FIFO_WR_ERR        (1u << 25)
#define M_RX_FIFO_WATERMARK     (1u << 26)
#define M_RX_FIFO_LAST          (1u << 27)
#define M_TX_FIFO_RD_ERR        (1u << 28)
#define M_TX_FIFO_WR_ERR        (1u << 29)
#define M_TX_FIFO_WATERMARK     (1u << 30)
#define M_ERRORS                (M_CMD_OVERRUN | M_ILLEGAL_CMD | M_CMD_FAILURE | \
                                 M_RX_FIFO_RD_ERR | M_RX_FIFO_WR_ERR | \
                                 M_TX_FIFO_RD_ERR | M_TX_FIFO_WR_ERR)
#define M_IRQ_EN_BITS           (M_CMD_DONE | M_TX_FIFO_WATERMARK | M_RX_FIFO_WATERMARK | \
                                 M_RX_FIFO_LAST | M_ERRORS)

#define GENI_CGC_DEFAULT        0x7fu
#define DMA_CGC_DEFAULT         0xfu
#define GENI_OUTPUT_DEFAULT     0x7fu
#define FORCE_DEFAULT           1u
#define SE_IRQ_BITS             ((1u << 2) | (1u << 3))
#define DMA_MODE_EN             (1u << 0)
#define M_ACTIVE                (1u << 0)

#define TX_FIFO_WIDTH_MSK       (0x3fu << 24)
#define TX_FIFO_WIDTH_SHFT      24
#define TX_FIFO_DEPTH_MSK       (0x3fu << 16)
#define TX_FIFO_DEPTH_SHFT      16
#define RX_FIFO_DEPTH_MSK       (0x3fu << 16)
#define RX_FIFO_DEPTH_SHFT      16
#define TX_FIFO_WC_MSK          0x0fffffffu
#define RX_FIFO_WC_MSK          0x01ffffffu

#define SER_CLK_EN              (1u << 0)
#define SER_CLK_DIV_SHFT        4
#define FP_XO_HZ                19200000u       /* the loader's TCXO */
#define FP_STOP_TIMEOUT_US      20000u

/* ---- the TLMM (bsd/dev/vayu_nfc.c:135-153) ---------------------------------------------------------------- */

#define TLMM_PIN_STRIDE         0x1000UL
#define TLMM_CFG_OFF            0x0
#define TLMM_IO_OFF             0x4
#define TLMM_CFG_PULL_MASK      0x3u
#define TLMM_CFG_FUNC_SHIFT     2
#define TLMM_CFG_FUNC_MASK      0xfu
#define TLMM_CFG_DRIVE_SHIFT    6
#define TLMM_CFG_DRIVE_MASK     0x7u
#define TLMM_CFG_OE             (1u << 9)
#define TLMM_IO_IN              0x1u
#define TLMM_IO_OUT             0x2u

/* ---- the secure world's words (bsd/dev/vayu_pas.c:1657-1669) ----------------------------------------------- */

#define FP_SCM_64               (1ull << 30)
#define FP_SCM_SIP              (2ull << 24)
#define FP_SCM_ONE_VALUE        1ull
#define FP_SCM_CALL(service, command) ((uint64_t)(service) << 8 | (command))
#define FP_SCM_IS_CALL_AVAILABLE FP_SCM_CALL(6, 1)

/* ---- the sensor's own read frame (bsd/dev/hakios.goodix.c:608-631, the vendor's gf_spi_read) ---------------- */

#define FP_READ_CMD             0xf1            /* the command byte a Goodix block is read with */
#define FP_READ_ADDR_BYTES      2               /* the register's address is 16 bits, high byte first */

/* ---- the qseecom image (bsd/dev/vayu_pas.c:1957-2055 has the same rules for a remote processor) ------------ */

#define FP_MDT_MAX              PAGE_SIZE       /* the .mdt header is one page */
#define FP_SEGMENT_MAX          48
#define FP_IMAGE_MAX            (4u << 20)      /* the whole gfvayu set is under 1 MiB */

struct fp_segment {
	uint32_t offset;                /* p_offset: where the bytes sit in the image */
	uint32_t file_size;
	uint32_t memory_size;
	const uint8_t *file;            /* .bNN read whole into memory of ours */
	uint64_t alloc;
};

struct fp_image {
	const uint8_t *header;          /* the .mdt, read whole */
	uint64_t header_size;
	uint64_t header_alloc;
	struct fp_segment segment[FP_SEGMENT_MAX];
	unsigned segments;
	uint32_t length;                /* bytes of the reconstructed image */
	uint32_t lowest;
	bool relocatable;
};

/* ---- the configuration, all from boot-args ---------------------------------------------------------------- */

static uint32_t fp_level;                       /* vayu_fp_real */
static uint64_t fp_se_phys = 0x88c000;          /* the device tree's spi@88c000 */
static uint64_t fp_se_size = 0x4000;
static uint32_t fp_spi_hz;                      /* 0: leave the divider as found */
static uint32_t fp_gpio_reset = 37;             /* goodix,gpio-reset */
static uint32_t fp_gpio_irq = 120;              /* goodix,gpio-irq */
static uint64_t fp_rst_tile;                    /* 0: tile unknown, the pin is not mapped */
static uint64_t fp_irq_tile;
static uint32_t fp_tile_scan;                   /* vayu_fp_tile_scan=1: find the two pins' tiles by reading them */
static uint32_t fp_rst;                         /* vayu_fp_rst=1: pulse the reset pin; 2: and keep it released */
static uint32_t fp_pwr;                         /* vayu_fp_pwr=1: vote pm8150_l17 (ldoa17) at 3.0 V through RPMh */
static uint32_t fp_irq_poll;                    /* vayu_fp_irq_poll=MS: watch the interrupt line */
static uint32_t fp_wait_ms;                     /* vayu_fp_wait=MS: read()'s own timeout */
static uint32_t fp_pause = 2000;                /* before the probe */
static char fp_ta_name[32] = "gfvayu";
static uint64_t fp_ta_base;                     /* vayu_fp_ta_base=: 0, nothing is placed */
static uint32_t fp_ta_vmid;                     /* vayu_fp_ta_vmid=: 0, no MEM_PROT_ASSIGN */
static uint32_t fp_ta_args;
static uint64_t fp_scm_fn;
static uint64_t fp_scm_arg[4];
static uint32_t fp_scm_send_arg;
static uint32_t fp_qsee;                        /* vayu_fp_qsee=1: the trusted app's channel is opened */
static uint32_t fp_dummy;                       /* vayu_fp_dummy=: clocks inside the capture's read frame */
/* F46-03: 'P'-group biometric TA + F45-01 safety state */
static struct vayu_fp_f46_cfg       fp_f46_cfg;
static struct vayu_fp_f46_fdt_guard fp_f46_fdt;
static bool fp_f46_fdt_inited;
static bool fp_bio_ta_tried;
static uint32_t fp_bio_enrolled;
static uint64_t fp_bio_faults;
static int fp_bio_owner;
static int fp_auth_owner;
static volatile int fp_gf_cancel_req;
static uint32_t fp_gf_enroll_fid;
static uint32_t fp_gf_enroll_done;
static uint64_t fp_gf_op_id;

/* ---- state ------------------------------------------------------------------------------------------------ */

static vm_offset_t fp_se;
static vm_offset_t fp_rst_pin, fp_irq_pin;
static uint32_t fp_tx_depth, fp_tx_width, fp_rx_depth, fp_pack_words = 1;
static uint32_t fp_se_protocol, fp_se_version, fp_se_fw;
static bool fp_se_ready, fp_configured;
static uint32_t fp_xfers, fp_scm_calls;
static uint32_t fp_rst_cfg, fp_rst_io, fp_irq_cfg, fp_irq_io;
static bool fp_irq_level;
static LCK_GRP_DECLARE(fp_lock_group, "vayu-fp");
static LCK_MTX_DECLARE(fp_lock_storage, &fp_lock_group);
static lck_mtx_t *const fp_lock = &fp_lock_storage;
static LCK_MTX_DECLARE(fp_watch_lock_storage, &fp_lock_group);
static lck_mtx_t *const fp_watch_lock = &fp_watch_lock_storage;
static volatile bool fp_xfer_active;
static volatile bool fp_rst_busy;               /* the reset line is being pulsed right now */
static volatile uint32_t fp_xfer_bytes;
static volatile bool fp_irq_stop;
static uint64_t fp_scm_convention = FP_SCM_64;  /* SMC64, as Linux finds first (bsd/dev/vayu_pas.c:1843-1852) */

static uint64_t fp_event_seq;
static struct vayu_fp_event fp_event[64];
static uint32_t fp_event_head, fp_event_count;
static uint64_t fp_events_posted;
static struct selinfo fp_sel;
static struct {
	vayu_fp_watch_fn fn;
	void *context;
	bool used;
	bool stopping;                  /* an unwatch is waiting for the callback in flight */
	unsigned running;               /* one of this driver's threads is inside fn right now */
} fp_watcher[VAYU_FP_WATCHERS];

static struct fp_image fp_ta_image;
static uint32_t fp_ta_state = VAYU_FP_TA_ST_NONE;
static int32_t fp_ta_result;
static uint64_t fp_ta_answer;
static uint64_t fp_ta_placed;

static char fp_report[4096];
static size_t fp_report_len;

static LCK_MTX_DECLARE(fp_report_lock_storage, &fp_lock_group);
static lck_mtx_t *const fp_report_lock = &fp_report_lock_storage;
static LCK_MTX_DECLARE(fp_rst_lock_storage, &fp_lock_group);
static lck_mtx_t *const fp_rst_lock = &fp_rst_lock_storage;
static LCK_MTX_DECLARE(fp_bio_cmd_lock_storage, &fp_lock_group);
static lck_mtx_t *const fp_bio_cmd_lock = &fp_bio_cmd_lock_storage;

/* ---- output: the kernel's log, the loader's log and the report -------------------------------------------- */

static int note(const char *format, ...) __printflike(1, 2);

static int
note(const char *format, ...)
{
	char text[300], line[320];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(text, sizeof(text), format, list);
	va_end(list);
	snprintf(line, sizeof(line), "vayu-fp: %s", text);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {      /* (not on the way out: quiesce runs with interrupts off) */
		printf("%s", line);
	}
	lck_mtx_lock(fp_report_lock);
	if (fp_report_len + sizeof(line) < sizeof(fp_report)) {
		memcpy(fp_report + fp_report_len, line, strlen(line));
		fp_report_len += strlen(line);
	}
	lck_mtx_unlock(fp_report_lock);
	return length;
}

/* ---- small helpers --------------------------------------------------------------------------------------- */

static inline uint32_t
se_rd(uint32_t offset)
{
	return *(volatile uint32_t *)(fp_se + offset);
}

static inline void
se_wr(uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(fp_se + offset) = value;
}

static uint64_t
fp_now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/* Twice the transfer's duration at the clock in play, plus 50 ms; the timeout is a budget, not a measurement. */
static uint64_t
fp_timeout_us(uint32_t bytes)
{
	uint32_t hz = fp_spi_hz != 0 ? fp_spi_hz : 1000000u;
	uint64_t duration = (uint64_t)bytes * 8u * 1000000u / hz;

	return duration * 2u + 50000u;
}

/* ---- the event stream ------------------------------------------------------------------------------------ */

/*
 * One event to the ring, to the readers waiting on it and to the watchers (the IOKit service of the same boot-arg).
 * A watcher is called without the watch lock, on the thread that made the event: it may read the record, but not take
 * a watch of its own (vayu_fp_unwatch() would wait for the watcher it is running in).
 */
static void
fp_event_post(uint32_t kind, uint32_t flags, const void *data, uint32_t length)
{
	struct vayu_fp_event event;

	if (length > VAYU_FP_EVENT_DATA) {
		length = VAYU_FP_EVENT_DATA;
	}
	memset(&event, 0, sizeof(event));
	event.uptime_us = fp_now_us();
	event.magic = VAYU_FP_EVENT_MAGIC;
	event.kind = kind;
	event.flags = flags;
	event.length = data != NULL ? length : 0;
	if (data != NULL && length != 0) {
		memcpy(event.data, data, length);
	}

	lck_mtx_lock(fp_lock);
	event.seq = ++fp_event_seq;
	if (fp_event_count == (uint32_t)(sizeof(fp_event) / sizeof(fp_event[0]))) {
		fp_event_head = (fp_event_head + 1) % (uint32_t)(sizeof(fp_event) / sizeof(fp_event[0]));
		fp_event_count--;
	}
	fp_event[(fp_event_head + fp_event_count) % (uint32_t)(sizeof(fp_event) / sizeof(fp_event[0]))] = event;
	fp_event_count++;
	fp_events_posted++;
	lck_mtx_unlock(fp_lock);

	wakeup(&fp_event_count);
	selwakeup(&fp_sel);

	for (unsigned i = 0; i < VAYU_FP_WATCHERS; i++) {
		vayu_fp_watch_fn fn;
		void *context;

		lck_mtx_lock(fp_watch_lock);
		fn = fp_watcher[i].used ? fp_watcher[i].fn : NULL;
		context = fp_watcher[i].context;
		if (fn != NULL) {
			fp_watcher[i].running++;        /* counted, so that vayu_fp_unwatch() can wait for it */
		}
		lck_mtx_unlock(fp_watch_lock);
		if (fn == NULL) {
			continue;
		}
		fn(context, &event);
		lck_mtx_lock(fp_watch_lock);
		fp_watcher[i].running--;
		if (fp_watcher[i].running == 0) {
			wakeup(&fp_watcher[i]);
		}
		lck_mtx_unlock(fp_watch_lock);
	}
}

int
vayu_fp_watch(vayu_fp_watch_fn fn, void *context)
{
	int token = -1;

	if (fn == NULL) {
		return -EINVAL;
	}
	lck_mtx_lock(fp_watch_lock);
	for (unsigned i = 0; i < VAYU_FP_WATCHERS; i++) {
		if (!fp_watcher[i].used && !fp_watcher[i].stopping) {
			fp_watcher[i].used = true;
			fp_watcher[i].fn = fn;
			fp_watcher[i].context = context;
			token = (int)i;
			break;
		}
	}
	lck_mtx_unlock(fp_watch_lock);
	return token < 0 ? -EBUSY : token;
}

void
vayu_fp_unwatch(int token)
{
	if (token < 0 || token >= VAYU_FP_WATCHERS) {
		return;
	}
	lck_mtx_lock(fp_watch_lock);
	if (!fp_watcher[token].used && !fp_watcher[token].stopping) {
		lck_mtx_unlock(fp_watch_lock);
		return;
	}
	/* from here the slot takes no new event and is not handed out again until the one in flight is done */
	fp_watcher[token].used = false;
	fp_watcher[token].stopping = true;
	{
		struct timespec step;
		uint64_t deadline = fp_now_us() + (uint64_t)VAYU_FP_UNWATCH_WAIT_S * 1000000u;

		step.tv_sec = 0;
		step.tv_nsec = 100 * 1000000L;
		while (fp_watcher[token].running != 0 && fp_now_us() < deadline) {
			(void)msleep(&fp_watcher[token], fp_watch_lock, PRIBIO, "vayu-fp-unwatch", &step);
		}
		if (fp_watcher[token].running != 0) {
			note("a watcher is still delivering after %u s; it is forgotten anyway\n", VAYU_FP_UNWATCH_WAIT_S);
		}
	}
	fp_watcher[token].fn = NULL;
	fp_watcher[token].context = NULL;
	fp_watcher[token].stopping = false;
	lck_mtx_unlock(fp_watch_lock);
}

/* ---- the TLMM: read a pin, and (vayu_fp_rst only) pulse the reset pin ------------------------------------- */

static vm_offset_t
fp_pin_page(uint64_t tile, uint32_t pin)
{
	return ml_io_map((vm_offset_t)(tile + TLMM_PIN_STRIDE * pin), TLMM_PIN_STRIDE);
}

static void
fp_pin_report(const char *what, uint32_t pin, uint32_t cfg, uint32_t io)
{
	note("%s GPIO %u: cfg 0x%08x (pull %u, function %u, drive %u, output %u), io 0x%08x (in %u, out %u)\n",
	    what, pin, cfg, cfg & TLMM_CFG_PULL_MASK, (cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK,
	    (cfg >> TLMM_CFG_DRIVE_SHIFT) & TLMM_CFG_DRIVE_MASK, (cfg & TLMM_CFG_OE) != 0,
	    io, io & TLMM_IO_IN, (io & TLMM_IO_OUT) != 0);
}

/*
 * The one GPIO write this file can make (vayu_fp_rst=1, level >= 2, and the pin's tile named): the reset pin's cfg
 * output-enable bit and io output bit only, in the vendor's order (low 3 ms, high, 10 ms), and both registers given
 * back as they were found. The interrupt pin is never written at any level.
 */
static void
fp_reset_pulse(void)
{
	uint32_t cfg, io;

	if (fp_rst == 0 || fp_rst_pin == 0) {
		return;
	}
	lck_mtx_lock(fp_lock);
	if (fp_xfer_active || fp_rst_busy) {
		lck_mtx_unlock(fp_lock);
		note("the reset pulse is skipped: the SE is busy\n");
		return;
	}
	fp_rst_busy = true;
	lck_mtx_unlock(fp_lock);
	lck_mtx_lock(fp_rst_lock);              /* one pulse at a time; the SE's own lock stays free */
	cfg = *(volatile uint32_t *)(fp_rst_pin + TLMM_CFG_OFF);
	io = *(volatile uint32_t *)(fp_rst_pin + TLMM_IO_OFF);
	/*
	 * A pin the loader has muxed to some other function is not driven: writing its io bit would fight
	 * whatever owns it. The same check the 8796 line's fp_reset_pulse() made before its first write.
	 */
	if (((cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK) != 0) {
		lck_mtx_unlock(fp_rst_lock);
		lck_mtx_lock(fp_lock);
		fp_rst_busy = false;
		lck_mtx_unlock(fp_lock);
		note("reset: GPIO %u is muxed to function %u, not to a plain GPIO: no write is made\n", fp_gpio_reset,
		    (cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK);
		return;
	}
	*(volatile uint32_t *)(fp_rst_pin + TLMM_CFG_OFF) = cfg | TLMM_CFG_OE;
	*(volatile uint32_t *)(fp_rst_pin + TLMM_IO_OFF) = io & ~TLMM_IO_OUT;            /* reset low */
	delay(3000);
	*(volatile uint32_t *)(fp_rst_pin + TLMM_IO_OFF) = io | TLMM_IO_OUT;             /* reset high */
	delay(10000);
	/*
	 * vayu_fp_rst=2 is the 8796 line's second shape (its fp_reset_pulse(), bsd/dev/vayu_fp.c:826-833):
	 * the pin is pulsed and then KEPT released and driven, instead of both registers being given back.
	 * The part has to see reset high while the trustlet takes it over, and a pin the driver gives back
	 * to the loader's own configuration can be pulled low by that configuration between two touches.
	 * 1 keeps this file's older behaviour, and 0 writes nothing at all.
	 */
	if (fp_rst < 2) {
		*(volatile uint32_t *)(fp_rst_pin + TLMM_IO_OFF) = io;
		*(volatile uint32_t *)(fp_rst_pin + TLMM_CFG_OFF) = cfg;
	}
	lck_mtx_unlock(fp_rst_lock);
	lck_mtx_lock(fp_lock);
	fp_rst_busy = false;
	lck_mtx_unlock(fp_lock);
	if (fp_rst >= 2) {
		note("reset GPIO %u pulsed (low 3 ms, high 10 ms) and KEPT HIGH (vayu_fp_rst=%u, cfg 0x%08x io 0x%08x)\n",
		    fp_gpio_reset, fp_rst, cfg | TLMM_CFG_OE, io | TLMM_IO_OUT);
	} else {
		note("reset GPIO %u pulsed (low 3 ms, then high 10 ms); cfg and io given back as 0x%08x/0x%08x\n",
		    fp_gpio_reset, cfg, io);
	}
}

/* ---- the SE: cancel and abort, configure, one polled full-duplex transfer --------------------------------- */

/*
 * Cancel, then abort, as bsd/dev/vayu_ir.c:318-360 does (mainline's handle_se_timeout): stop the watermark, ask for
 * cancel, wait for its completion bit or for the sequencer to go idle, then abort. 1 for cancel, 2 for abort, 0 for
 * neither. No logging: vayu_fp_quiesce() calls it with interrupts off.
 */
static int
fp_stop_cmd(uint32_t timeout_us)
{
	uint64_t deadline;
	uint32_t status;

	se_wr(SE_GENI_TX_WATERMARK_REG, 0);
	se_wr(SE_GENI_RX_WATERMARK, 0);
	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);

	se_wr(SE_GENI_M_CMD_CTRL_REG, M_CMD_CANCEL);
	deadline = fp_now_us() + timeout_us;
	for (;;) {
		uint32_t irq = se_rd(SE_GENI_M_IRQ_STATUS);

		status = se_rd(SE_GENI_STATUS);
		if ((irq != 0xffffffffu && (irq & M_IRQ_CMD_CANCEL) != 0) ||
		    (status != 0xffffffffu && (status & M_ACTIVE) == 0)) {
			se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
			return 1;
		}
		if (fp_now_us() >= deadline) {
			break;
		}
	}

	se_wr(SE_GENI_M_CMD_CTRL_REG, M_CMD_ABORT);
	deadline = fp_now_us() + timeout_us;
	for (;;) {
		uint32_t irq = se_rd(SE_GENI_M_IRQ_STATUS);

		status = se_rd(SE_GENI_STATUS);
		if ((irq != 0xffffffffu && (irq & M_IRQ_CMD_ABORT) != 0) ||
		    (status != 0xffffffffu && (status & M_ACTIVE) == 0)) {
			se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
			return 2;
		}
		if (fp_now_us() >= deadline) {
			break;
		}
	}

	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	return 0;
}

/* The packing the vendor's se_get_packing_config() gives for 8-bit words, one per vector (vayu_qup_spi.c:2317-2350). */
static void
fp_packing(uint32_t words)
{
	uint32_t cfg0, cfg1;

	if (words >= 4) {
		cfg0 = 0x0007f8fe;
		cfg1 = 0x000ffefe;
	} else if (words == 2) {
		cfg0 = 0x0007fcfe;
		cfg1 = 0;
	} else {
		cfg0 = 0x000000ff;
		cfg1 = 0;
	}
	se_wr(SE_GENI_TX_PACKING_CFG0, cfg0);
	se_wr(SE_GENI_TX_PACKING_CFG1, cfg1);
	se_wr(SE_GENI_RX_PACKING_CFG0, cfg0);
	se_wr(SE_GENI_RX_PACKING_CFG1, cfg1);
	se_wr(SE_GENI_BYTE_GRAN, 8 / 16);       /* 0 = four 8-bit words per FIFO word */
}

/*
 * Level >= 2 only: the SE's own registers, set the way bsd/dev/vayu_qup_spi.c:2481-2597 sets them -- FIFO mode,
 * SPI mode 0, 8-bit words. The clock divider is written only when vayu_fp_spi_hz > 0; otherwise M_CLK_CFG and
 * CLK_SEL are read and reported as the loader left them, because the loader's vote is what the secure world set up.
 */
static bool
fp_se_configure(void)
{
	uint32_t status, div;

	status = se_rd(SE_GENI_STATUS);
	if (status != 0xffffffffu && (status & M_ACTIVE) != 0) {
		int how = fp_stop_cmd(FP_STOP_TIMEOUT_US);

		note("a command was left active (status 0x%08x); stopped by %s\n", status,
		    how == 1 ? "cancel" : how == 2 ? "abort" : "neither");
		if (how == 0) {
			return false;
		}
	}

	se_wr(SE_GSI_EVENT_EN, 0);
	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_GENI_S_IRQ_CLEAR, 0xffffffffu);
	se_wr(GENI_CGC_CTRL, se_rd(GENI_CGC_CTRL) | GENI_CGC_DEFAULT);
	se_wr(SE_DMA_GENERAL_CFG, se_rd(SE_DMA_GENERAL_CFG) | DMA_CGC_DEFAULT);
	se_wr(GENI_OUTPUT_CTRL, GENI_OUTPUT_DEFAULT);
	se_wr(GENI_FORCE_DEFAULT_REG, FORCE_DEFAULT);
	se_wr(SE_GENI_DMA_MODE_EN, se_rd(SE_GENI_DMA_MODE_EN) & ~DMA_MODE_EN);
	se_wr(SE_IRQ_EN, se_rd(SE_IRQ_EN) | SE_IRQ_BITS);
	se_wr(SE_GENI_M_IRQ_EN, M_IRQ_EN_BITS);

	se_wr(SE_SPI_LOOPBACK, se_rd(SE_SPI_LOOPBACK) & ~SPI_LOOPBACK_MSK);
	se_wr(SE_SPI_CPHA, se_rd(SE_SPI_CPHA) & ~SPI_CPHA_BIT);
	se_wr(SE_SPI_CPOL, se_rd(SE_SPI_CPOL) & ~SPI_CPOL_BIT);
	se_wr(SE_SPI_DEMUX_SEL, 0);
	se_wr(SE_SPI_DEMUX_OUTPUT_INV, 0);
	se_wr(SE_SPI_TRANS_CFG, se_rd(SE_SPI_TRANS_CFG) & ~SPI_CS_TOGGLE);
	se_wr(SE_SPI_PRE_POST_CMD_DLY, 0);
	se_wr(SE_SPI_DELAY_COUNTERS, 0);
	se_wr(SE_SPI_WORD_LEN, (se_rd(SE_SPI_WORD_LEN) & ~SPI_WORD_LEN_MSK) | (8 - SPI_MIN_WORD_LEN));
	fp_packing(fp_pack_words);

	if (fp_spi_hz != 0) {
		div = (FP_XO_HZ + fp_spi_hz - 1) / fp_spi_hz;
		if (div < 1) {
			div = 1;
		}
		se_wr(SE_GENI_CLK_SEL, 0);
		se_wr(GENI_SER_M_CLK_CFG, (div << SER_CLK_DIV_SHFT) | SER_CLK_EN);
		note("SE clock set: 19.2 MHz / %u = %u Hz (vayu_fp_spi_hz=%u)\n", div, FP_XO_HZ / div, fp_spi_hz);
	} else {
		note("SE clock left as the loader left it: M_CLK_CFG 0x%08x, CLK_SEL 0x%08x (vayu_fp_spi_hz=0; the "
		    "device tree caps this SE at 50 MHz)\n", se_rd(GENI_SER_M_CLK_CFG), se_rd(SE_GENI_CLK_SEL) & 7u);
	}

	se_wr(SE_GENI_RX_WATERMARK, 0);
	se_wr(SE_GENI_RX_RFR_WATERMARK, fp_rx_depth > 2 ? fp_rx_depth - 2 : 0);
	fp_configured = true;
	return true;
}

static uint32_t
fp_word_from_bytes(const uint8_t *buf, uint32_t offset, uint32_t bytes)
{
	uint32_t word = 0;

	for (uint32_t i = 0; i < bytes; i++) {
		word |= (uint32_t)buf[offset + i] << (8 * i);
	}
	return word;
}

static void
fp_bytes_from_word(uint32_t word, uint8_t *buf, uint32_t offset, uint32_t bytes)
{
	for (uint32_t i = 0; i < bytes; i++) {
		buf[offset + i] = (uint8_t)(word >> (8 * i));
	}
}

/* Drain what the RX FIFO holds, up to `length` bytes in all. Returns how many bytes were taken. */
static uint32_t
fp_drain_rx(uint8_t *rx, uint32_t got, uint32_t length)
{
	uint32_t words = se_rd(SE_GENI_RX_FIFO_STATUS) & RX_FIFO_WC_MSK;

	while (words > 0 && got < length) {
		uint32_t word = se_rd(SE_GENI_RX_FIFOn);
		uint32_t bytes = length - got < fp_pack_words ? length - got : fp_pack_words;

		if (rx != NULL) {
			fp_bytes_from_word(word, rx, got, bytes);
		}
		got += bytes;
		words--;
	}
	return got;
}

/* Keep the TX FIFO fed while its words drain. Returns how many bytes were put in. */
static uint32_t
fp_fill_tx(const uint8_t *tx, uint32_t sent, uint32_t length)
{
	uint32_t used = se_rd(SE_GENI_TX_FIFO_STATUS) & TX_FIFO_WC_MSK;
	uint32_t room = used < fp_tx_depth ? fp_tx_depth - used : 0;

	while (room > 0 && sent < length) {
		uint32_t bytes = length - sent < fp_pack_words ? length - sent : fp_pack_words;

		se_wr(SE_GENI_TX_FIFOn, fp_word_from_bytes(tx, sent, bytes));
		sent += bytes;
		room--;
	}
	return sent;
}

/*
 * One full-duplex transfer, polled the way bsd/dev/vayu_qup_spi.c:2625-2760 does it: the two lengths, M_CMD0, the
 * TX FIFO fed as it drains, the RX FIFO drained as it fills, M_CMD_DONE ends it. Every exit is bounded and a
 * timeout runs the cancel-then-abort. The caller holds nothing (this takes fp_lock itself).
 */
static int
fp_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length, uint64_t *elapsed_us)
{
	uint32_t tx_sent = 0, rx_got = 0, polls = 0;
	uint64_t start, deadline;
	int error = 0;

	if (!fp_se_ready || length == 0 || length > SPI_TRANS_LEN_MSK) {
		return EINVAL;
	}
	*elapsed_us = 0;
	lck_mtx_lock(fp_lock);
	if (fp_rst_busy) {
		lck_mtx_unlock(fp_lock);
		return EBUSY;
	}
	if (!fp_configured && !fp_se_configure()) {
		lck_mtx_unlock(fp_lock);
		return EIO;
	}

	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_GENI_TX_WATERMARK_REG, 0);
	se_wr(SE_GENI_RX_WATERMARK, 0);
	se_wr(SE_SPI_TX_TRANS_LEN, length & SPI_TRANS_LEN_MSK);
	se_wr(SE_SPI_RX_TRANS_LEN, length & SPI_TRANS_LEN_MSK);

	start = fp_now_us();
	fp_xfer_bytes = length;
	fp_xfer_active = true;
	se_wr(SE_GENI_M_CMD0, SPI_FULL_DUPLEX << M_OPCODE_SHFT);

	if (tx != NULL) {
		tx_sent = fp_fill_tx(tx, tx_sent, length);
	}
	deadline = start + fp_timeout_us(length);
	for (;;) {
		uint32_t irq = se_rd(SE_GENI_M_IRQ_STATUS);

		if ((irq & M_ERRORS) != 0) {
			note("transfer error: M_IRQ_STATUS 0x%08x, SE_GENI_STATUS 0x%08x; cancelling, then aborting\n",
			    irq, se_rd(SE_GENI_STATUS));
			fp_stop_cmd(FP_STOP_TIMEOUT_US);
			error = EIO;
			break;
		}

		rx_got = fp_drain_rx(rx, rx_got, length);
		if (tx != NULL && tx_sent < length) {
			tx_sent = fp_fill_tx(tx, tx_sent, length);
		}

		if ((irq & M_CMD_DONE) != 0) {
			rx_got = fp_drain_rx(rx, rx_got, length);   /* the last word may have come with the bit */
			if (rx != NULL && rx_got != length) {
				error = EIO;
			}
			break;
		}

		if (fp_now_us() >= deadline) {
			note("transfer timed out after %llu us: M_IRQ_STATUS 0x%08x, tx %u/%u, rx %u/%u; cancelling, "
			    "then aborting\n", (unsigned long long)(fp_now_us() - start), irq, tx_sent, length, rx_got,
			    length);
			fp_stop_cmd(FP_STOP_TIMEOUT_US);
			error = ETIMEDOUT;
			break;
		}
		if ((++polls & 0x3ffu) == 0) {
			delay(1);
		}
	}

	*elapsed_us = fp_now_us() - start;
	se_wr(SE_GENI_TX_WATERMARK_REG, 0);
	se_wr(SE_GENI_RX_WATERMARK, 0);
	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	fp_xfer_active = false;
	fp_xfer_bytes = 0;
	lck_mtx_unlock(fp_lock);
	return error;
}

/* ---- the secure world: one SCM word ---------------------------------------------------------------------- */

/*
 * The secure world, through the tree's one lock (sys/vayu_scm.h). Two steps, never mixed: first whether the call is
 * available at all, then the call itself. The only word this file asks about without an operator's is the generic
 * SCM_CALL(6, 1) (bsd/dev/vayu_pas.c:1668); the numbering of the sensor's own TrustZone app is not in this tree
 * (reports/P/BIO-FINGERPRINT-STUDY.md records it as unknown), so it is never guessed -- vayu_fp_scm_fn= carries it.
 */
static int32_t
fp_scm_available(uint64_t fn, uint64_t *answer)
{
	uint64_t available = 0;
	int32_t result;

	*answer = 0;
	result = vayu_scm_call(fp_scm_convention | FP_SCM_SIP | FP_SCM_IS_CALL_AVAILABLE, FP_SCM_ONE_VALUE,
	    FP_SCM_SIP | (fn != 0 ? fn : FP_SCM_IS_CALL_AVAILABLE), 0, 0, 0, &available);
	if (result != 0 || available != 1) {
		/* the 32-bit convention, as bsd/dev/vayu_pas.c:1847-1849 does when the 64-bit one is refused */
		available = 0;
		result = vayu_scm_call(FP_SCM_SIP | FP_SCM_IS_CALL_AVAILABLE, FP_SCM_ONE_VALUE,
		    FP_SCM_SIP | (fn != 0 ? fn : FP_SCM_IS_CALL_AVAILABLE), 0, 0, 0, &available);
		if (result == 0 && available == 1) {
			fp_scm_convention = 0;
		}
	}
	fp_scm_calls++;
	*answer = available;
	note("SCM: IS_CALL_AVAILABLE of %s%#llx (%s calls): result %d, answer %#llx\n", fn != 0 ? "" : "SCM_CALL(6, 1) ",
	    (unsigned long long)(fn != 0 ? fn : FP_SCM_IS_CALL_AVAILABLE),
	    fp_scm_convention != 0 ? "64-bit" : "32-bit", result, (unsigned long long)available);
	fp_event_post(VAYU_FP_EVENT_SCM, (uint32_t)result, &available, sizeof(available));
	return result;
}

/* IS_CALL_AVAILABLE of that word, then the word itself. Returns the call's own result (or the availability's). */
static int32_t
fp_scm_send(uint64_t fn, uint32_t args_word, const uint64_t arg[4], uint64_t *answer)
{
	uint64_t available = 0;
	int32_t result;

	result = fp_scm_available(fn, &available);
	if (result != 0 || available != 1) {
		*answer = available;
		return result != 0 ? result : -1;
	}
	result = vayu_scm_call(fp_scm_convention | FP_SCM_SIP | fn,
	    args_word != 0 ? args_word : FP_SCM_ONE_VALUE, arg[0], arg[1], arg[2], arg[3], answer);
	fp_scm_calls++;
	note("SCM: sent %#llx (arguments word %#x, x2..x5 %#llx %#llx %#llx %#llx): result %d, answer %#llx\n",
	    (unsigned long long)fn, args_word != 0 ? args_word : (uint32_t)FP_SCM_ONE_VALUE,
	    (unsigned long long)arg[0], (unsigned long long)arg[1], (unsigned long long)arg[2],
	    (unsigned long long)arg[3], result, (unsigned long long)*answer);
	fp_event_post(VAYU_FP_EVENT_SCM, (uint32_t)result, answer, sizeof(*answer));
	return result;
}

/* ---- the qseecom image: read /fw, then place it ---------------------------------------------------------- */

/* A file of /fw on the root, read whole into memory of ours (bsd/dev/vayu_pas.c:1874-1912). */
static const uint8_t *
fp_root_file(const char *name, uint64_t *size)
{
	char path[64];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	*size = 0;
	if (rootvnode == NULLVP) {
		return NULL;
	}
	snprintf(path, sizeof(path), "/fw/%s", name);
	if (vnode_lookup(path, 0, &vnode, context) != 0) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    attributes.va_data_size > FP_IMAGE_MAX) {
		vnode_put(vnode);
		return NULL;
	}
	data = kalloc_data(attributes.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		return NULL;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		note("%s: read error %d, %d bytes left\n", path, error, left);
		kfree_data(data, attributes.va_data_size);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

static void
fp_image_forget(void)
{
	for (unsigned s = 0; s < fp_ta_image.segments; s++) {
		if (fp_ta_image.segment[s].alloc != 0) {
			uint8_t *tmp_ = __DECONST(uint8_t *, fp_ta_image.segment[s].file);
			kfree_data(tmp_, fp_ta_image.segment[s].alloc);
		}
		fp_ta_image.segment[s].file = NULL;
		fp_ta_image.segment[s].alloc = 0;
	}
	if (fp_ta_image.header_alloc != 0) {
		uint8_t *tmp_ = __DECONST(uint8_t *, fp_ta_image.header);
		kfree_data(tmp_, fp_ta_image.header_alloc);
	}
	memset(&fp_ta_image, 0, sizeof(fp_ta_image));
}

#define FP_MDT_HASH(flags)      (((flags) >> 24 & 7) == 2)      /* mdt_loader.h: the hash segment's type */
#define FP_MDT_RELOCATABLE      (1u << 27)                      /* mdt_loader.h: QCOM_MDT_RELOCATABLE */

struct fp_elf_segment {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};

/*
 * The device app's image: "<name>.mdt" and its "<name>.bNN" segments, read and checked with the same rules
 * bsd/dev/vayu_pas.c:1957-2055 applies to a remote processor's image (an ELF32 header of at most one page, a hash
 * segment whose length closes the file, loadable segments, the relocatable flag). A qseecom image is not placed the
 * way a remote processor's is: the secure world parses the ELF itself, so the buffer handed to it is the ELF image
 * reconstructed -- the header at offset 0 and every segment at its own p_offset.
 */
static bool
fp_image_read(const char *name)
{
	struct fp_elf_segment segment;
	char file[40];
	uint64_t size = 0, hashes = 0;
	uint32_t count, lowest = ~0u, highest = 0;
	uint8_t first[4] = { 0 };

	fp_image_forget();
	fp_ta_state = VAYU_FP_TA_ST_NONE;
	snprintf(file, sizeof(file), "%s.mdt", name);
	fp_ta_image.header = fp_root_file(file, &size);
	if (fp_ta_image.header == NULL) {
		note("no /fw/%s: the image of the app \"%s\" is not on the root (the phone's firmware image carries "
		    "it as /image/%s.mdt)\n", file, name, name);
		fp_ta_state = VAYU_FP_TA_ST_FAILED;
		return false;
	}
	fp_ta_image.header_size = size;
	fp_ta_image.header_alloc = size;
	count = size >= 52 + 2 * 32 ? fp_ta_image.header[44] | fp_ta_image.header[45] << 8 : 0;
	memcpy(first, fp_ta_image.header, size < sizeof(first) ? size : sizeof(first));
	if (size < 5 || memcmp(fp_ta_image.header, "\177ELF\1", 5) != 0 || count < 3 || count > FP_SEGMENT_MAX ||
	    52 + 32 * count > size || size > FP_MDT_MAX) {
		note("/fw/%s is not such a header (%02x %02x %02x %02x, %u segments, %llu bytes)\n", file, first[0],
		    first[1], first[2], first[3], count, size);
		goto fail;
	}

	for (uint32_t i = 0; i < count; i++) {
		memcpy(&segment, fp_ta_image.header + 52 + 32 * i, sizeof(segment));
		if (FP_MDT_HASH(segment.flags)) {
			hashes = segment.file_size;
		}
		if (segment.type != 1 || FP_MDT_HASH(segment.flags) || segment.memory_size == 0) {
			continue;
		}
		fp_ta_image.relocatable |= (segment.flags & FP_MDT_RELOCATABLE) != 0;
		lowest = segment.paddr < lowest ? segment.paddr : lowest;
	}
	if (52 + 32 * count + hashes != size) {
		note("/fw/%s: the header file has %llu bytes, the header %u and the hashes %llu\n", file, size,
		    52 + 32 * count, hashes);
		goto fail;
	}

	for (uint32_t i = 0; i < count; i++) {
		uint64_t file_size = 0;

		memcpy(&segment, fp_ta_image.header + 52 + 32 * i, sizeof(segment));
		if (segment.type != 1 || FP_MDT_HASH(segment.flags) || segment.memory_size == 0) {
			continue;
		}
		if (segment.file_size > segment.memory_size || segment.offset < size ||
		    (uint64_t)segment.offset + segment.file_size > FP_IMAGE_MAX) {
			/* the segments follow the header in an MDT file, and one that starts inside it is not one */
			note("/fw/%s: segment %u (%#x + %#x) does not follow the %llu-byte header\n", file, i,
			    segment.offset, segment.file_size, size);
			goto fail;
		}
		highest = segment.offset + segment.file_size > highest ? segment.offset + segment.file_size : highest;
		fp_ta_image.segment[fp_ta_image.segments].offset = segment.offset;
		fp_ta_image.segment[fp_ta_image.segments].file_size = segment.file_size;
		fp_ta_image.segment[fp_ta_image.segments].memory_size = segment.memory_size;
		fp_ta_image.segment[fp_ta_image.segments].file = NULL;
		fp_ta_image.segment[fp_ta_image.segments].alloc = 0;
		if (segment.file_size != 0) {
			snprintf(file, sizeof(file), "%s.b%02u", name, i);
			fp_ta_image.segment[fp_ta_image.segments].file = fp_root_file(file, &file_size);
			if (fp_ta_image.segment[fp_ta_image.segments].file == NULL) {
				note("no /fw/%s\n", file);
				goto fail;
			}
			fp_ta_image.segment[fp_ta_image.segments].alloc = file_size;
			if (file_size != segment.file_size) {
				note("/fw/%s has %llu bytes, the header says %u\n", file, file_size, segment.file_size);
				fp_ta_image.segments++;
				goto fail;
			}
		}
		fp_ta_image.segments++;
	}
	if (fp_ta_image.segments == 0) {
		note("/fw/%s: no loadable segment\n", name);
		goto fail;
	}

	fp_ta_image.lowest = lowest;
	if (highest < size) {
		highest = (uint32_t)size;
	}
	fp_ta_image.length = ((highest + 0xfffu) & ~0xfffu);
	if ((uint64_t)fp_ta_image.length > FP_IMAGE_MAX) {
		note("/fw/%s: %#x bytes do not fit in %#x\n", name, fp_ta_image.length, FP_IMAGE_MAX);
		goto fail;
	}
	fp_ta_state = VAYU_FP_TA_ST_READ;
	note("the app's image is whole: a header of %llu bytes (%llu of hashes), %u loadable segments, %#x bytes "
	    "reconstructed, linked at %#x%s\n", size, hashes, fp_ta_image.segments, fp_ta_image.length, lowest,
	    fp_ta_image.relocatable ? " (relocatable)" : "");
	return true;

fail:
	fp_ta_state = VAYU_FP_TA_ST_FAILED;
	fp_image_forget();
	return false;
}

/*
 * Level >= 3 and vayu_fp_ta_base != 0 only: the reconstructed image written into the qseecom region, flushed to the
 * point of coherency, and read back byte for byte. The region is the secure world's; nothing here writes it unless
 * the operator named the base.
 */
static int
fp_image_place(uint64_t base, uint64_t *placed, uint32_t *length)
{
	volatile uint8_t *region;
	uint64_t size, wrong = 0;

	*placed = 0;
	*length = 0;
	if (fp_ta_state != VAYU_FP_TA_ST_READ) {
		return fp_ta_state == VAYU_FP_TA_ST_NONE ? ENXIO : EINVAL;
	}
	if (base == 0) {
		note("no vayu_fp_ta_base: the qseecom region belongs to the secure world and is not written\n");
		return ENXIO;
	}
	size = (fp_ta_image.length + 0xfffu) & ~0xfffu;
	region = (volatile uint8_t *)ml_io_map_wcomb((vm_offset_t)base, (vm_size_t)size);
	if (region == NULL) {
		note("the qseecom region at 0x%llx (%llu bytes) cannot be mapped\n", (unsigned long long)base,
		    (unsigned long long)size);
		fp_ta_state = VAYU_FP_TA_ST_FAILED;
		return ENOMEM;
	}
	for (uint32_t i = 0; i < fp_ta_image.header_size; i++) {
		region[i] = fp_ta_image.header[i];
	}
	for (unsigned s = 0; s < fp_ta_image.segments; s++) {
		for (uint32_t i = 0; i < fp_ta_image.segment[s].file_size; i++) {
			region[fp_ta_image.segment[s].offset + i] = fp_ta_image.segment[s].file[i];
		}
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)region, (size_t)size);

	for (uint32_t i = 0; i < fp_ta_image.header_size; i++) {
		wrong += region[i] != fp_ta_image.header[i];
	}
	for (unsigned s = 0; s < fp_ta_image.segments; s++) {
		for (uint32_t i = 0; i < fp_ta_image.segment[s].file_size; i++) {
			wrong += region[fp_ta_image.segment[s].offset + i] != fp_ta_image.segment[s].file[i];
		}
	}
	note("the app's image is placed at 0x%llx (%#llx bytes) and read back: %llu unit(s) differ\n",
	    (unsigned long long)base, (unsigned long long)size, wrong);
	if (wrong != 0) {
		fp_ta_state = VAYU_FP_TA_ST_FAILED;
		return EIO;
	}
	fp_ta_placed = base;
	fp_ta_image.length = (uint32_t)size;
	fp_ta_state = VAYU_FP_TA_ST_PLACED;
	*placed = base;
	*length = (uint32_t)size;

	if (fp_ta_vmid != 0) {
		/* TrustZone's MEM_PROT_ASSIGN: the pages become the secure world's too, read/write, with HLOS's (3). */
		int assigned = vayu_scm_assign_shared(base, size, fp_ta_vmid);

		note("MEM_PROT_ASSIGN of 0x%llx (%llu bytes) for VMID %u: %d\n", (unsigned long long)base,
		    (unsigned long long)size, fp_ta_vmid, assigned);
		if (assigned != 0) {
			note("the assignment was refused: the secure world may not see the image (its call decides)\n");
		}
	}
	return 0;
}

/* ---- the probe ------------------------------------------------------------------------------------------- */

static uint64_t fp_pin_tile_scan(uint32_t pin, const char *role, const char *argument, vm_offset_t *page);  /* below */

static void
fp_probe(void)
{
	uint32_t fw, proto, version, hw0, hw1;

	/* F46-03: tz_only skips TZ-owned SE3 MMIO while preserving GPIO 37/120 + ldoa17 */
	if (fp_f46_cfg.tz_only) {
		note("probe: skipped AP MMIO on TZ-owned SE3 0x%08llx (tz_only=1); resolving GPIO 37/120 pins\n",
		    (unsigned long long)fp_se_phys);
		fp_se = 0;
		goto fp_probe_pins;
	}
	note("probe: the SE at phys 0x%08llx (spi@88c000 = qupv3_se3_spi of QUP wrapper 0), read-only\n",
	    (unsigned long long)fp_se_phys);
	fp_se = ml_io_map((vm_offset_t)fp_se_phys, (vm_size_t)fp_se_size);
	if (fp_se == 0) {
		note("the SE at 0x%08llx cannot be mapped\n", (unsigned long long)fp_se_phys);
		fp_event_post(VAYU_FP_EVENT_REPORT, EIO, NULL, 0);
		return;
	}

	fw = se_rd(GENI_FW_REVISION_RO);
	proto = (fw & FW_REV_PROTOCOL_MSK) >> FW_REV_PROTOCOL_SHFT;
	version = fw & FW_REV_VERSION_MSK;
	note("SE: GENI_FW_REVISION_RO 0x%08x (protocol %u, version %u), status 0x%08x, M_CLK_CFG 0x%08x, CLK_SEL "
	    "0x%08x, FIFO interface disabled %u\n", fw, proto, version, se_rd(SE_GENI_STATUS),
	    se_rd(GENI_SER_M_CLK_CFG), se_rd(SE_GENI_CLK_SEL) & 7u, se_rd(GENI_IF_FIFO_DISABLE_RO) & 1u);
	if (fw == 0xffffffffu || fw == 0) {
		note("the SE is not clocked (GENI_FW_REVISION_RO 0x%08x): the loader has to vote QUP wrapper 0 SE3's "
		    "clock and take GPIO 144-147 to function qup3 first; nothing else is tried here\n", fw);
		fp_event_post(VAYU_FP_EVENT_REPORT, ENODEV, NULL, 0);
		return;
	}
	if (proto != SE_PROTO_SPI) {
		note("the SE's firmware speaks protocol %u, not %u (SPI); XNU cannot load SE firmware -- boot Android "
		    "once, then straight back into the loader\n", proto, SE_PROTO_SPI);
		fp_event_post(VAYU_FP_EVENT_REPORT, ENODEV, NULL, 0);
		return;
	}
	fp_se_fw = fw;
	fp_se_protocol = proto;
	fp_se_version = version;
	hw0 = se_rd(SE_HW_PARAM_0);
	hw1 = se_rd(SE_HW_PARAM_1);
	fp_tx_width = (hw0 & TX_FIFO_WIDTH_MSK) >> TX_FIFO_WIDTH_SHFT;
	fp_tx_depth = (hw0 & TX_FIFO_DEPTH_MSK) >> TX_FIFO_DEPTH_SHFT;
	fp_rx_depth = (hw1 & RX_FIFO_DEPTH_MSK) >> RX_FIFO_DEPTH_SHFT;
	fp_pack_words = fp_tx_width / 8u;
	if (fp_pack_words < 1) {
		fp_pack_words = 1;
	} else if (fp_pack_words > 4) {
		fp_pack_words = 4;
	}
	note("SE hardware: TX FIFO %u words x %u bits, RX FIFO %u words, %u byte(s) per FIFO word\n", fp_tx_depth,
	    fp_tx_width, fp_rx_depth, fp_pack_words);
	if (fp_tx_depth == 0 || fp_rx_depth == 0 || fp_tx_width == 0) {
		note("the SE answers with zero FIFO parameters: it is not ready\n");
		fp_event_post(VAYU_FP_EVENT_REPORT, ENODEV, NULL, 0);
		return;
	}
	fp_se_ready = true;

fp_probe_pins:
	if (fp_tile_scan != 0) {
		/* A tile the operator did not name, read out of the pin (below); the scan hands its page back. */
		if (fp_rst_tile == 0) {
			fp_rst_tile = fp_pin_tile_scan(fp_gpio_reset, "reset", "rst", &fp_rst_pin);
		}
		if (fp_irq_tile == 0) {
			fp_irq_tile = fp_pin_tile_scan(fp_gpio_irq, "interrupt", "irq", &fp_irq_pin);
		}
	}
	if (fp_rst_tile != 0) {
		if (fp_rst_pin == 0) {
			fp_rst_pin = fp_pin_page(fp_rst_tile, fp_gpio_reset);
		}
		if (fp_rst_pin != 0) {
			fp_rst_cfg = *(volatile uint32_t *)(fp_rst_pin + TLMM_CFG_OFF);
			fp_rst_io = *(volatile uint32_t *)(fp_rst_pin + TLMM_IO_OFF);
			fp_pin_report("reset", fp_gpio_reset, fp_rst_cfg, fp_rst_io);
		} else {
			note("the reset pin's TLMM page (tile 0x%08llx, GPIO %u) cannot be mapped\n",
			    (unsigned long long)fp_rst_tile, fp_gpio_reset);
		}
	} else {
		note("reset GPIO %u (goodix,gpio-reset): no tile given (vayu_fp_rst_tile=0), the pin is not touched\n",
		    fp_gpio_reset);
	}
	if (fp_irq_tile != 0) {
		if (fp_irq_pin == 0) {
			fp_irq_pin = fp_pin_page(fp_irq_tile, fp_gpio_irq);
		}
		if (fp_irq_pin != 0) {
			fp_irq_cfg = *(volatile uint32_t *)(fp_irq_pin + TLMM_CFG_OFF);
			fp_irq_io = *(volatile uint32_t *)(fp_irq_pin + TLMM_IO_OFF);
			fp_irq_level = (fp_irq_io & TLMM_IO_IN) != 0;
			fp_pin_report("interrupt", fp_gpio_irq, fp_irq_cfg, fp_irq_io);
		} else {
			note("the interrupt pin's TLMM page (tile 0x%08llx, GPIO %u) cannot be mapped\n",
			    (unsigned long long)fp_irq_tile, fp_gpio_irq);
		}
	} else {
		note("interrupt GPIO %u (goodix,gpio-irq): no tile given (vayu_fp_irq_tile=0), the pin is not mapped "
		    "(it is never written at any level)\n", fp_gpio_irq);
	}

	/*
	 * vayu_fp_pwr=1 (default 0): the sensor's supply, pm8150_l17 -- ldoa17 in the boot loader's command
	 * database -- voted at 3.0 V in high-power mode. The vendor's driver asks RPMh for exactly that
	 * before it talks to the part (LDO 3.0 V, PMIC5 LDO HPM, enable); this file wrote no PMIC register
	 * before, and the vote goes through the secure world's own interface (bsd/dev/vayu_pas.c's
	 * vayu_rpmh_send_now()) at level 2 and above only. The vote is never given back: the rail stays up
	 * for the rest of the boot, as Android leaves it.
	 */
	if (fp_level >= 2 && fp_pwr != 0) {
		uint32_t address = 0;
		uint16_t levels[16];

		if (vayu_rpmh_levels("ldoa17", &address, levels, 16) <= 0 || address == 0) {
			note("power: vayu_fp_pwr=%u: the command database has no ldoa17 (pm8150_l17)\n", fp_pwr);
		} else {
			uint32_t commands[3] = { address, address + 8u, address + 4u };
			uint32_t values[3] = { 3000u, 7u, 1u };         /* 3.0 V, PMIC5 LDO high-power mode, enable */

			if (vayu_rpmh_send_now(commands, values, 3, "vayu-fp")) {
				note("power: ldoa17 (pm8150_l17, %#x) 3000 mV in high-power mode: accepted\n", address);
			} else {
				note("power: ldoa17 (%#x): the RPMh vote did not complete\n", address);
			}
		}
	}

	note("the device tree's facts, no hardware read: fingerprint_goodix (goodix,fingerprint) on reset GPIO %u and "
	    "interrupt GPIO %u; the bus spi@88c000 (qupv3_se3_spi, wrapper qcom,qupv3_0_geni_se@8c0000), pins GPIO "
	    "144-147 at function qup3, GIC SPI 0x25c, at most 50 MHz\n", fp_gpio_reset, fp_gpio_irq);
	note("the secure world's facts, no hardware read: qseecom@87900000 (0x87900000, 0x3e00000), memory-region "
	    "qseecom_region@0x9e400000 (0x1400000); the vendor's app for this sensor is \"%s\"; its LDO per the vendor "
	    "is pm8150_l17 at 3.0 V and is never written from here\n", fp_ta_name);
	note("level %u: %s\n", fp_level,
	    fp_level >= 3 ? "the secure world answers (VAYU_FP_IOC_TA, VAYU_FP_IOC_SCM)" :
	    fp_level >= 2 ? "transfers through the SE answer (VAYU_FP_IOC_XFER)" : "the read-only probe only");
	fp_event_post(VAYU_FP_EVENT_REPORT, 0, NULL, 0);
}

/* ---- the interrupt line, watched every vayu_fp_irq_poll ms (it is only read) ------------------------------ */

static void
fp_irq_thread(__unused void *parameter, __unused wait_result_t result)
{
	/* F46-03: 2-sample debounced rising-edge-only IRQ filter */
	struct vayu_fp_f46_irq_sm irq_sm;
	vayu_fp_f46_irq_init(&irq_sm, fp_f46_cfg.lift_low_samples,
	    fp_f46_cfg.edge_high_samples, fp_f46_cfg.max_pre_drains, 5u);
	while (!fp_irq_stop) {
		bool level = (*(volatile uint32_t *)(fp_irq_pin + TLMM_IO_OFF) & TLMM_IO_IN) != 0;

		if (fp_f46_cfg.f45_enabled) {
			enum vayu_fp_f46_irq_action act = vayu_fp_f46_irq_sample(&irq_sm, level ? 1 : 0);
			fp_irq_level = level;
			if (act == VAYU_FP_F46_ACT_CAPTURE) {
				note("interrupt line rising edge (2-sample debounced)\n");
				fp_event_post(VAYU_FP_EVENT_IRQ, 1, NULL, 0);
				vayu_fp_f46_irq_require_lift(&irq_sm);
			}
		} else if (level != fp_irq_level) {
			fp_irq_level = level;
			note("interrupt line is now %s\n", level ? "high" : "low");
			fp_event_post(VAYU_FP_EVENT_IRQ, level ? 1 : 0, NULL, 0);
		}
		delay_for_interval(fp_irq_poll, NSEC_PER_MSEC);
	}
}

/* ---- the read-only self-test (vayu_fp_selftest=1) -------------------------------------------------------- */

/*
 * What one boot-arg buys: in a single iOS boot, the three facts that decide whether this port can work at all -- the
 * physical QUP SE3 answering, the sensor's two device-tree pins as the loader left them, and TrustZone's generic
 * IS_CALL_AVAILABLE -- read and nothing else. No register of the SE is written here (that starts at level 2), no pin
 * is written (that needs vayu_fp_rst=1 at level 2), and no PMIC or flash at any level.
 *
 * The wrapper is the device tree's geniqup@8c0000, reg 0x6000 (ml-sm8150.dtsi:978-980: wrapper 0 owns spi@88c000,
 * i2c0/spi0 at 0x880000 .. spi3 at 0x88c000). Only its QUPV3_HW_VER is read, the one register bsd/dev/vayu_bt.c:1786
 * maps a 4K page for and bsd/dev/vayu_qup_spi.c:2836-2847 reads for wrapper 2.
 */

#define FP_QUP_PHYS_DT          0x008c0000ULL   /* the wrapper of the device tree's spi@88c000 (wrapper 0) */
#define FP_QUP_SIZE             0x1000UL        /* its version register only, as bsd/dev/vayu_bt.c:395 */
#define FP_QUPV3_HW_VER         0x004           /* QUPV3_HW_VER inside the wrapper, bsd/dev/vayu_qup_spi.c:182 */

/*
 * The windows the device tree gives pinctrl@3100000: four tiles of 0x300000 bytes for 176 GPIOs
 * (ml-sm8150.dtsi:2381-2389). All four are surveyed, read only: bsd/dev/vayu_nfc.c:66 records that a *write* through
 * the west window (0x03100000) wedged this phone, and nothing here writes one -- the read of that window is the one
 * lab/receipts/2026-10-23-touch-tlmm.md:26 made (west raw 0, cfg12 0, io12 0) before this file existed. The names are
 * also what vayu_fp_rst_tile= and vayu_fp_irq_tile= accept besides a number.
 */
static const struct {
	const char *name;
	uint64_t base;
	bool surveyed;
} fp_tiles[] = {
	{ "west",  0x03100000ULL, true },
	{ "east",  0x03500000ULL, true },
	{ "north", 0x03900000ULL, true },
	{ "south", 0x03d00000ULL, true },
};
#define FP_TILE_COUNT           (sizeof(fp_tiles) / sizeof(fp_tiles[0]))
#define FP_TILE_SURVEY          4u              /* west, east, north, south */
#define FP_TILE_SIZE            0x300000ULL     /* the reg size of each window in the device tree */
#define FP_PIN_CACHE            (FP_TILE_SURVEY * 2u + 2u)      /* the survey's eight pages and the two named pins */
#define FP_PIN_UNREAD           0xffffffffu

/* The name of a tile for the log, and the value a boot-arg means: one of the four names, or a number. */
static const char *
fp_tile_name(uint64_t base)
{
	for (unsigned i = 0; i < FP_TILE_COUNT; i++) {
		if (fp_tiles[i].base == base) {
			return fp_tiles[i].name;
		}
	}
	return "unnamed";
}

static uint64_t
fp_parse_tile(const char *argument, uint64_t fallback)
{
	char text[16];

	if (!PE_parse_boot_argn(argument, text, sizeof(text))) {
		return fallback;
	}
	for (unsigned i = 0; i < FP_TILE_COUNT; i++) {
		if (strcmp(text, fp_tiles[i].name) == 0) {
			return fp_tiles[i].base;
		}
	}
	return (uint64_t)strtoul(text, NULL, 0);        /* how the base was given before the names */
}

static uint32_t fp_selftest;                    /* vayu_fp_selftest */
static uint64_t fp_qup_phys;                    /* vayu_fp_qup_phys: 0 until the device tree's pair is used */
static vm_offset_t fp_qup_page;                 /* the wrapper's page, mapped once */
static struct vayu_fp_selftest fp_selftest_record;      /* the last run, under fp_lock */
static struct {
	uint64_t tile;
	uint32_t pin;
	vm_offset_t page;
} fp_pin_pages[FP_PIN_CACHE];

/*
 * One pin's page, mapped once and kept: an ml_io_map() of a 4K block takes the whole 16K granule and the io submap is
 * 8 MB for the whole kernel (bsd/sys/hakios.physmap.h:6), so a survey that runs again from VAYU_FP_IOC_SELFTEST must
 * not map the same window twice. The table is full after FP_PIN_CACHE pages, which the survey and the two named pins
 * fill exactly; a page the table could not take is reported as unmappable, never mapped twice.
 */
static vm_offset_t
fp_pin_page_cached(uint64_t tile, uint32_t pin)
{
	for (unsigned i = 0; i < FP_PIN_CACHE; i++) {
		if (fp_pin_pages[i].page != 0 && fp_pin_pages[i].tile == tile && fp_pin_pages[i].pin == pin) {
			return fp_pin_pages[i].page;
		}
	}
	for (unsigned i = 0; i < FP_PIN_CACHE; i++) {
		if (fp_pin_pages[i].page == 0) {
			vm_offset_t page = fp_pin_page(tile, pin);

			if (page != 0) {
				fp_pin_pages[i].tile = tile;
				fp_pin_pages[i].pin = pin;
				fp_pin_pages[i].page = page;
			}
			return page;
		}
	}
	return 0;
}

/* The SE3's identity: does the engine behind 0x88c000 answer, and does it speak SPI? Reads only. */
static bool
fp_selftest_se(struct vayu_fp_selftest *record)
{
	uint32_t fw, protocol, version, hw0, hw1;

	if (fp_se == 0) {
		note("selftest: the SE at 0x%08llx is not mapped, so there is nothing to read (the probe's line says why)\n",
		    (unsigned long long)fp_se_phys);
		return false;
	}
	fw = se_rd(GENI_FW_REVISION_RO);
	protocol = (fw & FW_REV_PROTOCOL_MSK) >> FW_REV_PROTOCOL_SHFT;
	version = fw & FW_REV_VERSION_MSK;
	hw0 = se_rd(SE_HW_PARAM_0);
	hw1 = se_rd(SE_HW_PARAM_1);
	record->se_fw_revision = fw;
	record->se_protocol = protocol;
	record->se_version = version;

	note("selftest: SE3 GENI_FW_REVISION_RO 0x%08x (protocol %u, version %u), SE_HW_PARAM_0 0x%08x, SE_HW_PARAM_1 "
	    "0x%08x, GENI_SER_M_CLK_CFG 0x%08x\n", fw, protocol, version, hw0, hw1, se_rd(GENI_SER_M_CLK_CFG));
	if (fw == 0 || fw == 0xffffffffu) {
		note("selftest: the SE does not answer (0x%08x): the loader has to vote QUP wrapper 0 SE3's clock first\n", fw);
		return false;
	}
	if (protocol != SE_PROTO_SPI) {
		note("selftest: the SE speaks protocol %u, not %u (SPI): XNU loads no SE firmware\n", protocol, SE_PROTO_SPI);
		return false;
	}
	if (((hw0 & TX_FIFO_DEPTH_MSK) >> TX_FIFO_DEPTH_SHFT) == 0 ||
	    ((hw0 & TX_FIFO_WIDTH_MSK) >> TX_FIFO_WIDTH_SHFT) == 0 ||
	    ((hw1 & RX_FIFO_DEPTH_MSK) >> RX_FIFO_DEPTH_SHFT) == 0) {
		note("selftest: the SE answers with zero FIFO parameters: it is not ready\n");
		return false;
	}
	note("selftest: the physical SE3 answers: it speaks SPI and its FIFO sizes are real\n");
	return true;
}

/* Its wrapper: the one register that says the QUP block itself is clocked and alive. Reads only. */
static bool
fp_selftest_qup(struct vayu_fp_selftest *record)
{
	uint32_t version;

	if (fp_qup_phys == 0) {
		note("selftest: the wrapper is not read (vayu_fp_qup_phys=0 and the SE is not the device tree's "
		    "spi@88c000)\n");
		return false;
	}
	if (fp_qup_page == 0) {
		fp_qup_page = ml_io_map((vm_offset_t)fp_qup_phys, FP_QUP_SIZE);
		if (fp_qup_page == 0) {
			note("selftest: the wrapper at 0x%08llx cannot be mapped\n", (unsigned long long)fp_qup_phys);
			return false;
		}
	}
	version = *(volatile uint32_t *)(fp_qup_page + FP_QUPV3_HW_VER);
	record->qup_phys = fp_qup_phys;
	record->qup_hw_ver = version;
	note("selftest: wrapper 0 (geniqup@8c0000) QUPV3_HW_VER 0x%08x\n", version);
	if (version == 0 || version == 0xffffffffu) {
		note("selftest: the wrapper answers 0x%08x: its AHB clock is off, the line bsd/dev/vayu_bt.c:1788-1790 "
		    "prints for wrapper 2 in that case\n", version);
		return false;
	}
	return true;
}

/* One of the two device-tree pins, through the tile the operator named: cfg and io as the loader left them. */
static bool
fp_selftest_pin(struct vayu_fp_selftest *record, bool reset)
{
	vm_offset_t page = reset ? fp_rst_pin : fp_irq_pin;
	uint64_t tile = reset ? fp_rst_tile : fp_irq_tile;
	uint32_t pin = reset ? fp_gpio_reset : fp_gpio_irq;
	uint32_t cfg, io;

	if (page == 0) {
		note("selftest: the %s GPIO %u is not read: its tile base is not named (vayu_fp_%s_tile=, default 0)\n",
		    reset ? "reset" : "interrupt", pin, reset ? "rst" : "irq");
		return false;
	}
	if (reset) {
		record->rst_tile = tile;
	} else {
		record->irq_tile = tile;
	}
	cfg = *(volatile uint32_t *)(page + TLMM_CFG_OFF);
	io = *(volatile uint32_t *)(page + TLMM_IO_OFF);
	if (reset) {
		record->rst_cfg = cfg;
		record->rst_io = io;
	} else {
		record->irq_cfg = cfg;
		record->irq_io = io;
	}
	fp_pin_report(reset ? "selftest reset" : "selftest interrupt", pin, cfg, io);
	return true;
}

/* ---- the tile a device-tree pin is in, read out of the pin (vayu_fp_tile_scan) ---------------------------- */

/*
 * Which of the four windows a pin's block lives in is a fact no source this tree holds states for GPIO 37 and GPIO 120:
 * the device tree names the pins and not the window of each, and no driver's table names them or their neighbours
 * 35-38 and 119-121. The tile is therefore either given (vayu_fp_rst_tile= / vayu_fp_irq_tile=, by number or by the
 * device tree's own name) or read here, and never guessed.
 *
 * The read is the one the self-test's survey makes: cfg and io of that pin's block in each window, one 4K block each,
 * through the page cache so that a window is never mapped twice. A pad the loader configured reads neither as 0 (this
 * window holds no pad at that offset) nor as all ones (nothing answers behind this window), so exactly one configured
 * answer names the pin's own tile; two answers or none mean the tile is not knowable this way, and the pin is then
 * left exactly as it was. Reads only: the only pin write in this file stays the reset pulse (vayu_fp_rst=1, level 2).
 */
static unsigned int
fp_pin_tile_read(uint32_t pin, uint64_t skip, const char *what, uint64_t *found)
{
	unsigned int hits = 0;

	*found = 0;
	for (unsigned int t = 0; t < FP_TILE_COUNT; t++) {
		vm_offset_t page;
		uint32_t cfg, io;
		char label[64];

		if (!fp_tiles[t].surveyed || fp_tiles[t].base == skip) {
			continue;
		}
		if (TLMM_PIN_STRIDE * (uint64_t)pin >= FP_TILE_SIZE) {
			continue;       /* outside the window the device tree gives this tile */
		}
		page = fp_pin_page_cached(fp_tiles[t].base, pin);
		if (page == 0) {
			note("%s: the %s window 0x%08llx cannot be mapped for GPIO %u\n", what, fp_tiles[t].name,
			    (unsigned long long)fp_tiles[t].base, pin);
			continue;
		}
		cfg = *(volatile uint32_t *)(page + TLMM_CFG_OFF);
		io = *(volatile uint32_t *)(page + TLMM_IO_OFF);
		snprintf(label, sizeof(label), "%s %s window", what, fp_tiles[t].name);
		fp_pin_report(label, pin, cfg, io);
		if (cfg != 0 && cfg != FP_PIN_UNREAD) {
			*found = fp_tiles[t].base;
			hits++;
		}
	}
	return hits;
}

/*
 * The pin's tile when the operator did not name one, with the page it was read through, so that the probe keeps that
 * one page instead of mapping the window a second time. 0: the pin is left alone and the line says why.
 */
static uint64_t
fp_pin_tile_scan(uint32_t pin, const char *role, const char *argument, vm_offset_t *page)
{
	uint64_t found = 0;
	unsigned int hits = fp_pin_tile_read(pin, 0, "scan", &found);

	if (hits != 1) {
		note("scan: GPIO %u (%s): %s; vayu_fp_%s_tile= names the window by hand, and until one does the pin is "
		    "left alone\n", pin, role,
		    hits == 0 ? "no window answers for this pin with a configured pad" :
		    "more than one window answers for this pin", argument);
		return 0;
	}
	note("scan: GPIO %u (%s): its tile is %s (0x%08llx), read out of the windows (nothing was written)\n", pin, role,
	    fp_tile_name(found), (unsigned long long)found);
	*page = fp_pin_page_cached(found, pin);
	return found;
}

/*
 * The self-test's survey: the same read, one line per window, and the name of the window that answered -- which is
 * what an operator turns into vayu_fp_rst_tile= / vayu_fp_irq_tile= when vayu_fp_tile_scan is not wanted.
 */
static void
fp_selftest_survey(void)
{
	for (unsigned int p = 0; p < 2; p++) {
		const uint32_t pin = p == 0 ? fp_gpio_reset : fp_gpio_irq;
		const char *role = p == 0 ? "reset" : "interrupt";
		uint64_t found = 0;
		unsigned int hits;

		hits = fp_pin_tile_read(pin, p == 0 ? fp_rst_tile : fp_irq_tile, "selftest", &found);
		if (hits == 1) {
			note("selftest: GPIO %u (%s) is in the %s tile: 0x%08llx is the window that answered with a "
			    "configured pad (vayu_fp_%s_tile=%s or that base)\n", pin, role, fp_tile_name(found),
			    (unsigned long long)found, p == 0 ? "rst" : "irq", fp_tile_name(found));
		} else if (hits > 1) {
			note("selftest: GPIO %u (%s) answers in %u windows with a configured pad: the tile cannot be "
			    "named from this run\n", pin, role, hits);
		} else {
			note("selftest: GPIO %u (%s) reads as an unconfigured pad in every surveyed window\n", pin, role);
		}
	}
}

/* TrustZone: is the generic call available at all? The same question bsd/dev/vayu_pas.c:1668 asks. Read-only. */
static bool
fp_selftest_scm(struct vayu_fp_selftest *record)
{
	uint64_t answer = 0;
	int32_t result;

	result = fp_scm_available(0, &answer);  /* SCM_CALL(6, 1): a question to the secure world, not an action */
	record->scm_result = result;
	record->scm_answer = answer;
	record->scm_calls = fp_scm_calls;
	record->scm_convention = fp_scm_convention != 0 ? 64u : 32u;
	if (result != 0 || answer != 1) {
		note("selftest: TrustZone does not answer IS_CALL_AVAILABLE for SCM_CALL(6, 1) (result %d, answer %#llx): "
		    "the sensor's secure half cannot be reached\n", result, (unsigned long long)answer);
		return false;
	}
	note("selftest: TrustZone answers IS_CALL_AVAILABLE for SCM_CALL(6, 1) with the %s convention\n",
	    fp_scm_convention != 0 ? "64-bit" : "32-bit");
	return true;
}

/*
 * One run, one record, one verdict line. Called by the probe's thread when vayu_fp_selftest=1 and again from
 * VAYU_FP_IOC_SELFTEST while the argument is set. The record is what the IOKit service and userland read, so the
 * single boot that runs it also says which half of the path is missing.
 */
static void
fp_selftest_run(void)
{
	struct vayu_fp_selftest record;
	uint32_t flags = 0;

	memset(&record, 0, sizeof(record));
	record.magic = VAYU_FP_SELFTEST_MAGIC;
	record.version = VAYU_FP_SELFTEST_VERSION;
	record.size = sizeof(record);
	record.se_phys = fp_se_phys;
	record.rst_cfg = FP_PIN_UNREAD;
	record.rst_io = FP_PIN_UNREAD;
	record.irq_cfg = FP_PIN_UNREAD;
	record.irq_io = FP_PIN_UNREAD;
	record.uptime_us = fp_now_us();

	note("selftest: read-only: the SE3's registers, its wrapper's version, the two device-tree pins and TrustZone's "
	    "IS_CALL_AVAILABLE (no register, pin, PMIC or flash write)\n");
	if (fp_selftest_se(&record)) {
		flags |= VAYU_FP_ST_SE;
	}
	if (fp_selftest_qup(&record)) {
		flags |= VAYU_FP_ST_QUP;
	}
	if (fp_selftest_pin(&record, true)) {
		flags |= VAYU_FP_ST_RST_PIN;
	}
	if (fp_selftest_pin(&record, false)) {
		flags |= VAYU_FP_ST_IRQ_PIN;
	}
	fp_selftest_survey();
	flags |= VAYU_FP_ST_TILES;
	if (fp_selftest_scm(&record)) {
		flags |= VAYU_FP_ST_SCM;
	}
	record.flags = flags;

	lck_mtx_lock(fp_lock);
	fp_selftest_record = record;
	lck_mtx_unlock(fp_lock);

	note("selftest: %s, %s, %s, %s, %s\n",
	    (flags & VAYU_FP_ST_SE) != 0 ? "SE3 answers" : "SE3 silent",
	    (flags & VAYU_FP_ST_QUP) != 0 ? "the wrapper answers" : "the wrapper silent",
	    (flags & VAYU_FP_ST_RST_PIN) != 0 ? "the reset pin was read" : "the reset pin was not read",
	    (flags & VAYU_FP_ST_IRQ_PIN) != 0 ? "the interrupt pin was read" : "the interrupt pin was not read",
	    (flags & VAYU_FP_ST_SCM) != 0 ? "TrustZone answers" : "TrustZone is silent");
	fp_event_post(VAYU_FP_EVENT_SELFTEST, flags, NULL, 0);
}

/* For iokit/Kernel/arm/MiniAppleBiometric.cpp and userland: the last run's record (VAYU_FP_IOC_SELFTEST). */
int
vayu_fp_get_selftest(struct vayu_fp_selftest *out)
{
	if (fp_level == 0) {
		return ENXIO;                   /* the hook did not run: there is nothing to say */
	}
	lck_mtx_lock(fp_lock);
	*out = fp_selftest_record;
	lck_mtx_unlock(fp_lock);
	out->run = 0;
	out->magic = VAYU_FP_SELFTEST_MAGIC;
	out->version = VAYU_FP_SELFTEST_VERSION;
	out->size = sizeof(*out);
	return 0;
}

/* ---- the status the IOKit service answers with ------------------------------------------------------------ */

int
vayu_fp_get_status(struct vayu_fp_status *out)
{
	struct vayu_fp_ta_status channel;
	uint32_t flags = 0;

	if (fp_level == 0) {
		return ENXIO;                   /* the hook did not run: there is nothing to say */
	}
	vayu_fp_ta_status_get(&channel);
	lck_mtx_lock(fp_lock);
	memset(out, 0, sizeof(*out));
	out->magic = VAYU_FP_STATUS_MAGIC;
	out->version = VAYU_FP_STATUS_VERSION;
	out->size = sizeof(*out);
	out->level = fp_level;
	out->se_phys = fp_se_phys;
	out->se_protocol = fp_se_protocol;
	out->se_version = fp_se_version;
	out->se_fw_revision = fp_se_fw;
	out->tx_fifo_depth = fp_tx_depth;
	out->tx_fifo_width = fp_tx_width;
	out->rx_fifo_depth = fp_rx_depth;
	out->gpio_reset = fp_gpio_reset;
	out->gpio_irq = fp_gpio_irq;
	out->rst_cfg = fp_rst_cfg;
	out->rst_io = fp_rst_io;
	out->irq_cfg = fp_irq_cfg;
	out->irq_io = fp_irq_io;
	out->xfers = fp_xfers;
	out->scm_calls = fp_scm_calls;
	out->events = (uint32_t)fp_events_posted;
	out->ta_state = fp_ta_state;
	out->ta_segments = fp_ta_image.segments;
	out->ta_size = fp_ta_image.length;
	out->ta_result = (uint32_t)fp_ta_result;
	out->ta_base = fp_ta_placed;
	out->ta_answer = fp_ta_answer;
	out->qsee_ready = channel.ts_ready;
	out->qsee_app = channel.ts_app;
	out->qsee_version = channel.ts_version;
	out->qsee_calls = channel.ts_calls;
	if (fp_se_ready) {
		flags |= VAYU_FP_FLAG_SE_READY;
	}
	if (fp_rst_pin != 0) {
		flags |= VAYU_FP_FLAG_RST_PIN;
	}
	if (fp_irq_pin != 0) {
		flags |= VAYU_FP_FLAG_IRQ_PIN;
	}
	if (fp_level >= 2) {
		flags |= VAYU_FP_FLAG_XFER;
	}
	if (fp_level >= 3) {
		flags |= VAYU_FP_FLAG_TA;
	}
	if (fp_ta_state == VAYU_FP_TA_ST_PLACED) {
		flags |= VAYU_FP_FLAG_TA_LOADED;
	}
	if (fp_irq_poll != 0 && fp_irq_pin != 0) {
		flags |= VAYU_FP_FLAG_IRQ_POLL;
	}
	if (fp_selftest_record.flags != 0) {
		flags |= VAYU_FP_FLAG_SELFTEST;
	}
	if (channel.ts_ready != 0) {
		flags |= VAYU_FP_FLAG_QSEE;
	}
	out->flags = flags;
	lck_mtx_unlock(fp_lock);
	return 0;
}

/* ---- /dev/vayu-fp ---------------------------------------------------------------------------------------- */

static int
fp_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

/*
 * One event per call, oldest first. With no event queued this waits -- on vayu_fp_wait= ms when it was given, else
 * until an event or a signal arrives -- which is what a daemon that has nothing to do until the sensor is touched
 * needs. O_NONBLOCK answers EAGAIN instead, and select()/poll() see the same queue through fp_select().
 */
static int
fp_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	struct vayu_fp_event event;
	struct timespec limit;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(event)) {
		return EINVAL;
	}
	lck_mtx_lock(fp_lock);
	while (fp_event_count == 0) {
		if ((ioflag & IO_NDELAY) != 0) {
			lck_mtx_unlock(fp_lock);
			return EAGAIN;
		}
		if (fp_wait_ms != 0) {
			limit.tv_sec = fp_wait_ms / 1000;
			limit.tv_nsec = (long)(fp_wait_ms % 1000) * 1000000L;
			error = msleep(&fp_event_count, fp_lock, PRIBIO | PCATCH, "vayu-fp-read", &limit);
		} else {
			error = msleep(&fp_event_count, fp_lock, PRIBIO | PCATCH, "vayu-fp-read", NULL);
		}
		if (error != 0) {
			lck_mtx_unlock(fp_lock);
			return error == EWOULDBLOCK ? EAGAIN : error;
		}
	}
	event = fp_event[fp_event_head];
	fp_event_head = (fp_event_head + 1) % (uint32_t)(sizeof(fp_event) / sizeof(fp_event[0]));
	fp_event_count--;
	lck_mtx_unlock(fp_lock);
	return uiomove((caddr_t)&event, (int)sizeof(event), uio);
}

static int
fp_select(__unused dev_t dev, int which, void *wql, struct proc *p)
{
	int ready;

	if ((which & FREAD) == 0) {
		return 0;
	}
	lck_mtx_lock(fp_lock);
	ready = fp_event_count != 0;
	if (ready) {
		lck_mtx_unlock(fp_lock);
		return 1;
	}
	selrecord(p, &fp_sel, wql);
	lck_mtx_unlock(fp_lock);
	return 0;
}

/*
 * d_ioctl's `data' is the kernel's own copy of the caller's argument (bsd/kern/sys_generic.c copies the bytes in
 * before the call and back after it), so the structures are read and written in place; only the buffers a structure
 * points at are user memory, and those go through copyin()/copyout().
 */
static int
fp_ioctl_status(caddr_t data)
{
	return vayu_fp_get_status((struct vayu_fp_status *)data);
}

/*
 * The self-test's record, and on request another run of it. `run` is the caller's; the run itself is switched on by
 * vayu_fp_selftest=1, so without that argument the ioctl answers ENOENT rather than reading the sensor's registers
 * behind the operator's back.
 */
static int
fp_ioctl_selftest(caddr_t data)
{
	struct vayu_fp_selftest *selftest = (struct vayu_fp_selftest *)data;

	if (fp_level < 1) {
		return ENXIO;
	}
	if (selftest->run != 0) {
		if (fp_selftest == 0) {
			return ENOENT;
		}
		fp_selftest_run();
	}
	return vayu_fp_get_selftest(selftest);
}

static int
fp_ioctl_xfer(caddr_t data)
{
	struct vayu_fp_xfer *xfer = (struct vayu_fp_xfer *)data;
	uint8_t *tx = NULL, *rx = NULL;
	uint64_t elapsed = 0;
	int error;

	if (fp_level < 2 || !fp_se_ready) {
		return ENXIO;
	}
	if (xfer->length == 0 || xfer->length > VAYU_FP_XFER_MAX || xfer->tx_addr == 0) {
		return EINVAL;
	}
	tx = kalloc_data(xfer->length, Z_WAITOK);
	rx = kalloc_data(xfer->length, Z_WAITOK | Z_ZERO);
	if (tx == NULL || rx == NULL) {
		if (tx != NULL) {
			kfree_data(tx, xfer->length);
		}
		if (rx != NULL) {
			kfree_data(rx, xfer->length);
		}
		return ENOMEM;
	}
	error = copyin(xfer->tx_addr, tx, xfer->length);
	if (error == 0) {
		fp_reset_pulse();
		error = fp_transfer(tx, xfer->rx_addr != 0 ? rx : NULL, xfer->length, &elapsed);
		lck_mtx_lock(fp_lock);
		if (error == 0) {
			fp_xfers++;
		}
		lck_mtx_unlock(fp_lock);
		note("ioctl XFER: %u bytes in %llu us: %s\n", xfer->length, (unsigned long long)elapsed,
		    error == 0 ? "ok" : "failed");
		fp_event_post(VAYU_FP_EVENT_XFER, (uint32_t)error,
		    error == 0 && xfer->rx_addr != 0 ? rx : NULL,
		    error == 0 && xfer->rx_addr != 0 ? (xfer->length < 8 ? xfer->length : 8) : 0);
		if (error == 0 && xfer->rx_addr != 0) {
			error = copyout(rx, xfer->rx_addr, xfer->length);
		}
	}
	kfree_data(tx, xfer->length);
	kfree_data(rx, xfer->length);
	return error;
}

/* ---- the capture: the sensor's own read frame through the SE ----------------------------------------------- */

/*
 * One read of the sensor: 0xf1, the register's address, `dummy` clocks, then `capacity` bytes -- the frame
 * bsd/dev/hakios.goodix.c:608-631 sends to the touch panel's block and the one the vendor's gf_spi.c:593-626 sends
 * for this sensor. What the bytes mean is the trusted app's business, so they are handed out unchanged. The reset
 * pulse happens only with vayu_fp_rst=1 (fp_reset_pulse() is the gate itself) and the SE's own lock keeps a second
 * caller out of the engine.
 */
static int
fp_read_sensor(uint32_t address, uint32_t dummy, uint8_t *rx, uint32_t capacity, uint64_t *elapsed_us)
{
	uint8_t *tx, *frame;
	uint32_t header = 1u + FP_READ_ADDR_BYTES + dummy, total;
	int error;

	if (capacity == 0 || capacity > VAYU_FP_CAPTURE_MAX || dummy > VAYU_FP_CAPTURE_DUMMY) {
		return EINVAL;
	}
	total = header + capacity;
	if (total > SPI_TRANS_LEN_MSK) {
		return EINVAL;
	}
	lck_mtx_lock(fp_lock);
	if (fp_level < 2 || !fp_se_ready) {
		lck_mtx_unlock(fp_lock);
		return ENXIO;
	}
	lck_mtx_unlock(fp_lock);
	tx = kalloc_data(total, Z_WAITOK | Z_ZERO);
	frame = kalloc_data(total, Z_WAITOK | Z_ZERO);
	if (tx == NULL || frame == NULL) {
		if (tx != NULL) {
			kfree_data(tx, total);
		}
		if (frame != NULL) {
			kfree_data(frame, total);
		}
		return ENOMEM;
	}
	tx[0] = FP_READ_CMD;
	tx[1] = (uint8_t)(address >> 8);
	tx[2] = (uint8_t)(address & 0xffu);
	for (uint32_t i = 0; i < dummy; i++) {
		tx[1u + FP_READ_ADDR_BYTES + i] = 0xffu;
	}
	fp_reset_pulse();
	error = fp_transfer(tx, frame, total, elapsed_us);
	if (error == 0) {
		/* F46-03: reject all-0x00 / all-0xFF dead-bus SPI capture */
		if (fp_f46_cfg.f45_enabled && vayu_fp_f46_buf_is_bus_garbage(frame + header, capacity)) {
			note("capture: rejecting dead-bus all-0x00/0xFF SPI frame (%u B)\n", capacity);
			error = EIO;
		} else {
			memcpy(rx, frame + header, capacity);
			lck_mtx_lock(fp_lock);
			fp_xfers++;
			lck_mtx_unlock(fp_lock);
		}
	}
	kfree_data(tx, total);
	kfree_data(frame, total);
	return error;
}

/* The same read for iokit/Kernel/arm/MiniAppleBiometric.cpp, into memory of its own. */
int
vayu_fp_capture(uint32_t address, uint32_t dummy, void *buffer, uint32_t capacity, uint32_t *got,
    uint32_t *elapsed_us)
{
	uint64_t elapsed = 0;
	int error;

	if (got != NULL) {
		*got = 0;
	}
	if (elapsed_us != NULL) {
		*elapsed_us = 0;
	}
	if (buffer == NULL) {
		return EINVAL;
	}
	error = fp_read_sensor(address, dummy, (uint8_t *)buffer, capacity, &elapsed);
	if (elapsed_us != NULL) {
		*elapsed_us = (uint32_t)elapsed;
	}
	if (error == 0 && got != NULL) {
		*got = capacity;
	}
	return error;
}

static int
fp_ioctl_capture(caddr_t data)
{
	struct vayu_fp_capture *capture = (struct vayu_fp_capture *)data;
	uint8_t *buffer;
	uint64_t elapsed = 0;
	uint32_t dummy;
	int error;

	capture->got = 0;
	capture->elapsed_us = 0;
	capture->result = 0;
	if (capture->addr == 0 || capture->length == 0 || capture->length > VAYU_FP_CAPTURE_MAX ||
	    capture->dummy > VAYU_FP_CAPTURE_DUMMY) {
		capture->result = EINVAL;
		return EINVAL;
	}
	dummy = capture->dummy != 0 ? capture->dummy : fp_dummy;
	buffer = kalloc_data(capture->length, Z_WAITOK | Z_ZERO);
	if (buffer == NULL) {
		capture->result = ENOMEM;
		return ENOMEM;
	}
	error = fp_read_sensor(capture->address, dummy, buffer, capture->length, &elapsed);
	capture->result = error;
	capture->elapsed_us = (uint32_t)elapsed;
	if (error == 0) {
		error = copyout(buffer, capture->addr, capture->length);
		if (error == 0) {
			capture->got = capture->length;
		}
	}
	kfree_data(buffer, capture->length);
	note("ioctl CAPTURE: %u bytes from register %#06x (%u dummy clocks) in %u us: %s\n", capture->length,
	    capture->address, dummy, capture->elapsed_us, capture->result == 0 ? "ok" : "failed");
	return error;
}

/*
 * One command to the trusted app (bsd/dev/vayu_fp_ta.c), with the payload copied in from the caller and the answer
 * copied back out. The dispatch code is the caller's, or vayu_fp_qsee_code=; a code of 0 is refused, because the
 * app's command table is not in this tree and a guessed number aimed at the secure world is not sent.
 */
static int
fp_ioctl_qsee(caddr_t data)
{
	struct vayu_fp_qsee *qsee = (struct vayu_fp_qsee *)data;
	struct vayu_fp_ta_status channel;
	uint8_t *payload = NULL, *answer = NULL;
	uint32_t code, got = 0, status = 0;
	int error;

	vayu_fp_ta_status_get(&channel);
	qsee->answer = 0;
	qsee->status = 0;
	qsee->result = 0;
	qsee->app = channel.ts_app;
	qsee->version = channel.ts_version;
	if (fp_level < 3) {
		qsee->result = ENXIO;
		return ENXIO;
	}
	if (!vayu_fp_ta_ready()) {
		qsee->result = ENOTCONN;
		return ENOTCONN;
	}
	if (qsee->request > VAYU_FP_QSEE_PAYLOAD_MAX || qsee->capacity > VAYU_FP_QSEE_PAYLOAD_MAX ||
	    (qsee->request != 0 && qsee->payload_addr == 0)) {
		qsee->result = EINVAL;
		return EINVAL;
	}
	code = qsee->code != 0 ? qsee->code : vayu_fp_ta_code();
	if (code == 0) {
		note("QSEE: no dispatch code: none was given, and vayu_fp_qsee_code= is 0\n");
		qsee->result = EINVAL;
		return EINVAL;
	}
	if (qsee->request != 0) {
		payload = kalloc_data(qsee->request, Z_WAITOK | Z_ZERO);
		if (payload == NULL) {
			qsee->result = ENOMEM;
			return ENOMEM;
		}
		error = copyin(qsee->payload_addr, payload, qsee->request);
		if (error != 0) {
			qsee->result = error;
			kfree_data(payload, qsee->request);
			return error;
		}
	}
	if (qsee->capacity != 0) {
		answer = kalloc_data(qsee->capacity, Z_WAITOK | Z_ZERO);
		if (answer == NULL) {
			if (payload != NULL) {
				kfree_data(payload, qsee->request);
			}
			qsee->result = ENOMEM;
			return ENOMEM;
		}
	}
	error = vayu_fp_ta_send(code, payload, qsee->request, answer, qsee->capacity, &got, &status);
	qsee->result = error;
	qsee->status = status;
	if (error == 0 && got != 0) {
		if (qsee->answer_addr == 0) {
			error = EINVAL;
			qsee->result = error;
			got = 0;
		} else {
			error = copyout(answer, qsee->answer_addr, got);
			if (error != 0) {
				qsee->result = error;
				got = 0;
			}
		}
	}
	qsee->answer = got;
	if (payload != NULL) {
		kfree_data(payload, qsee->request);
	}
	if (answer != NULL) {
		kfree_data(answer, qsee->capacity);
	}
	return error;
}

static int
fp_ioctl_ta(caddr_t data)
{
	struct vayu_fp_ta *ta = (struct vayu_fp_ta *)data;
	uint64_t fn = ta->fn, arg[4], answer = 0;
	uint32_t args_word = ta->args_word, send = ta->send;
	int error = 0;

	if (fp_level < 3) {
		return ENXIO;
	}
	for (int i = 0; i < 4; i++) {
		arg[i] = ta->arg[i];
	}

	switch (ta->op) {
	case VAYU_FP_TA_LOAD: {
		uint64_t placed = 0;
		uint32_t length = 0;

		if (!fp_image_read(fp_ta_name)) {
			error = ENOENT;
			break;
		}
		error = fp_image_place(ta->base != 0 ? ta->base : fp_ta_base, &placed, &length);
		break;
	}
	case VAYU_FP_TA_FORGET:
		fp_image_forget();
		fp_ta_placed = 0;
		fp_ta_state = VAYU_FP_TA_ST_NONE;
		break;
	case VAYU_FP_TA_SEND:
		if (fn == 0) {
			fn = fp_scm_fn;
			if (args_word == 0) {
				args_word = fp_ta_args;
			}
			if (send == 0) {
				send = fp_scm_send_arg;
			}
			for (int i = 0; i < 4; i++) {
				arg[i] = arg[i] != 0 ? arg[i] : fp_scm_arg[i];
			}
		}
		if (send == 0) {
			/* a question, not a call: nothing is sent with a word nobody asked for */
			ta->result = fp_scm_available(fn, &answer);
			error = ta->result == 0 && answer == 1 ? 0 : EIO;
		} else {
			/* a call without a word of its own is the generic availability question, never an invented one */
			ta->result = fn != 0 ? fp_scm_send(fn, args_word, arg, &answer) : fp_scm_available(0, &answer);
			error = ta->result == 0 ? 0 : EIO;
		}
		fp_ta_result = ta->result;
		fp_ta_answer = answer;
		break;
	case VAYU_FP_TA_INFO:
		break;
	default:
		error = EINVAL;
		break;
	}

	ta->state = fp_ta_state;
	ta->segments = fp_ta_image.segments;
	ta->length = fp_ta_image.length;
	ta->base = fp_ta_placed;
	ta->result = fp_ta_result;
	ta->answer = fp_ta_answer;
	return error;
}

static int
fp_ioctl_scm(caddr_t data)
{
	struct vayu_fp_scm *scm = (struct vayu_fp_scm *)data;
	uint64_t answer = 0;

	if (fp_level < 3) {
		return ENXIO;
	}
	if (scm->fn == 0 || scm->send == 0) {
		/* only what is available: no call goes out with a word nobody named */
		scm->result = fp_scm_available(scm->fn, &answer);
		scm->answer = answer;
		return scm->result == 0 && answer == 1 ? 0 : EIO;
	}
	scm->answer = 0;
	scm->result = fp_scm_send(scm->fn, scm->args_word, scm->arg, &scm->answer);
	return scm->result == 0 ? 0 : EIO;
}

/* The probe's text, copied out under the lock that serializes the appends of note(). */
static int
fp_ioctl_report(caddr_t data)
{
	struct vayu_fp_report *report = (struct vayu_fp_report *)data;
	uint32_t got;
	int error;

	report->got = 0;
	if (report->addr == 0 || report->len == 0) {
		return EINVAL;
	}
	/* the length under the lock; the text itself is only ever appended to, so [0, got) does not move */
	lck_mtx_lock(fp_report_lock);
	got = (uint32_t)fp_report_len;
	lck_mtx_unlock(fp_report_lock);
	if (report->len < got) {
		got = report->len;
	}
	error = copyout(fp_report, report->addr, got);
	report->got = error == 0 ? got : 0;
	return error;
}

/*
 * VAYU_FP_TA_IOC_BIO_INFO: whether the scanner may be asked at all. The trustlet's half of the record
 * comes from bsd/dev/vayu_fp_ta.c; the sensor's half is this file's, exactly as the 8796 line filled
 * the same record from fp.chip (its fp_bio_info(), bsd/dev/vayu_fp.c:2001-2065). The sensor's id word
 * stays 0 here: this tree never reads the part (the trustlet configures it), so nothing is claimed
 * about a register that was not read.
 */
static int
fp_ioctl_bio_info(caddr_t data)
{
	struct vayu_fp_ta_bio_info *info = (struct vayu_fp_ta_bio_info *)(void *)data;
	int error;

	error = vayu_fp_ta_bio_info(info);
	if (error != 0) {
		return error;
	}
	lck_mtx_lock(fp_lock);
	if (fp_se_ready) {
		info->bi_ready = 1;
		info->bi_flags |= VAYU_FP_TA_F_READY;
	}
	if (fp_irq_pin != 0) {
		info->bi_flags |= VAYU_FP_TA_F_DETECT;
	}
	info->bi_enrolled = 0;          /* the trustlet's own list is VAYU_FP_TA_GF_ENUMERATE's */
	info->bi_chip_id = 0;           /* the part's id is the trustlet's to read, not this file's */
	lck_mtx_unlock(fp_lock);
	return 0;
}

static int
fp_ioctl_common(u_long cmd, caddr_t data)
{
	uint32_t wait;

	switch (cmd) {
	case VAYU_FP_IOC_WAIT:
		wait = *(uint32_t *)data;
		if (wait > 600000u) {
			return EINVAL;
		}
		lck_mtx_lock(fp_lock);
		fp_wait_ms = wait;
		lck_mtx_unlock(fp_lock);
		return 0;
	case VAYU_FP_IOC_RESET:
		if (fp_level < 2) {
			return ENXIO;
		}
		if (fp_rst == 0) {
			return ENXIO;           /* the reset pin is written only with vayu_fp_rst=1 */
		}
		if (!fp_se_ready) {
			return ENODEV;
		}
		fp_reset_pulse();
		return 0;
	default:
		return ENOTTY;
	}
}

/* F46-03: full 'P'-group 120-byte struct vayu_fp_info biometric ioctl face */

static bool
fp_bio_opened(uint32_t magic, uint32_t version, const char *what)
{
	if (magic != VAYU_FP_MAGIC || version != VAYU_FP_VERSION) {
		note("bio(%s): magic %#x version %u != (%#x, %u)\n", what, magic, version,
		    VAYU_FP_MAGIC, VAYU_FP_VERSION);
		return false;
	}
	return true;
}

static bool
fp_bio_ta_ensure(void)
{
	struct vayu_fp_ta_state st;

	if (vayu_fp_ta_ready()) {
		return true;
	}
	if (!fp_f46_cfg.bio_ta_enabled || fp_level < 2u) {
		return false;
	}
	if (fp_bio_ta_tried) {
		return vayu_fp_ta_ready();
	}
	lck_mtx_lock(fp_bio_cmd_lock);
	if (!vayu_fp_ta_ready() && !fp_bio_ta_tried) {
		fp_bio_ta_tried = true;
		memset(&st, 0, sizeof(st));
		int err = vayu_fp_ta_stage(&st);
		note("bio: vayu_fp_bio_ta=1 lazy stage -> err=%d ready=%u app=%#x note=%s\n",
		    err, st.ts_ready, st.ts_app_id, st.ts_note);
	}
	lck_mtx_unlock(fp_bio_cmd_lock);
	return vayu_fp_ta_ready();
}

static int
fp_bio_irq_level(void)
{
	return fp_irq_pin != 0 &&
	    (*(volatile uint32_t *)(fp_irq_pin + TLMM_IO_OFF) & TLMM_IO_IN) != 0;
}

static bool
fp_bio_wait_irq_low(uint32_t timeout_ms)
{
	uint64_t deadline;

	if (fp_irq_pin == 0) {
		return false;
	}
	deadline = fp_now_us() + (uint64_t)(timeout_ms != 0 ? timeout_ms : 400u) * 1000ULL;
	for (;;) {
		if (fp_gf_cancel_req != 0) {
			return false;
		}
		if (fp_bio_irq_level() == 0) {
			return true;
		}
		if (fp_now_us() >= deadline) {
			return false;
		}
		delay_for_interval(2000u, NSEC_PER_USEC);
	}
}

static bool
fp_bio_wait_irq_rising(uint32_t timeout_ms, bool allow_high)
{
	uint64_t deadline;
	int prev;

	if (fp_irq_pin == 0) {
		return false;
	}
	deadline = fp_now_us() + (uint64_t)(timeout_ms != 0 ? timeout_ms : 4000u) * 1000ULL;
	prev = fp_bio_irq_level();
	if (allow_high && prev != 0) {
		return true;
	}
	for (;;) {
		int lvl;

		if (fp_gf_cancel_req != 0) {
			return false;
		}
		lvl = fp_bio_irq_level();
		if (lvl != 0 && prev == 0) {
			return true;
		}
		prev = lvl;
		if (fp_now_us() >= deadline) {
			return false;
		}
		delay_for_interval(2000u, NSEC_PER_USEC);
	}
}

static void
fp_bio_auth_release(int pid)
{
	if (pid == 0) {
		return;
	}
	lck_mtx_lock(fp_lock);
	if (fp_auth_owner == pid) {
		fp_auth_owner = 0;
	}
	lck_mtx_unlock(fp_lock);
}

static int
fp_bio_p_info(struct vayu_fp_info *info)
{
	struct vayu_fp_ta_state ta;
	struct vayu_fp_f46_info_inputs in;

	if (!fp_bio_opened(info->magic, info->version, "info")) {
		return EINVAL;
	}
	(void)fp_bio_ta_ensure();
	memset(&ta, 0, sizeof(ta));
	vayu_fp_ta_state_get(&ta);

	memset(&in, 0, sizeof(in));
	lck_mtx_lock(fp_lock);
	in.level = fp_level;
	in.se_ready = fp_se_ready;
	in.tz_only = fp_f46_cfg.tz_only;
	in.irq_pin_mapped = (fp_irq_pin != 0);
	in.irq_poll_active = (fp_irq_poll != 0 && fp_irq_pin != 0);
	in.ta_ready = (ta.ts_ready != 0);
	in.gf_real_enabled = vayu_fp_ta_gf_real_enabled();
	in.gf_sensor_ready = vayu_fp_ta_gf_sensor_ready();
	in.enrolled = fp_bio_enrolled;
	in.transfers = fp_xfers;
	in.faults = fp_bio_faults;
	in.chip_id = 0;
	in.ta_version = ta.ts_version;
	lck_mtx_unlock(fp_lock);

	vayu_fp_f46_bio_info_fill(&in, info);
	snprintf(info->detail, sizeof(info->detail), "i27 ta=%s app=%#x irq=%d f45=%d",
	    ta.ts_ready != 0 ? "up" : "down", ta.ts_app_id,
	    in.irq_pin_mapped ? 1 : 0, fp_f46_cfg.f45_enabled ? 1 : 0);
	return 0;
}

static int
fp_bio_p_ids(struct vayu_fp_ids *ids)
{
	uint32_t fids[VAYU_FP_MAX_FINGERS];
	uint32_t cnt = 0;
	int32_t ta_rc = -1;
	int error;

	if (!fp_bio_opened(ids->magic, ids->version, "ids")) {
		return EINVAL;
	}
	if (!fp_bio_ta_ensure() || !vayu_fp_ta_gf_real_enabled()) {
		return ENOTCONN;
	}
	memset(fids, 0, sizeof(fids));
	error = vayu_fp_ta_gf_enumerate(fids, VAYU_FP_MAX_FINGERS, &cnt, &ta_rc);
	if (error != 0) {
		note("bio(ids): enumerate err=%d ta_rc=%d\n", error, ta_rc);
		return error;
	}
	ids->magic = VAYU_FP_MAGIC;
	ids->version = VAYU_FP_VERSION;
	ids->count = cnt > VAYU_FP_MAX_FINGERS ? VAYU_FP_MAX_FINGERS : cnt;
	lck_mtx_lock(fp_lock);
	fp_bio_enrolled = ids->count;
	lck_mtx_unlock(fp_lock);
	for (uint32_t i = 0; i < ids->count; i++) {
		ids->fingers[i].finger_id = fids[i];
		ids->fingers[i].flags = VAYU_FP_ID_ENROLLED;
		ids->fingers[i].created = 0;
		ids->fingers[i].name[0] = 0;
	}
	return 0;
}

static int
fp_bio_p_enroll(struct vayu_fp_enroll *enroll, int pid)
{
	int32_t ta_rc = -1;
	uint32_t wanted;
	int error;

	if (!fp_bio_opened(enroll->magic, enroll->version, "enroll")) {
		return EINVAL;
	}
	if (!fp_bio_ta_ensure() || !vayu_fp_ta_gf_real_enabled()) {
		enroll->result = -ENOTCONN;
		return ENOTCONN;
	}
	lck_mtx_lock(fp_lock);
	if (fp_bio_owner != 0 && fp_bio_owner != pid) {
		lck_mtx_unlock(fp_lock);
		enroll->result = -EBUSY;
		return EBUSY;
	}
	if (enroll->action == VAYU_FP_ENROLL_START) {
		fp_bio_owner = pid;
	}
	lck_mtx_unlock(fp_lock);

	enroll->magic = VAYU_FP_MAGIC;
	enroll->version = VAYU_FP_VERSION;
	wanted = enroll->samples_wanted;

	if (enroll->action == VAYU_FP_ENROLL_START) {
		fp_gf_cancel_req = 0;
		fp_gf_enroll_fid = 0;
		fp_gf_enroll_done = 0;
		error = vayu_fp_ta_gf_enroll_start(0, &ta_rc);
		if (error != 0) {
			enroll->result = -error;
			lck_mtx_lock(fp_lock);
			fp_bio_owner = 0;
			lck_mtx_unlock(fp_lock);
			return error;
		}
		enroll->finger_id = 0;
		enroll->samples_done = 0;
		enroll->result = 0;
		return 0;
	}

	if (enroll->action == VAYU_FP_ENROLL_STEP) {
		uint64_t end_us = fp_now_us() + 4500000ULL;
		struct vayu_fp_f46_irq_sm irq_sm;
		bool allow_high = true;

		if (fp_irq_pin == 0) {
			enroll->result = -ENXIO;
			return ENXIO;
		}
		vayu_fp_f46_irq_init(&irq_sm, fp_f46_cfg.lift_low_samples,
		    fp_f46_cfg.edge_high_samples, fp_f46_cfg.max_pre_drains, 5u);
		while (fp_now_us() < end_us) {
			if (fp_gf_cancel_req != 0) {
				enroll->result = -ECANCELED;
				return ECANCELED;
			}
			if (fp_f46_cfg.f45_enabled) {
				enum vayu_fp_f46_irq_action act = vayu_fp_f46_irq_sample(&irq_sm, fp_bio_irq_level());
				if (act == VAYU_FP_F46_ACT_NONE) {
					delay_for_interval(2000u, NSEC_PER_USEC);
					continue;
				}
				if (act == VAYU_FP_F46_ACT_DRAIN) {
					uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
					int32_t d_rc = 0;
					(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
					delay_for_interval(10, NSEC_PER_MSEC);
					continue;
				}
				if (act == VAYU_FP_F46_ACT_FAULT_BACKOFF) {
					enroll->result = -EAGAIN;
					return EAGAIN;
				}
			} else {
				uint32_t rem_ms = (uint32_t)((end_us - fp_now_us()) / 1000ULL);
				if (rem_ms == 0) {
					break;
				}
				bool fired = fp_bio_wait_irq_rising(rem_ms > 1000u ? 1000u : rem_ms, allow_high);
				allow_high = false;
				if (!fired) {
					continue;
				}
			}
			uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
			error = vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &ta_rc);
			if (error != 0 || ta_rc != 0 || (irq_type & VAYU_FP_F46_GF_IRQ_IMAGE) == 0u ||
			    irq_type == 0xffffffffu || fid == 0xffffffffu) {
				vayu_fp_f46_irq_require_lift(&irq_sm);
				delay_for_interval(50, NSEC_PER_MSEC);
				continue;
			}
			if (!vayu_fp_f46_finger_id_valid(fid) && fp_gf_enroll_fid == 0) {
				vayu_fp_f46_irq_require_lift(&irq_sm);
				delay_for_interval(80, NSEC_PER_MSEC);
				continue;
			}
			if (vayu_fp_f46_finger_id_valid(fid)) {
				fp_gf_enroll_fid = fid;
			}
			if (wanted != 0 && rem <= wanted) {
				fp_gf_enroll_done = wanted - rem;
				enroll->samples_wanted = wanted;
			} else {
				fp_gf_enroll_done++;
				enroll->samples_wanted = fp_gf_enroll_done + rem;
			}
			enroll->finger_id = fp_gf_enroll_fid;
			enroll->samples_done = fp_gf_enroll_done;
			enroll->result = 0;
			return 0;
		}
		enroll->result = -EAGAIN;
		return EAGAIN;
	}

	if (enroll->action == VAYU_FP_ENROLL_FINISH) {
		uint32_t fid = enroll->finger_id != 0 ? enroll->finger_id : fp_gf_enroll_fid;
		memset(enroll->token, 0, sizeof(enroll->token));
		error = vayu_fp_ta_gf_enroll_save(0, fid, enroll->token, &ta_rc);
		enroll->finger_id = fid;
		enroll->result = error != 0 ? -error : 0;
		lck_mtx_lock(fp_lock);
		fp_bio_owner = 0;
		if (error == 0 && fp_bio_enrolled < VAYU_FP_MAX_FINGERS) {
			fp_bio_enrolled++;
		}
		lck_mtx_unlock(fp_lock);
		return error;
	}

	fp_gf_cancel_req = 1;
	(void)vayu_fp_ta_gf_cancel(&ta_rc);
	lck_mtx_lock(fp_lock);
	fp_bio_owner = 0;
	lck_mtx_unlock(fp_lock);
	enroll->result = 0;
	return 0;
}

static int
fp_bio_p_auth(struct vayu_fp_auth *auth, int pid)
{
	int32_t ta_rc = -1;
	uint32_t wait_ms;
	uint64_t op_id;
	int error;

	if (!fp_bio_opened(auth->magic, auth->version, "auth")) {
		return EINVAL;
	}
	auth->magic = VAYU_FP_MAGIC;
	auth->version = VAYU_FP_VERSION;
	auth->finger_id = 0;

	if (!fp_bio_ta_ensure() || !vayu_fp_ta_gf_real_enabled()) {
		auth->result = -ENOTCONN;
		return ENOTCONN;
	}
	if (fp_irq_pin == 0) {
		auth->result = -ENXIO;
		return ENXIO;
	}

	lck_mtx_lock(fp_lock);
	if (fp_bio_owner != 0 || (fp_auth_owner != 0 && fp_auth_owner != pid)) {
		lck_mtx_unlock(fp_lock);
		auth->result = -EBUSY;
		return EBUSY;
	}
	fp_auth_owner = pid;
	op_id = ++fp_gf_op_id;
	lck_mtx_unlock(fp_lock);

	wait_ms = auth->timeout_ms != 0 ? auth->timeout_ms : 5000u;
	fp_gf_cancel_req = 0;
	auth->result = -EAGAIN;

	if (fp_f46_cfg.f45_enabled) {
		struct vayu_fp_f46_irq_sm irq_sm;
		uint64_t end_us = fp_now_us() + (uint64_t)wait_ms * 1000ULL;
		bool clean_idle_seen = false;

		if (!fp_f46_fdt_inited) {
			vayu_fp_f46_fdt_init(&fp_f46_fdt);
			fp_f46_fdt_inited = true;
		}
		vayu_fp_f46_irq_init(&irq_sm, fp_f46_cfg.lift_low_samples,
		    fp_f46_cfg.edge_high_samples, fp_f46_cfg.max_pre_drains, 5u);

		/* Mandatory lift / clean-air idle settle before arming AUTH_START */
		{
			uint64_t lift_deadline = fp_now_us() + 400000ULL;
			while (fp_now_us() < lift_deadline && irq_sm.state != VAYU_FP_F46_IRQ_ARMED) {
				if (fp_gf_cancel_req != 0) {
					auth->result = -ECANCELED;
					fp_bio_auth_release(pid);
					return 0;
				}
				enum vayu_fp_f46_irq_action act = vayu_fp_f46_irq_sample(&irq_sm, fp_bio_irq_level());
				if (act == VAYU_FP_F46_ACT_DRAIN) {
					uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
					int32_t d_rc = 0;
					(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
					(void)vayu_fp_ta_gf_cancel(NULL);
				} else if (act == VAYU_FP_F46_ACT_FAULT_BACKOFF) {
					note("auth(f46/f45): GPIO %u stuck HIGH on idle air -> FDT recal/backoff (0 phantom ENOENT)\n",
					    fp_gpio_irq);
					if (fp_f46_cfg.fdt_auto_recal) {
						(void)vayu_fp_ta_gf_recal_fdt(NULL);
						vayu_fp_f46_fdt_note_recalibrated(&fp_f46_fdt);
					}
					auth->result = -EAGAIN;
					fp_bio_auth_release(pid);
					return 0;
				}
				delay_for_interval(10, NSEC_PER_MSEC);
			}
			if (irq_sm.state == VAYU_FP_F46_IRQ_ARMED) {
				clean_idle_seen = true;
				vayu_fp_f46_fdt_note_clean_idle(&fp_f46_fdt);
			}
		}

		error = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);
		if (error != 0) {
			auth->result = -error;
			fp_bio_auth_release(pid);
			return error;
		}

		while (fp_now_us() < end_us) {
			if (fp_gf_cancel_req != 0) {
				auth->result = -ECANCELED;
				break;
			}
			enum vayu_fp_f46_irq_action act = vayu_fp_f46_irq_sample(&irq_sm, fp_bio_irq_level());
			if (act == VAYU_FP_F46_ACT_NONE) {
				delay_for_interval(2000u, NSEC_PER_USEC);
				continue;
			}
			if (act == VAYU_FP_F46_ACT_FAULT_BACKOFF) {
				if (fp_f46_cfg.fdt_auto_recal) {
					(void)vayu_fp_ta_gf_recal_fdt(NULL);
					vayu_fp_f46_fdt_note_recalibrated(&fp_f46_fdt);
				}
				auth->result = -EAGAIN;
				break;
			}
			if (act == VAYU_FP_F46_ACT_DRAIN) {
				uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
				int32_t d_rc = 0;
				(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
				delay_for_interval(10, NSEC_PER_MSEC);
				continue;
			}
			/* Genuine 2-sample debounced rising edge */
			uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
			int gerr = vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &ta_rc);
			if (gerr != 0 || irq_type == 0xffffffffu || fid == 0xffffffffu) {
				lck_mtx_lock(fp_lock);
				fp_bio_faults++;
				lck_mtx_unlock(fp_lock);
				vayu_fp_f46_irq_require_lift(&irq_sm);
				delay_for_interval(15, NSEC_PER_MSEC);
				continue;
			}
			if ((irq_type & VAYU_FP_F46_GF_IRQ_IMAGE) == 0u) {
				vayu_fp_f46_irq_require_lift(&irq_sm);
				continue;
			}
			if (ta_rc == 0 && vayu_fp_f46_finger_id_valid(fid)) {
				note("auth(f46/f45): REAL MATCH fid=%u grp=%u!\n", fid, grp);
				vayu_fp_f46_fdt_note_clean_idle(&fp_f46_fdt);
				auth->finger_id = fid;
				auth->result = 0;
				(void)vayu_fp_ta_gf_cancel(NULL);
				(void)fp_bio_wait_irq_low(400);
				fp_bio_auth_release(pid);
				return 0;
			}
			if (ta_rc == VAYU_FP_F46_GF_ERR_NOT_MATCH) {
				bool accept = vayu_fp_f46_fdt_accept_mismatch(&fp_f46_fdt,
				    fp_now_us(), clean_idle_seen, 0u);
				clean_idle_seen = false;
				if (!accept && fp_f46_cfg.fdt_auto_recal) {
					note("auth(f46/f45): air-drift FDT storm -> recalibrating (suppressing phantom ENOENT)\n");
					(void)vayu_fp_ta_gf_recal_fdt(NULL);
					vayu_fp_f46_fdt_note_recalibrated(&fp_f46_fdt);
					auth->result = -EAGAIN;
					break;
				}
				note("auth(f46/f45): genuine wrong finger (ta_rc=1064) -> -ENOENT + wait lift\n");
				(void)vayu_fp_ta_gf_cancel(NULL);
				(void)fp_bio_wait_irq_low(400);
				auth->finger_id = 0;
				auth->result = -ENOENT;
				fp_bio_auth_release(pid);
				return 0;
			}
			/* Quality / non-match code (1094..1099, 1062): silent re-arm, NEVER -ENOENT */
			(void)vayu_fp_ta_gf_cancel(NULL);
			vayu_fp_f46_irq_require_lift(&irq_sm);
			lck_mtx_lock(fp_lock);
			op_id = ++fp_gf_op_id;
			lck_mtx_unlock(fp_lock);
			if (vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc) != 0) {
				break;
			}
		}
		(void)vayu_fp_ta_gf_cancel(NULL);
		fp_bio_auth_release(pid);
		return 0;
	}

	/* Non-F45 baseline bio_ta path */
	error = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);
	if (error != 0) {
		auth->result = -error;
		fp_bio_auth_release(pid);
		return error;
	}
	{
		uint64_t end_us = fp_now_us() + (uint64_t)wait_ms * 1000ULL;
		while (fp_now_us() < end_us) {
			if (fp_gf_cancel_req != 0) {
				auth->result = -ECANCELED;
				break;
			}
			uint32_t rem_ms = (uint32_t)((end_us - fp_now_us()) / 1000ULL);
			if (rem_ms == 0) {
				break;
			}
			if (!fp_bio_wait_irq_rising(rem_ms > 1000u ? 1000u : rem_ms, false)) {
				continue;
			}
			uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
			if (vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &ta_rc) == 0 &&
			    (irq_type & VAYU_FP_F46_GF_IRQ_IMAGE) != 0u) {
				if (ta_rc == 0 && vayu_fp_f46_finger_id_valid(fid)) {
					auth->finger_id = fid;
					auth->result = 0;
					(void)vayu_fp_ta_gf_cancel(NULL);
					fp_bio_auth_release(pid);
					return 0;
				}
				auth->finger_id = 0;
				auth->result = (ta_rc == VAYU_FP_F46_GF_ERR_NOT_MATCH) ? -ENOENT : -EIO;
				(void)vayu_fp_ta_gf_cancel(NULL);
				fp_bio_auth_release(pid);
				return 0;
			}
		}
	}
	(void)vayu_fp_ta_gf_cancel(NULL);
	fp_bio_auth_release(pid);
	return 0;
}

static int
fp_bio_p_cancel(struct vayu_fp_cancel *cancel)
{
	int32_t ta_rc = -1;
	int error = 0;

	if (!fp_bio_opened(cancel->magic, cancel->version, "cancel")) {
		return EINVAL;
	}
	cancel->magic = VAYU_FP_MAGIC;
	cancel->version = VAYU_FP_VERSION;
	fp_gf_cancel_req = 1;
	if (vayu_fp_ta_ready() && vayu_fp_ta_gf_real_enabled()) {
		error = vayu_fp_ta_gf_cancel(&ta_rc);
		if (fp_f46_cfg.f45_enabled && !fp_bio_wait_irq_low(5)) {
			uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
			int32_t d_rc = 0;
			(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
		}
	}
	cancel->result = error != 0 ? -error : 0;
	return error;
}

static int
fp_bio_p_remove(struct vayu_fp_remove *remove)
{
	int32_t ta_rc = -1;
	int error;

	if (!fp_bio_opened(remove->magic, remove->version, "remove")) {
		return EINVAL;
	}
	remove->magic = VAYU_FP_MAGIC;
	remove->version = VAYU_FP_VERSION;
	if (!fp_bio_ta_ensure() || !vayu_fp_ta_gf_real_enabled()) {
		remove->result = -ENOTCONN;
		return ENOTCONN;
	}
	error = vayu_fp_ta_gf_remove(0, remove->finger_id, &ta_rc);
	remove->result = error != 0 ? -error : 0;
	return error;
}

static int
fp_bio_p_detect(struct vayu_fp_detect *detect)
{
	uint64_t deadline;
	struct vayu_fp_f46_irq_sm irq_sm;

	if (!fp_bio_opened(detect->magic, detect->version, "detect")) {
		return EINVAL;
	}
	detect->magic = VAYU_FP_MAGIC;
	detect->version = VAYU_FP_VERSION;
	if (fp_irq_pin == 0) {
		detect->result = -ENXIO;
		return ENXIO;
	}
	vayu_fp_f46_irq_init(&irq_sm, fp_f46_cfg.lift_low_samples,
	    fp_f46_cfg.edge_high_samples, fp_f46_cfg.max_pre_drains, 5u);
	deadline = fp_now_us() + (uint64_t)(detect->timeout_ms != 0 ? detect->timeout_ms : 1000u) * 1000ULL;
	while (fp_now_us() < deadline) {
		if (vayu_fp_f46_irq_sample(&irq_sm, fp_bio_irq_level()) == VAYU_FP_F46_ACT_CAPTURE) {
			detect->result = 1;
			return 0;
		}
		delay_for_interval(2000u, NSEC_PER_USEC);
	}
	detect->result = 0;
	return 0;
}

static int
fp_bio_p_dispatch(u_long cmd, caddr_t data, int pid)
{
	if (!fp_f46_cfg.bio_ta_enabled) {
		/* F45-01 active without bio_ta=1: honest ENOTCONN (never phantom ENOENT or ENOTTY) */
		return ENOTCONN;
	}
	switch (cmd) {
	case VAYU_FP_IOC_BIO_INFO:
		return fp_bio_p_info((struct vayu_fp_info *)(void *)data);
	case VAYU_FP_IOC_BIO_IDS:
		return fp_bio_p_ids((struct vayu_fp_ids *)(void *)data);
	case VAYU_FP_IOC_BIO_ENROLL:
		return fp_bio_p_enroll((struct vayu_fp_enroll *)(void *)data, pid);
	case VAYU_FP_IOC_BIO_AUTH:
		return fp_bio_p_auth((struct vayu_fp_auth *)(void *)data, pid);
	case VAYU_FP_IOC_BIO_CANCEL:
		return fp_bio_p_cancel((struct vayu_fp_cancel *)(void *)data);
	case VAYU_FP_IOC_BIO_REMOVE:
		return fp_bio_p_remove((struct vayu_fp_remove *)(void *)data);
	case VAYU_FP_IOC_BIO_DETECT:
		return fp_bio_p_detect((struct vayu_fp_detect *)(void *)data);
	case VAYU_FP_IOC_BIO_CAPTURE:
		return EOPNOTSUPP;
	default:
		return ENOTTY;
	}
}

static int
fp_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, struct proc *p)
{
	switch (cmd) {
	case VAYU_FP_IOC_STATUS:
		return fp_ioctl_status(data);
	case VAYU_FP_IOC_XFER:
		return fp_ioctl_xfer(data);
	case VAYU_FP_IOC_TA:
		return fp_ioctl_ta(data);
	case VAYU_FP_IOC_SCM:
		return fp_ioctl_scm(data);
	case VAYU_FP_IOC_REPORT:
		return fp_ioctl_report(data);
	case VAYU_FP_IOC_SELFTEST:
		return fp_ioctl_selftest(data);
	case VAYU_FP_IOC_QSEE:
		return fp_ioctl_qsee(data);
	case VAYU_FP_IOC_CAPTURE:
		return fp_ioctl_capture(data);
	default:
		/*
		 * Two more doors, both of them real: this file's own plain commands first (so no command it
		 * already answers changes meaning), then the trustlet's face -- the biometrics record and the
		 * Goodix operations of bsd/dev/vayu_fp_ta.c's group 'T' -- which answers ENOTTY for anything
		 * it does not know.
		 */
		{
			int error;
			/* F46-03: dispatch 'P'-group biometric ioctls when opt-in active */
			if ((fp_f46_cfg.bio_ta_enabled || fp_f46_cfg.f45_enabled) &&
			    VAYU_FP_BIO_CMD_GROUP(cmd) == VAYU_FP_BIO_MAGIC) {
				return fp_bio_p_dispatch(cmd, data, p != NULL ? proc_pid(p) : 0);
			}
			error = fp_ioctl_common(cmd, data);

			if (error != ENOTTY) {
				return error;
			}
			if (cmd == VAYU_FP_TA_IOC_BIO_INFO) {
				return fp_ioctl_bio_info(data);
			}
			return vayu_fp_ta_ioctl(cmd, data);
		}
	}
}

static const struct cdevsw fp_cdevsw = {
	.d_open = fp_open, .d_close = fp_open, .d_read = fp_read, .d_write = eno_rdwrt,
	.d_ioctl = fp_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = fp_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool
fp_make_node(void)
{
	int major = cdevsw_add(-1, &fp_cdevsw);

	if (major < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "vayu-fp") == NULL) {
		note("/dev/vayu-fp cannot be created\n");
		return false;
	}
	/* a reader that waits on this device may come through kqueue as well as select(), as nfcd does (vayu_bt.c:176) */
	if (cdevsw_setkqueueok(major, &fp_cdevsw, 0) != 0) {
		note("warning: EVFILT_READ would not reach /dev/vayu-fp; select() and poll() still do\n");
	}
	note("/dev/vayu-fp (0666) is there: read() gives the events, VAYU_FP_IOC_REPORT the probe's text\n");
	return true;
}

/* ---- the start ------------------------------------------------------------------------------------------- */

static void
vayu_fp_thread(__unused void *parameter, __unused wait_result_t result)
{
	thread_t irq_thread;

	if (fp_pause != 0) {
		delay_for_interval(fp_pause, NSEC_PER_MSEC);
	}
	fp_probe();
	/*
	 * The secure half: its own page, its own gate (vayu_fp_qsee=1 or vayu_fp_ta_scm=1), nothing at level
	 * < 3. The interrupt line's window goes over with it, because the AUTH's wait for a touch is the
	 * loader's and only this file resolved the pin's tile.
	 */
	vayu_fp_ta_irq_pin(fp_irq_pin);
	vayu_fp_ta_init(fp_level);
	if (fp_selftest != 0) {
		fp_selftest_run();
	}
	(void)fp_make_node();
	if (fp_irq_poll != 0 && fp_irq_pin != 0) {
		if (kernel_thread_start(fp_irq_thread, NULL, &irq_thread) == KERN_SUCCESS) {
			note("the interrupt line of GPIO %u is watched every %u ms\n", fp_gpio_irq, fp_irq_poll);
			thread_deallocate(irq_thread);
		} else {
			note("the interrupt line's thread cannot be started: it is not watched\n");
			fp_irq_poll = 0;
		}
	}
	/* (returning ends this thread) */
}

void
vayu_fp_init(void)
{
	thread_t thread;

	/* F46-03: parse vayu_fp_bio_ta + vayu_fp_f45 + vayu_fp_tz_only (default OFF) */
	{
		struct vayu_fp_f46_boot_inputs fin;
		uint32_t bio27_hw = 0;
		memset(&fin, 0, sizeof(fin));
		fin.has_f46 = PE_parse_boot_argn("vayu_f46", &fin.f46, sizeof(fin.f46));
		fin.has_f45 = PE_parse_boot_argn("vayu_f45", &fin.f45, sizeof(fin.f45));
		fin.has_fp_f45 = PE_parse_boot_argn("vayu_fp_f45", &fin.fp_f45, sizeof(fin.fp_f45));
		fin.has_fp_bio_ta = PE_parse_boot_argn("vayu_fp_bio_ta", &fin.fp_bio_ta, sizeof(fin.fp_bio_ta));
		fin.has_fp_tz_only = PE_parse_boot_argn("vayu_fp_tz_only", &fin.fp_tz_only, sizeof(fin.fp_tz_only));
		fin.has_fdt_recal = PE_parse_boot_argn("vayu_fp_fdt_recal", &fin.fdt_recal, sizeof(fin.fdt_recal));
		vayu_fp_f46_resolve_cfg(&fin, &fp_f46_cfg);
		fp_level = 0;
		bool has_real_arg = PE_parse_boot_argn("vayu_fp_real", &fp_level, sizeof(fp_level));
		if (!has_real_arg && fp_f46_cfg.bio_ta_enabled) {
			fp_level = 2;
		} else if ((!has_real_arg || fp_level == 0) && !has_real_arg &&
		    PE_parse_boot_argn("vayu_bio27_hw", &bio27_hw, sizeof(bio27_hw)) && bio27_hw != 0) {
			fp_level = 1;
		}
	}
	if (!vayu27_enabled() || fp_level == 0) {
		return;
	}
	(void)PE_parse_boot_argn("vayu_fp_se_phys", &fp_se_phys, sizeof(fp_se_phys));
	(void)PE_parse_boot_argn("vayu_fp_se_size", &fp_se_size, sizeof(fp_se_size));
	(void)PE_parse_boot_argn("vayu_fp_spi_hz", &fp_spi_hz, sizeof(fp_spi_hz));
	(void)PE_parse_boot_argn("vayu_fp_gpio_reset", &fp_gpio_reset, sizeof(fp_gpio_reset));
	(void)PE_parse_boot_argn("vayu_fp_gpio_irq", &fp_gpio_irq, sizeof(fp_gpio_irq));
	fp_rst_tile = fp_parse_tile("vayu_fp_rst_tile", fp_rst_tile);   /* west, east, north, south, or a base */
	fp_irq_tile = fp_parse_tile("vayu_fp_irq_tile", fp_irq_tile);
	(void)PE_parse_boot_argn("vayu_fp_rst", &fp_rst, sizeof(fp_rst));
	(void)PE_parse_boot_argn("vayu_fp_pwr", &fp_pwr, sizeof(fp_pwr));
	(void)PE_parse_boot_argn("vayu_fp_irq_poll", &fp_irq_poll, sizeof(fp_irq_poll));
	/* F46-03: read-only TLMM tile scan default under bio_ta */
	if (!PE_parse_boot_argn("vayu_fp_tile_scan", &fp_tile_scan, sizeof(fp_tile_scan)) &&
	    fp_f46_cfg.bio_ta_enabled && (fp_irq_tile == 0 || fp_rst_tile == 0)) {
		fp_tile_scan = 1;
	}
	(void)PE_parse_boot_argn("vayu_fp_wait", &fp_wait_ms, sizeof(fp_wait_ms));
	(void)PE_parse_boot_argn("vayu_fp_pause", &fp_pause, sizeof(fp_pause));
	(void)PE_parse_boot_argn("vayu_fp_ta_name", fp_ta_name, sizeof(fp_ta_name));
	(void)PE_parse_boot_argn("vayu_fp_ta_base", &fp_ta_base, sizeof(fp_ta_base));
	(void)PE_parse_boot_argn("vayu_fp_ta_vmid", &fp_ta_vmid, sizeof(fp_ta_vmid));
	(void)PE_parse_boot_argn("vayu_fp_ta_args", &fp_ta_args, sizeof(fp_ta_args));
	(void)PE_parse_boot_argn("vayu_fp_scm_fn", &fp_scm_fn, sizeof(fp_scm_fn));
	(void)PE_parse_boot_argn("vayu_fp_scm_arg0", &fp_scm_arg[0], sizeof(fp_scm_arg[0]));
	(void)PE_parse_boot_argn("vayu_fp_scm_arg1", &fp_scm_arg[1], sizeof(fp_scm_arg[1]));
	(void)PE_parse_boot_argn("vayu_fp_scm_arg2", &fp_scm_arg[2], sizeof(fp_scm_arg[2]));
	(void)PE_parse_boot_argn("vayu_fp_scm_arg3", &fp_scm_arg[3], sizeof(fp_scm_arg[3]));
	(void)PE_parse_boot_argn("vayu_fp_scm_send", &fp_scm_send_arg, sizeof(fp_scm_send_arg));
	(void)PE_parse_boot_argn("vayu_fp_selftest", &fp_selftest, sizeof(fp_selftest));
	(void)PE_parse_boot_argn("vayu_fp_qup_phys", &fp_qup_phys, sizeof(fp_qup_phys));
	(void)PE_parse_boot_argn("vayu_fp_qsee", &fp_qsee, sizeof(fp_qsee));
	(void)PE_parse_boot_argn("vayu_fp_dummy", &fp_dummy, sizeof(fp_dummy));
	if (fp_dummy > VAYU_FP_CAPTURE_DUMMY) {
		fp_dummy = VAYU_FP_CAPTURE_DUMMY;
	}
	/*
	 * The device tree puts spi@88c000 inside wrapper 0 (geniqup@8c0000): when the SE is the one the device tree names,
	 * its wrapper is the device tree's too. Any other SE has no wrapper here unless vayu_fp_qup_phys= gives it.
	 */
	if (fp_qup_phys == 0 && fp_se_phys == 0x88c000ULL) {
		fp_qup_phys = FP_QUP_PHYS_DT;
	}
	if (fp_irq_poll > 1000u) {
		fp_irq_poll = 1000u;
	}
	if (fp_wait_ms > 600000u) {
		fp_wait_ms = 600000u;
	}

	/*
	 * A transfer in flight when the kernel goes back to the loader is the one thing this driver has to be able to
	 * stop: without that slot there is no driver at all, and nothing has been mapped or written yet.
	 */
	if (loader_quiesce_register("vayu_fp", vayu_fp_quiesce) != 0) {
		printf("vayu-fp: no quiesce slot, so a transfer could not be stopped on the way out: nothing is mapped\n");
		return;
	}
	if (kernel_thread_start(vayu_fp_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("vayu-fp: the probe's thread cannot be started\n");
		return;
	}
	thread_deallocate(thread);
}

/*
 * On the way back to the loader (loader_quiesce_register()): if a transfer is in flight, stop it with the bounded
 * cancel-then-abort, and log through loader_log_putc() only, because interrupts are off. No lock is taken and the
 * transfer's buffer is not touched.
 */
void
vayu_fp_quiesce(void)
{
	uint32_t bytes, irq;
	int how;

	fp_irq_stop = true;
	vayu_fp_ta_quiesce();                  /* no further call into the secure world */
	if (fp_se == 0 || !fp_xfer_active) {
		return;
	}
	bytes = fp_xfer_bytes;
	irq = se_rd(SE_GENI_M_IRQ_STATUS);
	how = fp_stop_cmd(FP_STOP_TIMEOUT_US);
	fp_xfer_active = false;
	{
		char line[160];

		snprintf(line, sizeof(line),
		    "vayu-fp: quiesce: a %u-byte transfer stopped by %s; M_IRQ_STATUS was 0x%08x\n", bytes,
		    how == 1 ? "cancel" : how == 2 ? "abort" : "neither", irq);
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
	}
}

VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, fp, vayu_fp_init);
