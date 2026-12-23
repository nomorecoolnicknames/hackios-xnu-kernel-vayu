/*
 * The side fingerprint scanner of the POCO X3 Pro (vayu, SM8150-AC): a Goodix sensor in the
 * power button, on QUPv3 wrapper 0's serial engine 3, behind Qualcomm's secure world. This file
 * is the kernel's end of it: /dev/vayu-fp (bsd/sys/vayu_fp.h for the ABI), the sensor's own SPI
 * bus, its two control pins, and the command client of the trusted app "gfvayu".
 *
 * What the sources say, and where each fact comes from:
 *
 *   pins    /soc/fingerprint_goodix, compatible "goodix,fingerprint", goodix,gpio-reset = TLMM 37,
 *           goodix,gpio-irq = TLMM 120, status "ok" (vayu.dtb and the phone's device-tree.dtb;
 *           Xiaomi's vayu-sm8150.dtsi:449-455; the Goodix study of this sensor, its "BIO-1").
 *           The vendor driver's reset sequence is low 3 ms, then high, then its argument's delay
 *           (platform.c:118-128), and its interrupt is a rising edge (gf_spi.c:650-668).
 *   bus     spi@88c000 = qupv3_se3_spi, reg 0x88c000 0x4000, wrapper qcom,qupv3_0_geni_se@8c0000
 *           (0x8c0000, 0x6000), spi-max-frequency 50 MHz: the only enabled SPI bus of the tree
 *           with no REE device on it (spi@884000 is the IR blaster, bsd/dev/vayu_ir.c; spi@c80000
 *           the touch panel, bsd/dev/vayu_qup_spi.c). The vendor's Goodix driver does NOT use it
 *           (gf_spi.h:104-111 turns USE_SPI_BUS off); the TA drives the SE itself
 *           (qsee_spi_open1/qsee_spi_write/qsee_spi_full_duplex in gfvayu.b02). So the SPI here is
 *           diagnostic: it says what chip is on the bus while the TA is not running.
 *   chip    the Milan-F series, chosen in gf_milan_chip_init(): GF_CHIP_5658ZN1, GF_CHIP_5658ZN2,
 *           GF_CHIP_3658DN3. Register 0x0000 is the chip id (gf_hw_get_chip_id), 0x005C the IMAGE
 *           configuration the TA rewrites after its OTP check ("update IMAGE configuration's
 *           0x005C register"), 0x0068 the rescan time and dummy column ("set 0x0068 reg"), and
 *           milan_get_fifo_spi_rates() is where the image and nav FIFO rates come from
 *           (the strings gfvayu.b02 carries, dumped and read back).
 *   TA      gfvayu.mdt/.b00-.b07 in the firmware partition, called by libgf_ca.so through
 *           QSEECom_start_app/QSEECom_send_cmd/_send_modified_cmd/_shutdown_app; the app's own
 *           entry points are gf_ta_* (the table below, by the TA's names).
 *   power   the vendor driver votes pm8150_l17 at 3.0 V when it opens the sensor (gf_spi.c:593-626).
 *           This driver never writes the PMIC: the LDO belongs to the loader and to Android.
 *   TLMM    the vendor pinctrl window is at 0x03000000 with tiles at +0x100000 (west, 0x03100000),
 *           +0x500000 (east, 0x03500000), +0x900000 (north, 0x03900000), +0xd00000 (south,
 *           0x03d00000), one 0x1000 block per pin, cfg at +0 and io at +4
 *           (uefi/.../MemoryMapLib.c:55-58; bsd/dev/vayu_nfc.c:93-95; bsd/dev/vayu_qup_spi.c's
 *           header). Bit 0 of io is the pin's input level, bit 1 its output.
 *
 *           Which tile a pin is in is the vendor table's business, and the pins this tree has
 *           checked are in fp_pin_tiles[] below, each with the file it was read from: 12 and 55-58
 *           (bsd/dev/vayu_qup_spi.c:12-14,26), 39/40/47/48/102 (bsd/dev/vayu_nfc.c:21,99-100),
 *           13-20/23/27/28/30/31-34/54/59/84/94/118/125 (bsd/sys/vayu_camera.h:143-148), 43-46
 *           (bsd/dev/vayu_bt.c:93), 89-92/98-99/137-140 (bsd/dev/vayu_audio.c:75), 114-117
 *           (docs/VAYU_WORKSTREAMS.md:397, TLMM exception 7) and 123/143
 *           (bsd/dev/vayu_jack.c:13).
 *           GPIO 37 (the sensor's reset) and GPIO 120 (its interrupt) are NOT in that table and in
 *           no other source this tree holds; neither are their neighbours 35-38 and 119-121, so the
 *           gap is real and an address for them would be an invention.
 *
 *           A pin's block exists in one tile and the other three answer 0 for it: the read-only
 *           touch probe read GPIO 12 in the WEST tile and got cfg 0, the pin itself living in NORTH
 *           (lab/receipts/2026-10-23-touch-tlmm.md, "the four-tile mapping"). fp_pin_tile_scan()
 *           therefore places an undocumented pin by reading its cfg in all four tiles, and takes the
 *           one answer that is not zero; two answers or none is reported and the pin is left alone.
 *           Reading is what this tree allows itself here (only a TLMM *write* wedged the bus,
 *           bsd/dev/vayu_nvt.c's header), and it is the one thing this file does without an address
 *           being given to it.
 *
 *           The two boot-args stay as the way to name a tile by hand (vayu_fp_rst_tile /
 *           vayu_fp_irq_tile, default 0 = resolved as above). When one is given and disagrees with
 *           fp_pin_tiles[] the pin is not touched at all: an address that contradicts the table is
 *           not worth a write.
 *
 * Boot-args (every one default 0 / off; without vayu_fp_real nothing at all happens and the kernel
 * behaves exactly as it did before this file):
 *
 *   vayu_fp_real=N    0 or absent: nothing -- no mapping, no pin, no node. 1: a read-only probe of
 *                     the SE and of the two pins, plus /dev/vayu-fp (read() = events, the ioctls
 *                     report what is known). 2: + the SE is configured (SPI mode 0, 8-bit words,
 *                     FIFO mode) and the sensor can be read over it: VAYU_FP_IOC_CHIP,
 *                     VAYU_FP_IOC_XFER, VAYU_FP_IOC_RESET. 3: + the TA client (QSEECOM), which is
 *                     the only path that can enrol or authenticate.
 *   vayu_fp_se_phys=A the SE's register base (default 0x88c000, the device tree's spi@88c000).
 *   vayu_fp_se_size=S its size (default 0x4000).
 *   vayu_fp_wrap_phys=A the QUP wrapper's base (default 0x8c0000), read for its revision only.
 *   vayu_fp_spi_hz=HZ 0 (default): leave the SE's clock divider exactly as the loader left it and
 *                     report it; HZ > 0: M_CLK_CFG = 19.2 MHz / HZ (the divider mainline's
 *                     get_spi_clk_cfg() produces, as bsd/dev/vayu_ir.c does for its own SE).
 *   vayu_fp_gpio_reset=G default 37 (the device tree's goodix,gpio-reset).
 *   vayu_fp_gpio_irq=G  default 120 (goodix,gpio-irq). Read only; never written.
 *   vayu_fp_rst_tile=T / vayu_fp_irq_tile=T  the TLMM tile base of each pin by hand (default 0: the
 *                     pins are resolved from fp_pin_tiles[] or, for a pin that table does not
 *                     name, by the read-only four-tile scan described above).
 *   vayu_fp_tile_v2=1 the scan counts only a pad that is really configured: a window that answers
 *                     all ones (nothing behind it, which is how a window without the pad reads on
 *                     the other two trees of this port) is no longer taken for an answer, so a pin
 *                     whose block sits in one tile is placed instead of being called ambiguous.
 *                     Default 0: the scan's rule is the one it has always had.
 *   vayu_fp_rst=1     at level >= 2: pulse the reset pin (low 3 ms, high, 10 ms), writing only that
 *                     pin's cfg output-enable bit and io output bit, putting both back as found.
 *                     A pin whose cfg has it muxed to another function is not driven at all.
 *                     Default 0: no GPIO write at all.
 *   vayu_fp_dummy=N   the dummy bytes a Milan read frame carries between the address and the data
 *                     (default 1). Goodix's framing as this tree already has it (bsd/dev/
 *                     hakios.goodix.c:608-643: 0xf0 write / 0xf1 read, big-endian address, dummy
 *                     bytes) puts three of them behind a 32-bit address; the TA addresses the Milan
 *                     registers with 16 bits, so the count is a boot-argument, not a guess.
 *   vayu_fp_otp_addr=A / vayu_fp_otp_len=L  the OTP window to read over the SE (default 0: not read
 *                     -- the TA reads the OTP itself and answers gf_ta_get_device_info with it).
 *   vayu_fp_chip_type=N  which sensor this unit carries (0 unknown, 1 GF_CHIP_5658ZN1,
 *                     2 GF_CHIP_5658ZN2, 3 GF_CHIP_3658DN3). The numeric chip ids behind those
 *                     names are in no source here; the raw id read at 0x0000 is always reported.
 *   vayu_fp_ta=1      at level >= 3: bring the TA client up (the shared page, its TrustZone
 *                     assignment, and the app lookup). Default 0.
 *   vayu_fp_bio_ta=1  at level >= 2: the biometrics face (group 'P', and the kernel's own client)
 *                     brings that same client up on its first operation, so a Touch ID bring-up
 *                     needs vayu_fp_real=2 and this, and not the third level. The lookup falls back
 *                     to bsd/dev/vayu_fp_ta.c's loader when QSEEOS does not have the application
 *                     yet (its image has to be placed first -- vayu_fp_ta_load=1 -- exactly as
 *                     Linux's QSEECom_start_app does). Default 0: nothing of this runs.
 *   vayu_fp_ta_app_id=N  skip the lookup and use this app id (default 0: look "gfvayu" up).
 *   vayu_fp_ta_codes=0x..,...  the TA's dispatch codes for the table below, in table order (default
 *                     empty: no code is known, and a command refuses to run without one rather than
 *                     sending a number that was made up).
 *   vayu_fp_irq_poll_us=US  the interrupt line's sampling period (default 2000). 0: not sampled.
 *   vayu_fp_pause=MS  before the probe, for the loader's log (default 2000, as vayu_nfc.c).
 *   vayu_fp_ta_load=1  the trusted app's bundle (/fw/gfvayu.mdt and its sections) may be written
 *                     into the qseecom region, which is what the diagnostic probe below then does
 *                     with it. Default 0: the bundle is read and checked and not written.
 *   vayu_fp_ta_scm=1   the QSEECOM calls themselves (the lookup of "gfvayu", APP_SEND, the
 *                     release) may be made. Default 0: no page is taken, nothing is given to
 *                     TrustZone and no call in owners 48 and 50 is made -- /dev/vayu-fp, the SPI
 *                     probe and the biometrics face then work without the secure world, which is
 *                     what a boot that only asks for the sensor should cost. The first run that
 *                     asked for a client here (i16-f12-fp-store, 2026-12-09) never reached the
 *                     kernel's log; this argument is what makes the next attempt one variable.
 *   vayu_fp_ta_region=1  the qseecom region at 0x9e400000 may be mapped and written; both this and
 *                     vayu_fp_ta_load=1 are needed, and the write is bounded (a pattern first, a
 *                     deadline, and a read-back). Default 0: the region is not mapped at all.
 *   vayu_fp_ta_name=NAME  the application's own name, "gfvayu" (the name libgf_ca.so asks for).
 *
 * Two more faces of this file, beside the ioctls above:
 *
 *   VAYU_FP_IOC_DIAG      the probe: the QUP wrapper and the SE's own registers, both control pins'
 *                         TLMM blocks, the part's answer to Goodix's read frame, and how far the
 *                         trusted app's bundle got (bsd/dev/vayu_fp_ta.c). userland/src/
 *                         vayu_fp_probe.c prints it, and the driver prints the same verdict in one
 *                         line, so a run without the tool still says what was found.
 *   write()               the probe's own sentences, one bounded line at a time, into this file's
 *                         log and so into the loader's live.txt: the run that asked keeps the
 *                         answer even when its console did not.
 *
 * Group 'P' of the ioctl set (bsd/sys/vayu_fp.h) is the biometrics face the daemon and the kernel's
 * IOKit client speak; vayu_fp_sensor_*() at the end of that header is the same face for the kernel.
 *
 * The SE's register offsets are bsd/dev/vayu_qup_spi.c's (:113-200); its polled full-duplex flow is
 * that file's xfer (:2538-2704), its configure (:2400-2517) and mainline's cancel-then-abort
 * (spi-geni-qcom.c:152-225, as bsd/dev/vayu_ir.c:266-337). The device, its blocking read and its
 * select() are bsd/dev/vayu_qmux.c's (:890-1000, :1104-1120, :1160-1175). The TrustZone side reuses
 * this tree's one SMC path (bsd/sys/vayu_scm.h) and its MEM_PROT_ASSIGN helper
 * (vayu_scm_assign_shared, bsd/dev/vayu_pas.c:1818); the QSEECOM service numbers are mainline's for
 * qseecom (owner/svc/cmd: mainline's qcom_scm.c:88-113) with the function
 * word built as bsd/dev/vayu_pas.c:1755-1762 builds it.
 *
 * Nothing is written to the PMIC, the flash, or any pin this file was not given: the only GPIO write
 * in the whole file is the reset pulse behind vayu_fp_rst=1, and it restores both registers.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <vm/vm_kern.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vayu_fp.h>
#include <sys/vayu_fp_ta.h>
#include <sys/vayu_fp_f43_logic.h> /* F43-11: shared GF_CMD & routing logic */
#include <sys/vayu_fp_f45_logic.h> /* F45-01: IRQ debounce, lift gate & FDT drift guard */
#include <sys/vayu_i16_f46_15_logic.h> /* F46_15_I16_FIXES */
#include <sys/vayu_pas.h>
#include <sys/vayu_scm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern void loader_log_putc(char c);
extern kern_return_t thread_terminate(thread_t thread);

/* ---- the SE's register block (offsets inside spi@88c000, bsd/dev/vayu_qup_spi.c:113-200) ------- */

#define GENI_FORCE_DEFAULT      0x020
#define GENI_OUTPUT_CTRL        0x024
#define GENI_CGC_CTRL           0x028
#define SE_GENI_STATUS          0x040
#define GENI_SER_M_CLK_CFG      0x048
#define GENI_CLK_CTRL_RO        0x060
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
#define SE_GENI_M_CMD_CTRL      0x604
#define SE_GENI_M_IRQ_STATUS    0x610
#define SE_GENI_M_IRQ_EN        0x614
#define SE_GENI_M_IRQ_CLEAR     0x618
#define SE_GENI_S_IRQ_CLEAR     0x648
#define SE_GENI_TX_FIFOn        0x700
#define SE_GENI_RX_FIFOn        0x780
#define SE_GENI_TX_FIFO_STATUS  0x800
#define SE_GENI_RX_FIFO_STATUS  0x804
#define SE_GENI_TX_WATERMARK    0x80c
#define SE_GENI_RX_WATERMARK    0x810
#define SE_GENI_RX_RFR_WATERMARK 0x814
#define SE_GSI_EVENT_EN         0xe18
#define SE_IRQ_EN               0xe1c
#define SE_HW_PARAM_0           0xe24
#define SE_HW_PARAM_1           0xe28
#define SE_DMA_GENERAL_CFG      0xe30

/* the QUP wrapper, for its revision only */
#define FP_WRAPPER_PHYS         0x008c0000UL
#define FP_WRAPPER_SIZE         0x6000UL
#define QUPV3_HW_VER            0x004

#define FW_REV_PROTOCOL_MSK     (0xffu << 8)
#define FW_REV_PROTOCOL_SHFT    8
#define FW_REV_VERSION_MSK      0xffu
#define SE_PROTO_SPI            1

#define SPI_CPHA_BIT            (1u << 0)
#define SPI_CPOL_BIT            (1u << 2)
#define SPI_LOOPBACK_MSK        0x3u
#define SPI_CS_TOGGLE           (1u << 0)
#define SPI_WORD_LEN_MSK        0x3ffu
#define SPI_MIN_WORD_LEN        4u
#define SPI_TRANS_LEN_MSK       0xffffffu

#define SPI_TX_ONLY             1u
#define SPI_RX_ONLY             2u
#define SPI_FULL_DUPLEX         3u
#define M_OPCODE_SHFT           27
#define M_CMD_CANCEL            (1u << 2)
#define M_CMD_ABORT             (1u << 1)

#define M_CMD_DONE              (1u << 0)
#define M_CMD_OVERRUN           (1u << 1)
#define M_ILLEGAL_CMD           (1u << 2)
#define M_CMD_FAILURE           (1u << 3)
#define M_IRQ_CMD_CANCEL        (1u << 4)       /* status: the cancel completed */
#define M_IRQ_CMD_ABORT         (1u << 5)       /* status: the abort completed */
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
#define SE_IRQ_BITS             ((1u << 2) | (1u << 3))
#define DMA_MODE_EN             (1u << 0)
#define M_ACTIVE                (1u << 0)
#define SER_CLK_EN              (1u << 0)
#define SER_CLK_DIV_SHFT        4
#define SER_CLK_DIV_MSK         0xffffu
#define XO_HZ                   19200000u       /* vayu's CXO, as the loader prints CNTFRQ */
#define STOP_TIMEOUT_US         20000u

#define TX_FIFO_WIDTH_MSK       (0x3fu << 24)
#define TX_FIFO_WIDTH_SHFT      24
#define TX_FIFO_DEPTH_MSK       (0x3fu << 16)
#define TX_FIFO_DEPTH_SHFT      16
#define RX_FIFO_DEPTH_MSK       (0x3fu << 16)
#define RX_FIFO_DEPTH_SHFT      16
#define FIFO_WC_MSK             0x0fffffffu

/* ---- the TLMM (bsd/dev/vayu_nfc.c:96-111) ----------------------------------------------------- */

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

/* the four tiles (uefi/files/Platforms/Xiaomi/vayuPkg/Library/MemoryMapLib/MemoryMapLib.c:55-58) */
#define TLMM_TILE_WEST          0x03100000UL
#define TLMM_TILE_EAST          0x03500000UL
#define TLMM_TILE_NORTH         0x03900000UL
#define TLMM_TILE_SOUTH         0x03d00000UL

/* Which tile a pin is in, for the pins this tree has checked; each line names where it was read. */
struct fp_pin_tile_range {
	uint8_t  first;
	uint8_t  last;
	uint32_t tile;
};

static const struct fp_pin_tile_range fp_pin_tiles[] = {
	{  12,  12, TLMM_TILE_NORTH },  /* touch reset (bsd/dev/vayu_qup_spi.c:12-14,26) */
	{  13,  20, TLMM_TILE_NORTH },  /* camera MCLK0-3, CCI0 (bsd/sys/vayu_camera.h:143-148) */
	{  23,  23, TLMM_TILE_EAST  },  /* ov02b1b reset (bsd/sys/vayu_camera.h:143-148) */
	{  27,  28, TLMM_TILE_EAST  },  /* hi259, ov8856 resets (:143-148) */
	{  30,  30, TLMM_TILE_EAST  },  /* imx582 reset (:143-148) */
	{  31,  34, TLMM_TILE_NORTH },  /* camera CCI1 (:143-148) */
	{  37,  37, TLMM_TILE_NORTH },  /* Goodix FP reset (Linux pinctrl-sm8150.c PINGROUP 37 NORTH) */
	{  39,  40, TLMM_TILE_NORTH },  /* NFC I2C (bsd/dev/vayu_nfc.c:99) */
	{  43,  48, TLMM_TILE_EAST  },  /* BT UART 43-46 (bsd/dev/vayu_bt.c:93); NFC 47-48 (:100) */
	{  54,  59, TLMM_TILE_SOUTH },  /* camera 54, 59 (:143-148); touch SPI 55-58 (qup_spi.c) */
	{  84,  84, TLMM_TILE_NORTH },  /* hi259 standby (:143-148) */
	{  89,  92, TLMM_TILE_NORTH },  /* MI2S data lines (bsd/dev/vayu_audio.c:75) */
	{  94,  94, TLMM_TILE_NORTH },  /* wide camera VANA (:143-148) */
	{  98,  99, TLMM_TILE_SOUTH },  /* qup7 audio (bsd/dev/vayu_audio.c:75) */
	{ 102, 102, TLMM_TILE_NORTH },  /* NFC (bsd/dev/vayu_nfc.c:99) */
	{ 114, 118, TLMM_TILE_SOUTH },  /* IR 114-117 (docs/VAYU_WORKSTREAMS.md:397); camera 118 */
	{ 120, 120, TLMM_TILE_SOUTH },  /* Goodix FP irq (Linux pinctrl-sm8150.c PINGROUP 120 SOUTH) */
	{ 123, 123, TLMM_TILE_SOUTH },  /* jack (bsd/dev/vayu_jack.c:13) */
	{ 125, 125, TLMM_TILE_WEST  },  /* ov02b1b standby (bsd/sys/vayu_camera.h:143-148) */
	{ 137, 140, TLMM_TILE_SOUTH },  /* MI2S clocks (bsd/dev/vayu_audio.c:75) */
	{ 143, 143, TLMM_TILE_SOUTH },  /* codec reset (bsd/dev/vayu_jack.c:13) */
};

/* ---- the sensor's own registers, by the names the trusted app logs itself ----------------------- */

#define GF_REG_CHIP_ID          0x0000          /* gf_hw_get_chip_id: four bytes */
#define GF_REG_CONFIG_IMAGE     0x005c          /* the IMAGE configuration, rewritten after the OTP check */
#define GF_REG_RESCAN           0x0068          /* rescan time and dummy column */

#define GF_SPI_WRITE            0xf0            /* bsd/dev/hakios.goodix.c:630-643 */
#define GF_SPI_READ             0xf1            /* bsd/dev/hakios.goodix.c:608-631 */
#define GF_FRAME_ADDR           2               /* the TA addresses a Milan register with 16 bits */
#define GF_FRAME_MAX            64              /* an OTP window is at most this */

/* ---- QSEECOM: the trusted app's door (mainline's qcom_scm.c:88-113: owner, service, command) ---- */

#define FP_SCM_64               (1ull << 30)
#define FP_SCM_OWNER_SIP        (2ull << 24)
#define FP_SCM_OWNER_TZ_APPS    (48ull << 24)
#define FP_SCM_OWNER_QSEE_OS    (50ull << 24)
#define FP_QSEE_SVC_INFO        6
#define FP_QSEE_SVC_APP_MGR     1
#define FP_QSEE_SVC_APP_SEND    0
#define FP_QSEE_CMD_INFO_VERSION 3
#define FP_QSEE_CMD_APP_LOOKUP  3
#define FP_QSEE_CMD_APP_SEND    1
#define FP_QSEE_RESULT_SUCCESS  0ull
#define FP_QSEE_RESULT_FAILURE  0xffffffffull
#define FP_QSEE_RES_TYPE_APP_ID 0xee01ull
#define FP_QSEE_VMID_TZ         1u              /* the secure world's VMID, as MEM_PROT_ASSIGN names it */
#define FP_QSEE_APP_NAME        "gfvayu"        /* the name libgf_ca.so asks for */

/*
 * The argument word: how many values, and which of them is memory TrustZone may read (and write).
 * The encoding is this tree's (bsd/dev/vayu_pas.c:1755-1762: the count in the low nibble, argument
 * i's type at bit 4 + 2 * i), with 0 a plain value and 2 a buffer.
 */
#define FP_SCM_COUNT(n)         ((uint64_t)(n))
#define FP_SCM_TYPE(i, t)       ((uint64_t)(t) << (4 + 2 * (i)))
#define FP_SCM_VAL              0ull
#define FP_SCM_BUF              2ull

#define FP_EVENTS               64              /* the ring read() drains */
#define FP_TA_REQ               2048            /* the request half of the shared page */
#define FP_TA_RSP               2048            /* the response half */

/* ---- the command table's rows: the TA's own names, payload sizes, dispatch code ----------------- */

struct vayu_fp_ta_row {
	const char *name;
	uint32_t req_max;
	uint32_t rsp_max;
	uint32_t code;
};

static struct vayu_fp_ta_row fp_ta_rows[VAYU_FP_TA_COUNT] = {
	[VAYU_FP_TA_GET_USER_ID] = { "gf_ta_get_user_id", 0, sizeof(struct vayu_fp_p_user) },
	[VAYU_FP_TA_PRE_ENROLL] = { "gf_ta_pre_enroll", 0, 0 },
	[VAYU_FP_TA_ENROLL] = { "gf_ta_enroll", sizeof(struct vayu_fp_q_enroll),
	    sizeof(struct vayu_fp_p_enroll) },
	[VAYU_FP_TA_POST_ENROLL] = { "gf_ta_post_enroll", sizeof(struct vayu_fp_q_group),
	    sizeof(struct vayu_fp_p_finger) },
	[VAYU_FP_TA_AUTHENTICATE] = { "gf_ta_authenticate", sizeof(struct vayu_fp_q_auth),
	    sizeof(struct vayu_fp_p_auth) },
	[VAYU_FP_TA_CANCEL] = { "gf_ta_cancel", 0, 0 },
	[VAYU_FP_TA_CANCEL_OPERATION] = { "gf_ta_cancel_operation", 0, 0 },
	[VAYU_FP_TA_GET_AUTH_ID] = { "gf_ta_get_auth_id", 0, sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_GET_LAST_IDENTIFY_ID] = { "gf_ta_get_last_identify_id", 0,
	    sizeof(struct vayu_fp_p_finger) },
	[VAYU_FP_TA_GET_ID_LIST] = { "gf_ta_get_id_list", sizeof(struct vayu_fp_q_id_list),
	    sizeof(struct vayu_fp_p_id_list) },
	[VAYU_FP_TA_GET_AUTHENTICATOR_VERSION] = { "gf_ta_get_authenticator_version", 0,
	    sizeof(struct vayu_fp_p_version) },
	[VAYU_FP_TA_SAVE] = { "gf_ta_save", sizeof(struct vayu_fp_q_slot), 0 },
	[VAYU_FP_TA_REMOVE] = { "gf_ta_remove", sizeof(struct vayu_fp_q_slot),
	    sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_SET_ACTIVE_GROUP] = { "gf_ta_set_active_group", sizeof(struct vayu_fp_q_active), 0 },
	[VAYU_FP_TA_ENUMERATE] = { "gf_ta_enumerate", sizeof(struct vayu_fp_q_group),
	    sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_SET_HMAC_KEY] = { "gf_ta_set_hmac_key", sizeof(struct vayu_fp_q_key), 0 },
	[VAYU_FP_TA_GET_HMAC_KEY] = { "gf_ta_get_hmac_key", 0, sizeof(struct vayu_fp_p_key) },
	[VAYU_FP_TA_GENERATE_64BIT_RAND] = { "gf_ta_generate_64bit_rand", 0,
	    sizeof(struct vayu_fp_p_rand) },
	[VAYU_FP_TA_DETECT_SENSOR] = { "gf_ta_detect_sensor", 0, sizeof(struct vayu_fp_p_sensor) },
	[VAYU_FP_TA_INIT_FINISHED] = { "gf_ta_init_finished", 0, 0 },
	[VAYU_FP_TA_AUTHENTICATE_FIDO] = { "gf_ta_authenticate_fido", sizeof(struct vayu_fp_q_auth),
	    sizeof(struct vayu_fp_p_auth) },
	[VAYU_FP_TA_SYNC_FINGER_LIST] = { "gf_ta_sync_finger_list", sizeof(struct vayu_fp_q_id_list),
	    sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_FIND_SLOT] = { "gf_ta_find_slot_for_finger", sizeof(struct vayu_fp_q_group),
	    sizeof(struct vayu_fp_p_finger) },
	[VAYU_FP_TA_SWITCH_FP_USER] = { "gf_ta_switch_fingerprint_user", sizeof(struct vayu_fp_q_value), 0 },
	[VAYU_FP_TA_LOAD_FINGER] = { "gf_ta_load_finger", sizeof(struct vayu_fp_q_slot), 0 },
	[VAYU_FP_TA_SAVE_AUTH_TOKEN] = { "gf_ta_save_auth_token", sizeof(struct vayu_fp_q_slot), 0 },
	[VAYU_FP_TA_LOAD_AUTH_TOKEN] = { "gf_ta_load_auth_token", sizeof(struct vayu_fp_q_slot),
	    sizeof(struct vayu_fp_p_auth) },
	[VAYU_FP_TA_UPDATE_STITCH] = { "gf_ta_update_stitch", sizeof(struct vayu_fp_q_value), 0 },
	[VAYU_FP_TA_SET_SAFE_CLASS] = { "gf_ta_set_safe_class", sizeof(struct vayu_fp_q_value), 0 },
	[VAYU_FP_TA_NAVIGATE] = { "gf_ta_navigate", sizeof(struct vayu_fp_q_nav),
	    sizeof(struct vayu_fp_p_nav) },
	[VAYU_FP_TA_NAV_COMPLETE] = { "gf_ta_navigate_complete", sizeof(struct vayu_fp_q_nav), 0 },
	[VAYU_FP_TA_NAV_STOP] = { "gf_ta_stop_navigation", 0, 0 },
	[VAYU_FP_TA_DETECT_NAV_EVENT] = { "gf_ta_detect_nav_event", 0, sizeof(struct vayu_fp_p_nav) },
	[VAYU_FP_TA_SCREEN_ON] = { "gf_ta_screen_on", 0, 0 },
	[VAYU_FP_TA_SCREEN_OFF] = { "gf_ta_screen_off", 0, 0 },
	[VAYU_FP_TA_LOCKOUT] = { "gf_ta_lockout", 0, 0 },
	[VAYU_FP_TA_PAUSE_ENROLL] = { "gf_ta_pause_enroll", 0, 0 },
	[VAYU_FP_TA_CANCEL_SWIPE_ENROLL] = { "gf_ta_cancel_swipe_enroll", 0, 0 },
	[VAYU_FP_TA_ENABLE_FP_MODULE] = { "gf_ta_enable_fingerprint_module",
	    sizeof(struct vayu_fp_q_enable), 0 },
	[VAYU_FP_TA_ENABLE_FF_FEATURE] = { "gf_ta_enable_ff_feature", sizeof(struct vayu_fp_q_enable), 0 },
	[VAYU_FP_TA_CAMERA_CAPTURE] = { "gf_ta_camera_capture", sizeof(struct vayu_fp_q_value), 0 },
	[VAYU_FP_TA_GET_DEVICE_INFO] = { "gf_ta_get_device_info", 0, sizeof(struct vayu_fp_p_device) },
	[VAYU_FP_TA_AUTHENTICATE_FINISH] = { "gf_ta_authenticate_finish", 0,
	    sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_TEST_PRE_GET_VERSION] = { "gf_ta_test_pre_get_version", 0, 0 },
	[VAYU_FP_TA_TEST_GET_VERSION] = { "gf_ta_test_get_version", 0,
	    sizeof(struct vayu_fp_p_test_version) },
	[VAYU_FP_TA_TEST_SPI] = { "gf_ta_test_spi", sizeof(struct vayu_fp_q_spi),
	    sizeof(struct vayu_fp_p_spi) },
	[VAYU_FP_TA_TEST_SPI_RW] = { "gf_ta_test_spi_rw", sizeof(struct vayu_fp_q_spi),
	    sizeof(struct vayu_fp_p_spi) },
	[VAYU_FP_TA_TEST_SPI_TRANSFER] = { "gf_ta_test_spi_transfer", sizeof(struct vayu_fp_q_image),
	    sizeof(struct vayu_fp_p_data) },
	[VAYU_FP_TA_TEST_SPI_PERFORMANCE] = { "gf_ta_test_spi_performance",
	    sizeof(struct vayu_fp_q_value), sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_TEST_INTERRUPT_PIN] = { "gf_ta_test_interrupt_pin", sizeof(struct vayu_fp_q_value),
	    sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_TEST_RESET_PIN1] = { "gf_ta_test_reset_pin1", sizeof(struct vayu_fp_q_value), 0 },
	[VAYU_FP_TA_TEST_RESET_PIN2] = { "gf_ta_test_reset_pin2", sizeof(struct vayu_fp_q_value), 0 },
	[VAYU_FP_TA_TEST_POLLING_IMAGE] = { "gf_ta_test_polling_image", sizeof(struct vayu_fp_q_image),
	    sizeof(struct vayu_fp_p_image) },
	[VAYU_FP_TA_TEST_SENSOR_VALIDITY] = { "gf_ta_test_sensor_validity", 0,
	    sizeof(struct vayu_fp_p_device) },
	[VAYU_FP_TA_TEST_BAD_POINT] = { "gf_ta_test_bad_point", sizeof(struct vayu_fp_q_image),
	    sizeof(struct vayu_fp_p_data) },
	[VAYU_FP_TA_TEST_PIXEL_OPEN_STEP1] = { "gf_ta_test_pixel_open_step1", 0,
	    sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_TEST_PIXEL_OPEN_FINISH] = { "gf_ta_test_pixel_open_finish", 0,
	    sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_TEST_DRIVER_CMD] = { "gf_ta_test_driver_cmd", sizeof(struct vayu_fp_q_driver),
	    sizeof(struct vayu_fp_p_data) },
	[VAYU_FP_TA_TEST_SET_CONFIG] = { "gf_ta_test_set_config", sizeof(struct vayu_fp_q_driver),
	    sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_TEST_REAL_TIME_DATA] = { "gf_ta_test_real_time_data", sizeof(struct vayu_fp_q_image),
	    sizeof(struct vayu_fp_p_image) },
	[VAYU_FP_TA_TEST_BMP_DATA] = { "gf_ta_test_bmp_data", sizeof(struct vayu_fp_q_image),
	    sizeof(struct vayu_fp_p_image) },
	[VAYU_FP_TA_TEST_DATA_NOISE] = { "gf_ta_test_data_noise", sizeof(struct vayu_fp_q_image),
	    sizeof(struct vayu_fp_p_image) },
	[VAYU_FP_TA_TEST_DATA_NOISE_BASE] = { "gf_ta_test_data_noise_base",
	    sizeof(struct vayu_fp_q_image), sizeof(struct vayu_fp_p_image) },
	[VAYU_FP_TA_TEST_PIXEL_OPEN] = { "gf_ta_test_pixel_open", sizeof(struct vayu_fp_q_image),
	    sizeof(struct vayu_fp_p_image) },
	[VAYU_FP_TA_TEST_MEMORY_CHECK] = { "gf_ta_test_memory_check", 0, sizeof(struct vayu_fp_p_data) },
	[VAYU_FP_TA_TEST_UNTRUSTED_ENROLL] = { "gf_ta_test_untrusted_enroll",
	    sizeof(struct vayu_fp_q_enroll), sizeof(struct vayu_fp_p_enroll) },
	[VAYU_FP_TA_TEST_UNTRUSTED_AUTHENTICATE] = { "gf_ta_test_untrusted_authenticate",
	    sizeof(struct vayu_fp_q_auth), sizeof(struct vayu_fp_p_auth) },
	[VAYU_FP_TA_TEST_UNTRUSTED_REMOVE] = { "gf_ta_test_untrusted_remove",
	    sizeof(struct vayu_fp_q_group), sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_TEST_UNTRUSTED_PAUSE_ENROLL] = { "gf_ta_test_untrusted_pause_enroll", 0, 0 },
	[VAYU_FP_TA_TEST_PRIOR_CANCEL] = { "gf_ta_test_prior_cancel", 0, 0 },
	[VAYU_FP_TA_TEST_CANCEL] = { "gf_ta_test_cancel", 0, 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_INIT] = { "gf_ta_test_frr_far_init", sizeof(struct vayu_fp_q_value), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_PREPROCESS_INIT] = { "gf_ta_test_frr_far_preprocess_init",
	    sizeof(struct vayu_fp_q_value), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_LOAD_GROUP_FINGER] = { "gf_ta_test_frr_far_load_group_finger",
	    sizeof(struct vayu_fp_q_frr), sizeof(struct vayu_fp_p_value) },
	[VAYU_FP_TA_TEST_FRR_FAR_RECORD_CALIBRATION] = { "gf_ta_test_frr_far_record_calibration",
	    sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_RECORD_ENROLL] = { "gf_ta_test_frr_far_record_enroll",
	    sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_RECORD_AUTHENTICATE] = { "gf_ta_test_frr_far_record_authenticate",
	    sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_RECORD_AUTHENTICATE_FINISH] =
	    { "gf_ta_test_frr_far_record_authenticate_finish", sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_PLAY_CALIBRATION] = { "gf_ta_test_frr_far_play_calibration",
	    sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_PLAY_ENROLL] = { "gf_ta_test_frr_far_play_enroll",
	    sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_PLAY_AUTHENTICATE] = { "gf_ta_test_frr_far_play_authenticate",
	    sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_ENROLL_FINISH] = { "gf_ta_test_frr_far_enroll_finish",
	    sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_SAVE] = { "gf_ta_test_frr_far_save", sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_SAVE_GROUP_FINGER] = { "gf_ta_test_frr_far_save_group_finger",
	    sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_REMOVE] = { "gf_ta_test_frr_far_remove", sizeof(struct vayu_fp_q_frr), 0 },
	[VAYU_FP_TA_TEST_FRR_FAR_CANCEL] = { "gf_ta_test_frr_far_cancel", 0, 0 },
};

/* ---- configuration, all from boot-args --------------------------------------------------------- */

static uint32_t fp_level;                       /* vayu_fp_real */
static uint64_t fp_se_phys = 0x88c000;          /* the device tree's spi@88c000 */
static uint64_t fp_se_size = 0x4000;
static uint64_t fp_wrap_phys = FP_WRAPPER_PHYS;
static uint32_t fp_spi_hz;                      /* 0: leave the divider as found */
static uint32_t fp_gpio_reset = 37;             /* goodix,gpio-reset */
static uint32_t fp_gpio_irq = 120;              /* goodix,gpio-irq */
static uint64_t fp_rst_tile;                    /* vayu_fp_rst_tile: 0 = resolve it */
static uint64_t fp_irq_tile;
static uint32_t fp_tile_v2;                     /* vayu_fp_tile_v2: all ones is not an answer */
static uint32_t fp_rst;
static uint32_t fp_pwr;                         /* vayu_fp_pwr=1: vote pm8150_l17 (ldoa17) 3000 mV via RPMh */                         /* vayu_fp_rst: pulse the reset pin */
static uint32_t fp_dummy = 1;                   /* dummy bytes in a Milan read frame */
static uint32_t fp_otp_addr;                    /* 0: the TA reads the OTP, not us */
static uint32_t fp_otp_len;
static uint32_t fp_chip_type;                   /* vayu_fp_chip_type */
static uint32_t fp_ta_on;                       /* vayu_fp_ta */
static uint32_t fp_ta_app_id_arg;               /* vayu_fp_ta_app_id */
static uint32_t fp_bio_ta;                      /* vayu_fp_bio_ta: the bio face starts the TA */
static uint32_t fp_tz_only;                     /* vayu_fp_tz_only: skip TZ-owned QUPv3 0x88c000/0x8c0000 MMIO */
static uint32_t fp_irq_poll_us = 2000;          /* the line's sampling period */
static uint32_t fp_pause = 2000;                /* before the probe, for the log */
static uint32_t fp_auth_settle;                 /* vayu_fp_auth_settle=1: cancel + wait IRQ low between touches */
static uint32_t fp_auth_retry;                  /* vayu_fp_auth_retry=1: keep armed on 1064/1094, EIO on other codes */
static uint32_t fp_auth_capture_us;             /* vayu_fp_auth_capture_us=N (default 0): hold N us after IRQ edge */
static uint32_t fp_gf_op_id_on;                 /* vayu_fp_gf_op_id=1 (default 0): monotonic operation_id per AUTH */
static uint64_t fp_gf_op_id;
static uint32_t fp_auth_owner_on;               /* vayu_fp_auth_owner=1: single auth owner pid */
static uint32_t fp_enroll_rem;                  /* vayu_fp_enroll_rem=1: track enroll done via TA rem */
static uint32_t fp_btn_guard;                   /* vayu_fp_btn_guard=1: enroll, =2: +short Lock Screen auth IRQ guard */
/* F45-01: opt-in vayu_fp_f45 / vayu_f45 state */
static struct vayu_fp_f45_cfg fp_f45_cfg;
static struct vayu_fp_f45_fdt_guard fp_f45_fdt;
static bool fp_f45_fdt_inited;
/* F46_15_I16_FIXES */
static struct vayu_f46_15_fp_fdt_guard fp_f46_fdt;
static bool fp_f46_fdt_inited;
static bool fp_f46_recal_pending;
static uint32_t fp_qual_retry;                  /* f37/f38: =1 -ENOENT, =2 internal retry + -EAGAIN on quality err */
/* n06-f38: vayu_fp_sleep_fix */
static uint32_t fp_sleep_fix;                   /* f38 (vayu_fp_sleep_fix=1): 15ms sleep poll, wake boost, cancel gen, AUTH_START recovery */
static uint64_t fp_enroll_guard_until_us;
static volatile uint64_t fp_auth_guard_until_us;
static volatile uint32_t fp_gf_cancel_gen;
static uint32_t fp_ids_cache[VAYU_FP_MAX_FINGERS];
static uint32_t fp_ids_cache_cnt;
static bool     fp_ids_cache_valid;
extern bool vayu_cpufreq_display_is_off(void);
extern void vayu_cpufreq_bio_wake(void);

/* ---- the driver's state ------------------------------------------------------------------------ */

static LCK_GRP_DECLARE(fp_lock_group, "vayu-fp");
static LCK_MTX_DECLARE(fp_lock_storage, &fp_lock_group);
static lck_mtx_t *const fp_lock = &fp_lock_storage;
/*
 * One command at a time into the trustlet. The request and the answer of every command live in the
 * one page below, so two clients that both talk -- BiometricKit's daemon through /dev/vayu-fp and the
 * kernel's own IOKit client (iokit/Kernel/MiniAppleBiometric.cpp) through vayu_fp_sensor_*() -- would
 * otherwise write each other's header and payload into the same page and hand the secure world a
 * mixture of two requests. The lock is taken for one command and released before the answer is used,
 * and it is also what the bring-up of the client is ordered by.
 */
static LCK_GRP_DECLARE(fp_cmd_lock_group, "vayu-fp-cmd");
static LCK_MTX_DECLARE(fp_cmd_lock_storage, &fp_cmd_lock_group);
static lck_mtx_t *const fp_cmd_lock = &fp_cmd_lock_storage;
/* The client inside a multi-step operation of the biometrics face (an enrolment), by pid: another
 * client is refused rather than interleaved into the trustlet's own state machine. */
static int fp_bio_owner;
static int fp_auth_owner;
/* What the last id list said, in the units VAYU_FP_IOC_BIO_INFO reports. */
static uint32_t fp_bio_enrolled;

static struct {
	/* the bus */
	vm_offset_t se;
	vm_offset_t wrapper;
	uint32_t tx_depth;
	uint32_t tx_width;
	uint32_t rx_depth;
	uint32_t pack_words;
	uint32_t spi_hz;                        /* what the divider says now */
	uint32_t fw_revision;
	bool configured;
	/* the pins */
	vm_offset_t rst_pin;
	vm_offset_t irq_pin;
	int irq_line;                           /* the level the sampler saw last, -1: unknown */
	/* the trusted app */
	uint8_t *page;                          /* one page: request at +0, response at +FP_TA_REQ */
	uint64_t page_phys;
	uint32_t app_id;
	bool ta_ready;
	bool ta_tried;                          /* the client was asked for once: the log says what came of it */
	/* what the sensor is */
	struct vayu_fp_chip chip;
	/* the device */
	bool open;
	bool bio_open;                          /* the kernel's own client has the sensor */
	bool bio_seen;                          /* the first command of the biometrics face is in the log */
	struct selinfo rsel;
	struct vayu_fp_event ring[FP_EVENTS];
	uint32_t ev_head;
	uint32_t ev_count;
	uint64_t ev_seq;
	uint64_t ev_dropped;
	uint64_t reads;
	uint64_t xfers;
	uint64_t xfer_faults;
	uint64_t ta_calls;
	/* the run */
	bool leaving;
} fp;

static uint8_t fp_tx[GF_FRAME_MAX + 16];
static uint8_t fp_rx[GF_FRAME_MAX + 16];

/* ---- output: one line to the kernel's log and to the loader's, as the rest of this tree does ---- */

static int fp_say(const char *format, ...) __printflike(1, 2);

static int
fp_say(const char *format, ...)
{
	char text[400], line[420];
	va_list list;

	va_start(list, format);
	vsnprintf(text, sizeof(text), format, list);
	va_end(list);
	snprintf(line, sizeof(line), "vayu-fp: %s", text);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {
		return printf("%s", line);
	}
	return 0;
}

/* ---- small helpers ---------------------------------------------------------------------------- */

static inline uint32_t
se_rd(uint32_t offset)
{
	return *(volatile uint32_t *)(fp.se + offset);
}

static inline void
se_wr(uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(fp.se + offset) = value;
}

static uint64_t
fp_now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

static const char *
fp_op_name(uint32_t op)
{
	if (op >= VAYU_FP_TA_COUNT || fp_ta_rows[op].name == NULL) {
		return "?";
	}
	return fp_ta_rows[op].name;
}

/* ---- the two control pins --------------------------------------------------------------------- */

/* The tile fp_pin_tiles[] names this pin's, or 0 if that table does not know it. */
static uint32_t
fp_pin_tile_documented(uint32_t pin)
{
	for (size_t i = 0; i < sizeof(fp_pin_tiles) / sizeof(fp_pin_tiles[0]); i++) {
		if (pin >= fp_pin_tiles[i].first && pin <= fp_pin_tiles[i].last) {
			return fp_pin_tiles[i].tile;
		}
	}
	return 0;
}

/*
 * The tile of a pin the table does not name, found by reading: its block exists in one tile and the
 * other three answer 0 (see the header). Only a single non-zero answer is accepted -- the caller
 * writes nothing for a pin whose place two tiles or no tile claim. With vayu_fp_tile_v2=1 a window
 * that answers all ones is a window with nothing behind it and is not an answer either.
 */
static uint32_t
fp_pin_tile_scan(uint32_t pin, const char *what)
{
	static const uint32_t tiles[] = {
		TLMM_TILE_WEST, TLMM_TILE_EAST, TLMM_TILE_NORTH, TLMM_TILE_SOUTH,
	};
	uint32_t hits = 0;
	uint32_t found = 0;

	for (size_t i = 0; i < sizeof(tiles) / sizeof(tiles[0]); i++) {
		vm_offset_t block = ml_io_map((vm_offset_t)(tiles[i] + TLMM_PIN_STRIDE * pin),
		    (vm_size_t)TLMM_PIN_STRIDE);
		uint32_t cfg, io;

		if (block == 0) {
			fp_say("%s: GPIO %u: the tile at %#x could not be mapped\n", what, pin, tiles[i]);
			continue;
		}
		cfg = *(volatile uint32_t *)(block + TLMM_CFG_OFF);
		io = *(volatile uint32_t *)(block + TLMM_IO_OFF);
		fp_say("%s: GPIO %u: tile %#x: cfg %#x, io %#x\n", what, pin, tiles[i], cfg, io);
		if (cfg != 0 && (fp_tile_v2 == 0 || cfg != 0xffffffffu)) {
			hits++;
			found = tiles[i];
		}
	}
	if (hits == 1) {
		fp_say("%s: GPIO %u: its tile is %#x, read out of the four (nothing was written)\n", what,
		    pin, found);
		return found;
	}
	fp_say("%s: GPIO %u: %s; vayu_fp_%s_tile names the tile by hand, and until it does the pin is "
	    "left alone\n", what, pin, hits == 0 ? "no tile answers for this pin" :
	    "more than one tile answers for this pin", what);
	return 0;
}

/* The tile of a pin: the boot-arg, else fp_pin_tiles[], else the read-only scan. */
static uint64_t
fp_pin_tile(uint32_t pin, uint64_t asked, const char *what)
{
	uint32_t documented = fp_pin_tile_documented(pin);

	if (asked != 0) {
		if (documented != 0 && documented != asked) {
			fp_say("%s: GPIO %u: vayu_fp_%s_tile asks for %#llx and the pin's own table says "
			    "%#x; neither is used and the pin is left alone\n", what, pin, what,
			    (unsigned long long)asked, documented);
			return 0;
		}
		return asked;
	}
	if (documented != 0) {
		fp_say("%s: GPIO %u: its tile is %#x (from the pin table)\n", what, pin, documented);
		return documented;
	}
	return fp_pin_tile_scan(pin, what);
}

/* One pin's TLMM block: its tile + 0x1000 * pin. */
static vm_offset_t
fp_pin_map(uint64_t tile, uint32_t pin, const char *what)
{
	if (tile == 0) {
		fp_say("%s: GPIO %u: no TLMM tile for this pin, so it is not mapped\n", what, pin);
		return 0;
	}
	return ml_io_map((vm_offset_t)(tile + TLMM_PIN_STRIDE * pin), TLMM_PIN_STRIDE);
}

static void
fp_pin_report(const char *what, vm_offset_t block, uint32_t pin)
{
	uint32_t cfg, io;

	if (block == 0) {
		return;
	}
	cfg = *(volatile uint32_t *)(block + TLMM_CFG_OFF);
	io = *(volatile uint32_t *)(block + TLMM_IO_OFF);
	fp_say("%s: GPIO %u: cfg %#x (pull %u, function %u, drive %u, output %u), io %#x (level %u)\n",
	    what, pin, cfg, cfg & TLMM_CFG_PULL_MASK, (cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK,
	    (cfg >> TLMM_CFG_DRIVE_SHIFT) & TLMM_CFG_DRIVE_MASK, (cfg & TLMM_CFG_OE) != 0, io,
	    io & TLMM_IO_IN);
}

/*
 * The one GPIO write in this file, and only with vayu_fp_rst=1: the reset pin's cfg output-enable
 * bit and io output bit, the vendor's sequence (platform.c:118-128: low 3 ms, high, then 10 ms),
 * with both registers put back exactly as they were found. A pin the vendor has muxed to some
 * other function is not driven: the text says so and nothing is written.
 */
static bool
fp_reset_pulse(void)
{
	uint32_t cfg, io;

	if (fp_rst == 0 || fp.rst_pin == 0) {
		return false;
	}
	cfg = *(volatile uint32_t *)(fp.rst_pin + TLMM_CFG_OFF);
	if (((cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK) != 0) {
		fp_say("reset: GPIO %u is muxed to function %u, not to a plain GPIO; no write is made\n",
		    fp_gpio_reset, (cfg >> TLMM_CFG_FUNC_SHIFT) & TLMM_CFG_FUNC_MASK);
		return false;
	}
	io = *(volatile uint32_t *)(fp.rst_pin + TLMM_IO_OFF);
	*(volatile uint32_t *)(fp.rst_pin + TLMM_CFG_OFF) = cfg | TLMM_CFG_OE;
	*(volatile uint32_t *)(fp.rst_pin + TLMM_IO_OFF) = io & ~TLMM_IO_OUT;
	delay(3000);
	*(volatile uint32_t *)(fp.rst_pin + TLMM_IO_OFF) = io | TLMM_IO_OUT;
	delay(10000);
	if (fp_rst >= 2) {
		fp_say("reset: GPIO %u pulsed (low 3 ms, high 10 ms) and KEPT HIGH (vayu_fp_rst=%u, cfg %#x io %#x)\n",
		    fp_gpio_reset, fp_rst, cfg | TLMM_CFG_OE, io | TLMM_IO_OUT);
		return true;
	}
	*(volatile uint32_t *)(fp.rst_pin + TLMM_IO_OFF) = io;
	*(volatile uint32_t *)(fp.rst_pin + TLMM_CFG_OFF) = cfg;
	fp_say("reset: GPIO %u pulsed (low 3 ms, high 10 ms); cfg %#x and io %#x put back\n",
	    fp_gpio_reset, cfg, io);
	return true;
}

/* ---- the SE: cancel then abort, configure, one polled full-duplex transfer ---------------------- */

/*
 * mainline's stop sequence (spi-geni-qcom.c:152-225, as bsd/dev/vayu_ir.c:266-337): cancel, and if
 * the sequencer does not step, abort. No logging and no sleeping: vayu_fp_quiesce() runs this with
 * interrupts off.
 */
static int
fp_se_stop(uint32_t timeout_us)
{
	uint64_t deadline;
	uint32_t status;

	se_wr(SE_GENI_TX_WATERMARK, 0);
	se_wr(SE_GENI_RX_WATERMARK, 0);
	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);

	se_wr(SE_GENI_M_CMD_CTRL, M_CMD_CANCEL);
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

	se_wr(SE_GENI_M_CMD_CTRL, M_CMD_ABORT);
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

/* 8-bit SPI words, MSB first: the values the vendor's se_get_packing_config() gives for bpw=8
 * (bsd/dev/vayu_qup_spi.c:2236-2270). */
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
	se_wr(SE_GENI_BYTE_GRAN, 8 / 16);       /* 0: four 8-bit words per FIFO word */
}

/*
 * What bsd/dev/vayu_qup_spi.c:2400-2517 does at probe time, for this SE: the protocol must already
 * be SPI (XBL loads that firmware before UEFI, and XNU cannot), the FIFO geometry comes from
 * SE_HW_PARAM_0/1, and the mode is SPI mode 0 with 8-bit words in FIFO mode. The clock divider is
 * written only when vayu_fp_spi_hz is given: otherwise the loader's divider is reported and left
 * alone, because it is the one thing here that could change what the secure world expects.
 */
static bool
fp_se_configure(void)
{
	uint32_t fw, proto, div;

	fw = se_rd(GENI_FW_REVISION_RO);
	proto = (fw & FW_REV_PROTOCOL_MSK) >> FW_REV_PROTOCOL_SHFT;
	fp.fw_revision = fw;
	if (proto != SE_PROTO_SPI) {
		fp_say("the SE is not in SPI mode (protocol %u, not %u): its protocol firmware is "
		    "loaded before UEFI and XNU cannot load it\n", proto, SE_PROTO_SPI);
		return false;
	}

	fp.tx_width = (se_rd(SE_HW_PARAM_0) & TX_FIFO_WIDTH_MSK) >> TX_FIFO_WIDTH_SHFT;
	fp.tx_depth = (se_rd(SE_HW_PARAM_0) & TX_FIFO_DEPTH_MSK) >> TX_FIFO_DEPTH_SHFT;
	fp.rx_depth = (se_rd(SE_HW_PARAM_1) & RX_FIFO_DEPTH_MSK) >> RX_FIFO_DEPTH_SHFT;
	if (fp.tx_width == 0 || fp.tx_depth == 0 || fp.rx_depth == 0) {
		fp_say("the FIFO parameters are zero (%#x/%#x): the SE is not answering\n",
		    se_rd(SE_HW_PARAM_0), se_rd(SE_HW_PARAM_1));
		return false;
	}
	fp.pack_words = fp.tx_width / 8;
	if (fp.pack_words < 1) {
		fp.pack_words = 1;
	} else if (fp.pack_words > 4) {
		fp.pack_words = 4;
	}
	fp_say("se: fw %#x (protocol %u, version %u), tx %u words x %u bits, rx %u words, "
	    "fifo_if_disable %u\n", fw, proto, fw & FW_REV_VERSION_MSK, fp.tx_depth, fp.tx_width,
	    fp.rx_depth, se_rd(GENI_IF_FIFO_DISABLE_RO) & 1);

	if ((se_rd(SE_GENI_STATUS) & M_ACTIVE) != 0) {
		int how = fp_se_stop(STOP_TIMEOUT_US);

		fp_say("a command was left active by an earlier run (status %#x); stopped by %s\n",
		    se_rd(SE_GENI_STATUS), how == 1 ? "cancel" : how == 2 ? "abort" : "neither");
		if (how == 0) {
			return false;
		}
	}

	/* geni_se_init()'s openings: the common CGC, the output mux, FIFO mode, the IRQ enables. */
	se_wr(GENI_CGC_CTRL, se_rd(GENI_CGC_CTRL) | GENI_CGC_DEFAULT);
	se_wr(SE_DMA_GENERAL_CFG, se_rd(SE_DMA_GENERAL_CFG) | DMA_CGC_DEFAULT);
	se_wr(GENI_OUTPUT_CTRL, 0x7f);
	se_wr(GENI_FORCE_DEFAULT, 1);
	se_wr(SE_IRQ_EN, se_rd(SE_IRQ_EN) | SE_IRQ_BITS);
	se_wr(SE_GENI_DMA_MODE_EN, se_rd(SE_GENI_DMA_MODE_EN) & ~DMA_MODE_EN);
	se_wr(SE_GSI_EVENT_EN, 0);
	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_GENI_S_IRQ_CLEAR, 0xffffffffu);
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
	fp_packing(fp.pack_words);

	if (fp_spi_hz != 0) {
		div = (XO_HZ + fp_spi_hz - 1) / fp_spi_hz;      /* vendor get_spi_clk_cfg() */
		if (div < 1) {
			div = 1;
		}
		se_wr(SE_GENI_CLK_SEL, 0);
		se_wr(GENI_SER_M_CLK_CFG, (div << SER_CLK_DIV_SHFT) | SER_CLK_EN);
		fp_say("se clock: 19.2 MHz / %u = %u Hz (vayu_fp_spi_hz=%u)\n", div, XO_HZ / div,
		    fp_spi_hz);
	}
	div = (se_rd(GENI_SER_M_CLK_CFG) >> SER_CLK_DIV_SHFT) & SER_CLK_DIV_MSK;
	fp.spi_hz = (div != 0 && (se_rd(GENI_SER_M_CLK_CFG) & SER_CLK_EN) != 0) ? XO_HZ / div : 0;
	fp_say("se clock now: M_CLK_CFG %#x, divider %u, %u Hz%s\n", se_rd(GENI_SER_M_CLK_CFG), div,
	    fp.spi_hz, fp_spi_hz == 0 ? " (left as the loader left it)" : "");

	se_wr(SE_GENI_RX_WATERMARK, 0);
	se_wr(SE_GENI_RX_RFR_WATERMARK, fp.rx_depth > 2 ? fp.rx_depth - 2 : 0);
	fp.configured = true;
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

/* The budget for one transfer: twice its duration at the SE clock, plus the interrupt's slack. */
static uint64_t
fp_xfer_budget(uint32_t length)
{
	uint32_t hz = fp.spi_hz != 0 ? fp.spi_hz : 1000000u;

	return ((uint64_t)length * 8u * 1000000u / hz) * 2u + 50000u;
}

/*
 * One polled full-duplex transfer, as bsd/dev/vayu_qup_spi.c:2538-2704 does it: the two lengths,
 * M_CMD0 = SPI_FULL_DUPLEX, the TX FIFO fed as it drains, the RX FIFO drained as it fills, and
 * M_CMD_DONE ends it. The caller holds fp_lock. A timeout or an error runs cancel-then-abort.
 */
static int
fp_xfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	uint32_t tx_sent = 0, rx_got = 0, polls = 0;
	uint64_t deadline;
	bool ok = false;

	if (!fp.configured || length == 0 || length > SPI_TRANS_LEN_MSK) {
		return EINVAL;
	}
	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_GENI_TX_WATERMARK, 0);
	se_wr(SE_GENI_RX_WATERMARK, 0);
	se_wr(SE_SPI_TX_TRANS_LEN, length & SPI_TRANS_LEN_MSK);
	se_wr(SE_SPI_RX_TRANS_LEN, length & SPI_TRANS_LEN_MSK);

	deadline = fp_now_us() + fp_xfer_budget(length);
	se_wr(SE_GENI_M_CMD0, SPI_FULL_DUPLEX << M_OPCODE_SHFT);

	for (;;) {
		uint32_t irq = se_rd(SE_GENI_M_IRQ_STATUS);
		uint32_t rx_words, room;

		polls++;
		if ((irq & M_ERRORS) != 0) {
			fp_say("xfer: the SE reported %#x (status %#x, tx %u/%u, rx %u/%u); cancelling\n",
			    irq, se_rd(SE_GENI_STATUS), tx_sent, length, rx_got, length);
			fp_se_stop(STOP_TIMEOUT_US);
			break;
		}

		rx_words = se_rd(SE_GENI_RX_FIFO_STATUS) & FIFO_WC_MSK;
		while (rx_words > 0 && rx_got < length) {
			uint32_t word = se_rd(SE_GENI_RX_FIFOn);
			uint32_t bytes = length - rx_got < fp.pack_words ? length - rx_got :
			    fp.pack_words;

			if (rx != NULL) {
				fp_bytes_from_word(word, rx, rx_got, bytes);
			}
			rx_got += bytes;
			rx_words--;
		}

		if (tx != NULL && tx_sent < length) {
			uint32_t used = se_rd(SE_GENI_TX_FIFO_STATUS) & FIFO_WC_MSK;

			room = used < fp.tx_depth ? fp.tx_depth - used : 0;
			while (room > 0 && tx_sent < length) {
				uint32_t bytes = length - tx_sent < fp.pack_words ? length - tx_sent :
				    fp.pack_words;

				se_wr(SE_GENI_TX_FIFOn, fp_word_from_bytes(tx, tx_sent, bytes));
				tx_sent += bytes;
				room--;
			}
		}

		if ((irq & M_CMD_DONE) != 0) {
			rx_words = se_rd(SE_GENI_RX_FIFO_STATUS) & FIFO_WC_MSK;
			while (rx_words > 0 && rx_got < length) {
				uint32_t word = se_rd(SE_GENI_RX_FIFOn);
				uint32_t bytes = length - rx_got < fp.pack_words ? length - rx_got :
				    fp.pack_words;

				if (rx != NULL) {
					fp_bytes_from_word(word, rx, rx_got, bytes);
				}
				rx_got += bytes;
				rx_words--;
			}
			ok = rx == NULL || rx_got == length;
			break;
		}

		if (fp_now_us() >= deadline) {
			fp_say("xfer: no answer within %llu us (irq %#x, status %#x, tx %u/%u, "
			    "rx %u/%u); cancelling\n",
			    (unsigned long long)fp_xfer_budget(length), irq, se_rd(SE_GENI_STATUS),
			    tx_sent, length, rx_got, length);
			fp_se_stop(STOP_TIMEOUT_US);
			break;
		}
		if ((polls & 0x3ffu) == 0) {
			delay(1);
		}
	}

	se_wr(SE_GENI_TX_WATERMARK, 0);
	se_wr(SE_GENI_RX_WATERMARK, 0);
	se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	return ok ? 0 : EIO;
}

/* ---- the sensor's own bus: Goodix's frame around this chip's 16-bit registers ------------------- */

/*
 * Read: 0xf1, the address's two bytes (high first), vayu_fp_dummy bytes of clocks, then the data.
 * The command byte and the address order are the framing this tree already has for Goodix silicon
 * (bsd/dev/hakios.goodix.c:608-643, whose write form is the same frame with 0xf0 and the data in
 * place of the clocks); the TA addresses a Milan register with 16 bits ("[gf_milan] READ 0x%04x"),
 * so how many clocks sit behind that shorter address is vayu_fp_dummy, and nothing here pretends to
 * know better. There is no write half in this file on purpose: the sensor's registers, 0x005C and
 * 0x0068 included, are the TA's to write, and this driver does not write them behind its back.
 */
static int
fp_milan_read(uint16_t address, uint8_t *data, uint32_t length)
{
	uint32_t header = 1 + GF_FRAME_ADDR + fp_dummy;
	uint32_t total = header + length;
	int error;

	if (length == 0 || total > sizeof(fp_tx)) {
		return EINVAL;
	}
	fp_tx[0] = GF_SPI_READ;
	fp_tx[1] = (uint8_t)(address >> 8);
	fp_tx[2] = (uint8_t)(address & 0xff);
	for (uint32_t i = 0; i < fp_dummy; i++) {
		fp_tx[3 + i] = 0xff;
	}
	memset(fp_tx + header, 0, length);
	error = fp_xfer(fp_tx, fp_rx, total);
	fp.xfers++;
	if (error != 0) {
		return error;
	}
	memcpy(data, fp_rx + header, length);
	return 0;
}

/* The chip id at register 0x0000: four bytes, the first one in bits 31:24 as the TA prints them. */
static int
fp_milan_chip_id(uint32_t *id)
{
	uint8_t bytes[4];
	int error = fp_milan_read(GF_REG_CHIP_ID, bytes, sizeof(bytes));

	if (error != 0) {
		return error;
	}
	*id = (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
	return 0;
}

/*
 * The OTP window, when one was given: its bytes, and the 16-bit sum Goodix's blocks end with (the
 * same check bsd/dev/hakios.goodix.c:645-660 makes of the touch panel's blocks; all zeros or all
 * ones is no answer at all). What the bytes mean inside is the TA's business (its otp_info), which
 * is why the window's address is a boot-argument and its contents are published, not interpreted.
 */
static int
fp_milan_otp(void)
{
	uint32_t length = fp_otp_len;
	uint32_t sum = 0;
	bool blank = true;
	int error;

	if (length == 0) {
		return 0;
	}
	if (length < 4) {
		return EINVAL;
	}
	if (length > VAYU_FP_OTP_MAX) {
		length = VAYU_FP_OTP_MAX;
	}
	error = fp_milan_read((uint16_t)fp_otp_addr, fp.chip.fc_otp, length);
	if (error != 0) {
		fp_say("otp: the window at %#x (%u bytes) could not be read: %d\n", fp_otp_addr, length,
		    error);
		return error;
	}
	for (uint32_t i = 0; i < length - 2; i++) {
		sum += fp.chip.fc_otp[i];
		blank &= fp.chip.fc_otp[i] == 0 || fp.chip.fc_otp[i] == 0xff;
	}
	fp.chip.fc_otp_len = length;
	fp.chip.fc_otp_crc = fp.chip.fc_otp[length - 2] | fp.chip.fc_otp[length - 1] << 8;
	fp.chip.fc_otp_crc_ok = !blank && (uint16_t)sum == (uint16_t)fp.chip.fc_otp_crc;
	fp_say("otp: %u bytes at %#x, the block's check %#x, ours %#x: %s\n", length, fp_otp_addr,
	    fp.chip.fc_otp_crc, (uint16_t)sum,
	    blank ? "blank (no answer)" : fp.chip.fc_otp_crc_ok ? "matches" : "does not match");
	return 0;
}

/* ---- the trusted app: one page, given to the secure world, and the app's id -------------------- */

/*
 * The other way in: the application's image has to be in the region TrustZone shares with us before
 * the lookup can answer it -- which is what Linux's QSEECom_start_app does (copy the image, then
 * APP_LOOKUP) and what nothing on this port does at boot.  bsd/dev/vayu_fp_ta.c is that loader, and
 * it is the only piece here that reads /fw/gfvayu.mdt and its gfvayu.b00..b07 sections, places them
 * (only with vayu_fp_ta_load=1: the qseecom region is written; the part, the flash and the PMIC are
 * not) and looks the name up.  The id it gets is QSEEOS's own, the same one APP_SEND takes, so this
 * client adopts it and the page above carries the requests.
 *
 * This is what a cold boot was missing: the lookup answered "not there" because nothing had placed
 * the image, and every operation of the biometrics face then answered ENOTCONN -- BiometricKit's
 * daemon found a driver that could not ask the trustlet anything at all.
 */
/* F43-11: extracted override-preserving GF_CMD table armer */
static void
fp_ta_arm_gf_codes(void)
{
	bool gf_real = vayu_fp_ta_gf_real_enabled();
	static const struct vayu_fp_f43_gf_cmd_slot slots[] = {
		{ VAYU_FP_TA_PRE_ENROLL,       VAYU_FP_F43_GF_CMD_PRE_ENROLL,       VAYU_FP_F43_LEG_CMD_PRE_ENROLL },
		{ VAYU_FP_TA_ENROLL,           VAYU_FP_F43_GF_CMD_ENROLL,           VAYU_FP_F43_LEG_CMD_ENROLL },
		{ VAYU_FP_TA_POST_ENROLL,      VAYU_FP_F43_GF_CMD_POST_ENROLL,      VAYU_FP_F43_LEG_CMD_POST_ENROLL },
		{ VAYU_FP_TA_CANCEL,           VAYU_FP_F43_GF_CMD_CANCEL,           VAYU_FP_F43_LEG_CMD_CANCEL },
		{ VAYU_FP_TA_CANCEL_OPERATION, VAYU_FP_F43_GF_CMD_CANCEL,           VAYU_FP_F43_LEG_CMD_CANCEL },
		{ VAYU_FP_TA_AUTHENTICATE,     VAYU_FP_F43_GF_CMD_AUTHENTICATE,     VAYU_FP_F43_LEG_CMD_AUTHENTICATE },
		{ VAYU_FP_TA_GET_AUTH_ID,      VAYU_FP_F43_GF_CMD_GET_AUTH_ID,      VAYU_FP_F43_LEG_CMD_GET_AUTH_ID },
		{ VAYU_FP_TA_SAVE,             VAYU_FP_F43_GF_CMD_SAVE,             VAYU_FP_F43_LEG_CMD_SAVE },
		{ VAYU_FP_TA_REMOVE,           VAYU_FP_F43_GF_CMD_REMOVE,           VAYU_FP_F43_LEG_CMD_REMOVE },
		{ VAYU_FP_TA_SET_ACTIVE_GROUP, VAYU_FP_F43_GF_CMD_SET_ACTIVE_GROUP, VAYU_FP_F43_LEG_CMD_SET_ACTIVE_GROUP },
		{ VAYU_FP_TA_ENUMERATE,        VAYU_FP_F43_GF_CMD_ENUMERATE,        VAYU_FP_F43_LEG_CMD_ENUMERATE },
		{ VAYU_FP_TA_GET_ID_LIST,      VAYU_FP_F43_GF_CMD_ENUMERATE,        VAYU_FP_F43_LEG_CMD_ENUMERATE },
	};

	for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
		uint32_t op = slots[i].op_index;
		if (op < VAYU_FP_TA_COUNT) {
			fp_ta_rows[op].code = vayu_fp_f43_arm_code_slot(
			    fp_ta_rows[op].code, gf_real,
			    slots[i].gf_real_code, slots[i].legacy_code);
		}
	}
	if (gf_real && vayu_fp_ta_gf_sensor_ready()) {
		fp.chip.fc_chip_id = 0x36260001u; /* GF_CHIP_3626ZS1 confirmed by TA */
		fp.chip.fc_flags |= VAYU_FP_CF_PROBED | VAYU_FP_CF_TA;
	}
}

static bool
fp_ta_from_loader(void)
{
	struct vayu_fp_ta_state state;
	int error;

	memset(&state, 0, sizeof(state));
	error = vayu_fp_ta_stage(&state);
	if (error != 0 || state.ts_ready == 0 || state.ts_app_id == 0) {
		fp_say("ta: the loader did not reach it either (%d: image %u, app %#x, load %u%s)\n",
		    error, state.ts_image, state.ts_app_id, state.ts_load,
		    error == EACCES ? " -- vayu_fp_ta_load=1 is what allows the image to be placed" : "");
		return false;
	}
	fp.app_id = state.ts_app_id;
	fp.ta_ready = true;
	fp_ta_arm_gf_codes();
	fp_say("ta: \"%s\" is app %#x, from the loader (load %u, %llu bytes of image, GF_CMD table armed)\n",
	    FP_QSEE_APP_NAME, fp.app_id, state.ts_load, (unsigned long long)state.ts_image_bytes);
	return true;
}

static bool
fp_ta_start(void)
{
	uint64_t answers[3] = { 0 };
	uint64_t function, arguments;
	const char *name = FP_QSEE_APP_NAME;
	uint32_t length = (uint32_t)strlen(name);
	int32_t result;

	/*
	 * The QSEECOM calls are their own permission (vayu_fp_ta_scm=1, bsd/dev/vayu_fp_ta.c): nothing is
	 * allocated, nothing is given to TrustZone and no call is made before it.
	 */
	if (!vayu_fp_ta_scm_allowed()) {
		fp_say("ta: the QSEECOM calls are off (vayu_fp_ta_scm=1 is what allows them): no page is "
		    "taken and nothing is sent to the secure world (the qseecom region is %s)\n",
		    vayu_fp_ta_region_allowed() ? "writable, but not touched without the calls" :
		    "not mapped (vayu_fp_ta_region=1 maps it)");
		return false;
	}
	{
		/* F43-11: fp_ta_start no_assign umbrella + explicit =0 override */
		uint32_t f20 = 0, bio_f41 = 0, f43 = 0, gf_real = 0, bio = 0, no_assign_arg = 0;
		bool has_no_assign = false;
		uint32_t no_assign = 0;
		bool contig = false;
		(void)PE_parse_boot_argn("vayu_f20", &f20, sizeof(f20));
		(void)PE_parse_boot_argn("vayu_bio_unlock_f41", &bio_f41, sizeof(bio_f41));
		(void)PE_parse_boot_argn("vayu_f43", &f43, sizeof(f43));
		(void)PE_parse_boot_argn("vayu_fp_gf_real", &gf_real, sizeof(gf_real));
		(void)PE_parse_boot_argn("vayu_bio", &bio, sizeof(bio));
		has_no_assign = PE_parse_boot_argn("vayu_fp_ta_no_assign", &no_assign_arg, sizeof(no_assign_arg));
		no_assign = vayu_fp_f43_resolve_no_assign(f20, bio_f41, f43, gf_real, bio,
		    has_no_assign, no_assign_arg) ? 1u : 0u;
		if (no_assign != 0) {
			vm_offset_t va = 0;
			if (kmem_alloc_contig(kernel_map, &va, PAGE_SIZE, PAGE_MASK,
			    (ppnum_t)((0x100000000ULL >> PAGE_SHIFT) - 1), 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS && va != 0) {
				fp.page = (uint8_t *)va;
				contig = true;
			}
		}
		if (fp.page == NULL) {
			fp.page = kalloc_data(PAGE_SIZE, Z_WAITOK | Z_ZERO);
		}
		if (fp.page == NULL) {
			fp_say("ta: no page for the shared buffer\n");
			return false;
		}
		fp.page_phys = kvtophys((vm_offset_t)fp.page);
		if (no_assign != 0) {
			FlushPoC_DcacheRegion((vm_offset_t)fp.page, PAGE_SIZE);
			fp_say("ta: shared page at %#llx (vayu_fp_ta_no_assign=1, %s, HLOS direct to TZ)\n",
			    (unsigned long long)fp.page_phys, contig ? "<4GiB contig" : "kalloc");
		} else if (vayu_scm_assign_shared(fp.page_phys, PAGE_SIZE, FP_QSEE_VMID_TZ) != 0) {
			fp_say("ta: TrustZone did not take the shared page at %#llx (VMID %u); the TA path "
			    "stays down\n", (unsigned long long)fp.page_phys, FP_QSEE_VMID_TZ);
			return false;
		}
	}

	if (fp_ta_app_id_arg != 0) {
		fp.app_id = fp_ta_app_id_arg;
		fp.ta_ready = true;
		fp_ta_arm_gf_codes();
		fp_say("ta: app id %#x given (vayu_fp_ta_app_id), no lookup (GF_CMD table armed)\n", fp.app_id);
		return true;
	}

	memcpy(fp.page, name, length);
	FlushPoC_DcacheRegion((vm_offset_t)fp.page, PAGE_SIZE);
	function = FP_SCM_64 | FP_SCM_OWNER_QSEE_OS | ((uint64_t)FP_QSEE_SVC_APP_MGR << 8) |
	    FP_QSEE_CMD_APP_LOOKUP;
	arguments = FP_SCM_COUNT(2) | FP_SCM_TYPE(0, FP_SCM_BUF) | FP_SCM_TYPE(1, FP_SCM_VAL);
	result = vayu_scm_call_answers(function, arguments, fp.page_phys, length, 0, 0, answers);
	if (result != 0) {
		fp_say("ta: the lookup call itself failed (%d)\n", result);
		function = FP_SCM_64 | FP_SCM_OWNER_SIP | ((uint64_t)FP_QSEE_SVC_INFO << 8) |
		    FP_QSEE_CMD_INFO_VERSION;
		result = vayu_scm_call_answers(function,
		    FP_SCM_COUNT(1) | FP_SCM_TYPE(0, FP_SCM_VAL), 10, 0, 0, 0, answers);
		fp_say("ta: the QSEECOM version query %s (%d), so the service is %s there\n",
		    result == 0 ? "answered" : "did not answer", result,
		    result == 0 ? "known to be" : "not");
		return false;
	}
	if (answers[0] != FP_QSEE_RESULT_SUCCESS) {
		fp_say("ta: \"%s\" is not there: result %#llx (failure is %#llx); the app has to be "
		    "loaded and started before this client can talk to it\n", name,
		    (unsigned long long)answers[0], (unsigned long long)FP_QSEE_RESULT_FAILURE);
		return fp_ta_from_loader();
	}
	if (answers[1] != FP_QSEE_RES_TYPE_APP_ID) {
		fp_say("ta: the lookup's answer is not an app id (%#llx)\n",
		    (unsigned long long)answers[1]);
		return false;
	}
	/* F43-11: arm GF_CMD table on direct APP_LOOKUP success */
	fp.app_id = (uint32_t)answers[2];
	fp.ta_ready = true;
	fp_ta_arm_gf_codes();
	fp_say("ta: \"%s\" is app %#x (GF_CMD table armed)\n", name, fp.app_id);
	return true;
}

/*
 * The trustlet's client, brought up by the biometrics face instead of by the probe.
 *
 * vayu_fp_real=3 with vayu_fp_ta=1 is how the probe brings it up (fp_probe below). A boot that asks
 * only for the scanner -- vayu_fp_real=2, the level at which the SE is configured and the part
 * answers -- has no client, and every operation of the biometrics face then answers ENOTCONN:
 * BiometricKit's daemon finds a driver that cannot ask the trustlet anything. With vayu_fp_bio_ta=1
 * the first operation of that face brings the client up instead (one page, given to TrustZone, and
 * the lookup with the loader behind it), so a Touch ID bring-up needs the arguments it names and no
 * third one. Nothing is written to the part, the flash or the PMIC at any value; at 0 (the default)
 * this returns before it takes anything.
 */
static bool
fp_bio_ta_ready(void)
{
	bool ready;

	/* F43-11: arm GF_CMD table whenever fp.ta_ready is true */
	if (fp.ta_ready) {
		fp_ta_arm_gf_codes();
		return true;
	}
	if (fp_bio_ta == 0 || fp_level < 2) {
		return false;
	}
	/*
	 * Once per boot, and the answer stays: a bring-up that failed is said in the log with the step
	 * that failed, and every later operation of this face answers "not connected" without asking
	 * TrustZone again.  (Without this latch a boot whose client stayed down re-ran the whole
	 * sequence -- allocator, MEM_PROT_ASSIGN, the lookup -- on every ioctl of BiometricKit's daemon.)
	 */
	if (fp.ta_tried) {
		if (fp.ta_ready) {
			fp_ta_arm_gf_codes();
		}
		return fp.ta_ready;
	}
	lck_mtx_lock(fp_cmd_lock);
	if (fp.ta_ready) {
		fp_ta_arm_gf_codes();
		ready = true;
	} else if (fp.ta_tried) {
		ready = false;
	} else {
		fp.ta_tried = true;
		fp_say("ta: vayu_fp_bio_ta=1: the biometrics face brings the client up (level %u)\n",
		    fp_level);
		ready = fp_ta_start();
		if (ready && fp.ta_ready) {
			fp_ta_arm_gf_codes();
		}
		fp_say("ta: the client is %s this boot\n",
		    ready ? "up" : "down (the loader's own line above says at which step)");
	}
	lck_mtx_unlock(fp_cmd_lock);
	return ready;
}

/*
 * One command in the shared buffer: the 16-byte header, the payload, then QSEECOM's APP_SEND -- the
 * call libgf_ca.so's QSEECom_send_cmd() makes (owner 48 TZ_APPS, service 0, command 1: the app's id,
 * the request's address and length, the response's address and length). The answer the secure world
 * writes carries the TA's own status in th_status; nothing here turns a nonzero status into success.
 */
static int
fp_ta_send(uint32_t op, uint32_t code, const void *payload, uint32_t payload_length, void *answer,
    uint32_t answer_max, uint32_t *answer_length, uint32_t *status)
{
	struct vayu_fp_ta_hdr *head;
	uint64_t answers[3] = { 0 };
	uint64_t function, arguments;
	int32_t result;

	if (!fp.ta_ready || fp.page == NULL) {
		return ENOTCONN;
	}
	if (payload_length + sizeof(*head) > FP_TA_REQ || answer_max > FP_TA_RSP) {
		return EINVAL;
	}
	if (code >= 1000 && code <= 1100) {
		uint8_t gf_buf[512];
		uint32_t gf_len = 96;
		int32_t ta_rc = -1;
		int gerr;
		memset(gf_buf, 0, sizeof(gf_buf));
		if (payload != NULL && payload_length != 0) {
			uint32_t cp = payload_length < sizeof(gf_buf) ? payload_length : (uint32_t)sizeof(gf_buf);
			memcpy(gf_buf, payload, cp);
			if (cp > gf_len) gf_len = cp;
		}
		gerr = vayu_fp_ta_gf_cmd(1, code, gf_buf, gf_len, &ta_rc);
		fp.ta_calls++;
		if (status != NULL) *status = (uint32_t)ta_rc;
		if (gerr == 0 && answer != NULL && answer_max != 0) {
			uint32_t rcp = answer_max < gf_len ? answer_max : gf_len;
			memcpy(answer, gf_buf, rcp);
			if (answer_length != NULL) *answer_length = rcp;
		} else if (answer_length != NULL) {
			*answer_length = 0;
		}
		return gerr;
	}
	head = (struct vayu_fp_ta_hdr *)fp.page;
	head->th_cmd = op;
	head->th_code = code;
	head->th_status = 0;
	head->th_length = payload_length;
	if (payload_length != 0) {
		memcpy(fp.page + sizeof(*head), payload, payload_length);
	}
	memset(fp.page + FP_TA_REQ, 0, FP_TA_RSP);
	FlushPoC_DcacheRegion((vm_offset_t)fp.page, PAGE_SIZE);

	function = FP_SCM_64 | FP_SCM_OWNER_TZ_APPS | ((uint64_t)FP_QSEE_SVC_APP_SEND << 8) |
	    FP_QSEE_CMD_APP_SEND;
	arguments = FP_SCM_COUNT(5) | FP_SCM_TYPE(0, FP_SCM_VAL) | FP_SCM_TYPE(1, FP_SCM_BUF) |
	    FP_SCM_TYPE(2, FP_SCM_VAL) | FP_SCM_TYPE(3, FP_SCM_BUF) | FP_SCM_TYPE(4, FP_SCM_VAL);
	result = vayu_scm_call_answers5(function, arguments, fp.app_id, fp.page_phys,
	    sizeof(*head) + payload_length, fp.page_phys + FP_TA_REQ, answer_max, answers);
	FlushPoC_DcacheRegion((vm_offset_t)fp.page, PAGE_SIZE);
	fp.ta_calls++;
	if (result != 0) {
		fp_say("ta: %s: the send call failed (%d)\n", fp_op_name(op), result);
		return EIO;
	}
	if (answers[0] != FP_QSEE_RESULT_SUCCESS) {
		fp_say("ta: %s: the app answered %#llx, so no reply was written\n", fp_op_name(op),
		    (unsigned long long)answers[0]);
		return EIO;
	}

	head = (struct vayu_fp_ta_hdr *)(fp.page + FP_TA_REQ);
	if (head->th_cmd != op) {
		fp_say("ta: %s: the response carries command %u instead\n", fp_op_name(op), head->th_cmd);
		return EPROTO;
	}
	if (head->th_length > answer_max) {
		fp_say("ta: %s: the response is %u bytes, the room was %u\n", fp_op_name(op),
		    head->th_length, answer_max);
		return EMSGSIZE;
	}
	if (head->th_length != 0 && answer != NULL) {
		memcpy(answer, fp.page + FP_TA_REQ + sizeof(*head), head->th_length);
	}
	if (answer_length != NULL) {
		*answer_length = head->th_length;
	}
	if (status != NULL) {
		*status = head->th_status;
	}
	return 0;
}

/*
 * A whole command from the table: the dispatch code is the caller's, else the one installed for the
 * row. A row with no code is refused -- sending a number that no source here states would be a guess
 * aimed at the secure world, and this tree does not make those.
 */
static int
fp_ta_invoke(uint32_t op, uint32_t code, const void *payload, uint32_t payload_length, void *answer,
    uint32_t answer_max, uint32_t *answer_length, uint32_t *status)
{
	int error;

	if (op >= VAYU_FP_TA_COUNT) {
		return EINVAL;
	}
	if (code == 0) {
		code = fp_ta_rows[op].code;
	}
	if (code == 0) {
		fp_say("ta: %s has no dispatch code: install it with VAYU_FP_IOC_TA_MAP, pass it in the "
		    "call, or set vayu_fp_ta_codes=... at boot\n", fp_op_name(op));
		return EINVAL;
	}
	lck_mtx_lock(fp_cmd_lock);
	error = fp_ta_send(op, code, payload, payload_length, answer, answer_max, answer_length, status);
	lck_mtx_unlock(fp_cmd_lock);
	return error;
}

/* ---- the event ring --------------------------------------------------------------------------- */

static void
fp_ev_post(uint32_t kind, uint32_t irq, uint32_t code, uint32_t value, uint32_t group,
    uint32_t finger)
{
	struct vayu_fp_event *event;

	lck_mtx_lock(fp_lock);
	if (fp.ev_count == FP_EVENTS) {
		fp.ev_head = (fp.ev_head + 1) % FP_EVENTS;
		fp.ev_count--;
		fp.ev_dropped++;
	}
	event = &fp.ring[(fp.ev_head + fp.ev_count) % FP_EVENTS];
	event->fe_time_us = fp_now_us();
	event->fe_seq = ++fp.ev_seq;
	event->fe_kind = kind;
	event->fe_irq = irq;
	event->fe_code = code;
	event->fe_value = value;
	event->fe_group = group;
	event->fe_finger = finger;
	fp.ev_count++;
	wakeup(&fp.ev_head);
	selwakeup(&fp.rsel);
	lck_mtx_unlock(fp_lock);
}

/* ---- the four operations ----------------------------------------------------------------------- */

/*
 * One call per finger image, as the vendor's HAL does it: the TA keeps the enrolment's state and
 * py_progress is its running total. A nonzero TA status is that status in the log and EIO here.
 */
static int
fp_op_enroll(struct vayu_fp_op_enroll *request)
{
	struct vayu_fp_q_enroll question = { 0 };
	struct vayu_fp_p_enroll answer = { 0 };
	uint32_t length = 0, status = 0;
	int error;

	question.qe_group = request->en_group;
	question.qe_finger = request->en_finger;
	question.qe_flags = request->en_flags;
	error = fp_ta_invoke(VAYU_FP_TA_ENROLL, 0, &question, sizeof(question), &answer, sizeof(answer),
	    &length, &status);
	request->en_result = error;
	if (error != 0) {
		fp_ev_post(VAYU_FP_EV_ERROR, VAYU_FP_IRQ_NONE, (uint32_t)error, 0, request->en_group, 0);
		return error;
	}
	if (status != 0) {
		fp_say("enroll: the TA says %#x\n", status);
		request->en_result = EIO;
		fp_ev_post(VAYU_FP_EV_ERROR, VAYU_FP_IRQ_NONE, status, 0, request->en_group, 0);
		return EIO;
	}
	if (length < sizeof(answer)) {
		fp_say("enroll: the answer is %u bytes, not %u\n", length, (uint32_t)sizeof(answer));
		request->en_result = EIO;
		return EIO;
	}
	request->en_finger = answer.py_finger;
	request->en_progress = answer.py_progress;
	request->en_remaining = answer.py_remaining;
	fp_ev_post(request->en_progress >= 100 ? VAYU_FP_EV_ENROLL_DONE : VAYU_FP_EV_ENROLL,
	    VAYU_FP_IRQ_NONE, 0, request->en_progress,
	    answer.py_group != 0 ? answer.py_group : request->en_group, answer.py_finger);
	return 0;
}

static int
fp_op_auth(struct vayu_fp_op_auth *request)
{
	struct vayu_fp_q_auth question = { 0 };
	struct vayu_fp_p_auth answer = { 0 };
	uint32_t length = 0, status = 0;
	int error;

	question.qa_group = request->au_group;
	question.qa_operation = request->au_operation;
	error = fp_ta_invoke(VAYU_FP_TA_AUTHENTICATE, 0, &question, sizeof(question), &answer,
	    sizeof(answer), &length, &status);
	request->au_result = error;
	if (error != 0) {
		fp_ev_post(VAYU_FP_EV_ERROR, VAYU_FP_IRQ_NONE, (uint32_t)error, 0, request->au_group, 0);
		return error;
	}
	if (status != 0) {
		fp_say("authenticate: the TA says %#x\n", status);
		request->au_result = EIO;
		fp_ev_post(VAYU_FP_EV_ERROR, VAYU_FP_IRQ_NONE, status, 0, request->au_group, 0);
		return EIO;
	}
	if (length < sizeof(answer)) {
		fp_say("authenticate: the answer is %u bytes, not %u\n", length,
		    (uint32_t)sizeof(answer));
		request->au_result = EIO;
		return EIO;
	}
	request->au_matched = answer.pa_matched;
	request->au_finger = answer.pa_finger;
	request->au_score = answer.pa_score;
	request->au_token_len = answer.pa_token_len > VAYU_FP_TOKEN_MAX ? VAYU_FP_TOKEN_MAX :
	    answer.pa_token_len;
	if (request->au_token_len != 0) {
		memcpy(request->au_token, answer.pa_token, request->au_token_len);
	}
	fp_ev_post(VAYU_FP_EV_AUTH, VAYU_FP_IRQ_NONE, answer.pa_matched != 0 ? 0 : 1, answer.pa_score,
	    answer.pa_group != 0 ? answer.pa_group : request->au_group,
	    answer.pa_matched != 0 ? answer.pa_finger : 0);
	return 0;
}

static int
fp_op_cancel(void)
{
	uint32_t status = 0;
	int error = fp_ta_invoke(VAYU_FP_TA_CANCEL, 0, NULL, 0, NULL, 0, NULL, &status);

	if (error != 0) {
		return error;
	}
	if (status != 0) {
		fp_say("cancel: the TA says %#x\n", status);
		return EIO;
	}
	fp_ev_post(VAYU_FP_EV_CANCEL, VAYU_FP_IRQ_NONE, 0, 0, 0, 0);
	return 0;
}

static int
fp_op_id_list(struct vayu_fp_id_list *request)
{
	struct vayu_fp_q_id_list question = { 0 };
	struct vayu_fp_p_id_list answer = { 0 };
	uint32_t length = 0, status = 0;
	int error;

	question.qi_group = request->il_group;
	question.qi_max = VAYU_FP_MAX_FINGERS;
	error = fp_ta_invoke(VAYU_FP_TA_GET_ID_LIST, 0, &question, sizeof(question), &answer,
	    sizeof(answer), &length, &status);
	request->il_result = error;
	if (error != 0) {
		return error;
	}
	if (status != 0) {
		fp_say("id list: the TA says %#x\n", status);
		request->il_result = EIO;
		return EIO;
	}
	if (length < 8) {
		fp_say("id list: the answer is %u bytes, not even a count\n", length);
		request->il_result = EIO;
		return EIO;
	}
	request->il_count = answer.pi_count > VAYU_FP_MAX_FINGERS ? VAYU_FP_MAX_FINGERS :
	    answer.pi_count;
	for (uint32_t i = 0; i < request->il_count; i++) {
		request->il_ids[i] = answer.pi_ids[i];
	}
	return 0;
}

/* ---- what the sensor is: the SE probe, the OTP, and what the TA has said ------------------------- */

static void
fp_chip_refresh(struct vayu_fp_chip *chip, bool probe)
{
	lck_mtx_lock(fp_lock);
	if (probe && fp_level >= 2 && fp.configured) {
		uint32_t id = 0;

		if (fp_milan_chip_id(&id) == 0) {
			fp.chip.fc_chip_id = id;
			fp.chip.fc_flags |= VAYU_FP_CF_PROBED;
			fp_say("chip: register %#06x answers %#010x (%s)\n", GF_REG_CHIP_ID, id,
			    fp_chip_type == VAYU_FP_CHIP_UNKNOWN ? "type not declared: vayu_fp_chip_type" :
			    fp_chip_type == VAYU_FP_CHIP_5658ZN1 ? "GF_CHIP_5658ZN1" :
			    fp_chip_type == VAYU_FP_CHIP_5658ZN2 ? "GF_CHIP_5658ZN2" : "GF_CHIP_3658DN3");
		}
		if (fp_otp_len != 0 && fp_milan_otp() == 0) {
			fp.chip.fc_flags |= VAYU_FP_CF_OTP;
		}
	}
	memset(chip, 0, sizeof(*chip));
	chip->fc_chip_id = fp.chip.fc_chip_id;
	chip->fc_chip_type = fp_chip_type;
	chip->fc_cover = VAYU_FP_COVER_UNKNOWN;
	chip->fc_otp_len = fp.chip.fc_otp_len;
	chip->fc_otp_crc = fp.chip.fc_otp_crc;
	chip->fc_otp_crc_ok = fp.chip.fc_otp_crc_ok;
	chip->fc_product_id = fp.chip.fc_product_id;
	chip->fc_vendor_id = fp.chip.fc_vendor_id;
	chip->fc_otp_version = fp.chip.fc_otp_version;
	chip->fc_image_fifo_hz = fp.chip.fc_image_fifo_hz;
	chip->fc_nav_fifo_hz = fp.chip.fc_nav_fifo_hz;
	chip->fc_rows = fp.chip.fc_rows;
	chip->fc_cols = fp.chip.fc_cols;
	chip->fc_spi_hz = fp.spi_hz;
	chip->fc_fw_revision = fp.fw_revision;
	chip->fc_se_status = fp.se != 0 ? se_rd(SE_GENI_STATUS) : 0;
	chip->fc_wrapper_rev = fp.wrapper != 0 ? *(volatile uint32_t *)(fp.wrapper + QUPV3_HW_VER) : 0;
	chip->fc_flags = fp.chip.fc_flags;
	for (unsigned i = 0; i < 4; i++) {
		chip->fc_default_dac[i] = fp.chip.fc_default_dac[i];
	}
	memcpy(chip->fc_otp, fp.chip.fc_otp, VAYU_FP_OTP_MAX);
	lck_mtx_unlock(fp_lock);
}

static void
fp_hw_fill(struct vayu_fp_hw *hw)
{
	memset(hw, 0, sizeof(*hw));
	lck_mtx_lock(fp_lock);
	if (fp.se != 0) {
		hw->hw_se_status = se_rd(SE_GENI_STATUS);
		hw->hw_fw_revision = se_rd(GENI_FW_REVISION_RO);
		hw->hw_hw_param0 = se_rd(SE_HW_PARAM_0);
		hw->hw_hw_param1 = se_rd(SE_HW_PARAM_1);
		hw->hw_m_clk_cfg = se_rd(GENI_SER_M_CLK_CFG);
		hw->hw_clk_sel = se_rd(SE_GENI_CLK_SEL);
		hw->hw_fifo_disable = se_rd(GENI_IF_FIFO_DISABLE_RO);
	}
	if (fp.wrapper != 0) {
		hw->hw_wrapper_rev = *(volatile uint32_t *)(fp.wrapper + QUPV3_HW_VER);
	}
	if (fp.rst_pin != 0) {
		hw->hw_rst_cfg = *(volatile uint32_t *)(fp.rst_pin + TLMM_CFG_OFF);
		hw->hw_rst_io = *(volatile uint32_t *)(fp.rst_pin + TLMM_IO_OFF);
	}
	if (fp.irq_pin != 0) {
		hw->hw_irq_cfg = *(volatile uint32_t *)(fp.irq_pin + TLMM_CFG_OFF);
		hw->hw_irq_io = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);
		hw->hw_irq_level = hw->hw_irq_io & TLMM_IO_IN;
	}
	hw->hw_flags = fp.chip.fc_flags;
	lck_mtx_unlock(fp_lock);
}

/* ---- the probe: one structure, and the one verdict it holds ------------------------------------ */

/*
 * Not an opinion about the hardware: fp_verdict() names the first thing the numbers in the structure
 * establish, in the order the path is built -- the wrapper and the SE, the SE's protocol, this
 * boot's level, the part's answer, the application. userland/src/vayu_fp_probe.c prints it and the
 * same sentence goes into the log, so that a run without the tool still says what was found.
 */
static uint32_t
fp_verdict(const struct vayu_fp_diag *diag)
{
	if (diag->dg_level == 0) {
		return VAYU_FP_DIAG_UNKNOWN;
	}
	if (diag->dg_wrapper_rev == 0 || diag->dg_wrapper_rev == 0xffffffffu ||
	    diag->dg_se_status == 0xffffffffu) {
		return VAYU_FP_DIAG_NO_QUP;
	}
	if (diag->dg_se_protocol != SE_PROTO_SPI) {
		return VAYU_FP_DIAG_NOT_SPI;
	}
	if (diag->dg_ta_ready != 0) {
		return VAYU_FP_DIAG_TA_READY;
	}
	if (diag->dg_se_configured == 0) {
		return VAYU_FP_DIAG_READ_ONLY;
	}
	return diag->dg_chip_answer != 0 ? VAYU_FP_DIAG_CHIP_ID : VAYU_FP_DIAG_NO_CHIP;
}

static const char *
fp_verdict_text(uint32_t verdict)
{
	switch (verdict) {
	case VAYU_FP_DIAG_NO_QUP:
		return "the QUP wrapper or the serial engine at 0x88c000 does not answer: their clock is off";
	case VAYU_FP_DIAG_NOT_SPI:
		return "the serial engine answers and its protocol is not SPI: its firmware is not loaded";
	case VAYU_FP_DIAG_READ_ONLY:
		return "the registers were read and no transfer was made (vayu_fp_real=1)";
	case VAYU_FP_DIAG_NO_CHIP:
		return "the bus transfers and nothing drove MISO back: no part answered Goodix's frame";
	case VAYU_FP_DIAG_CHIP_ID:
		return "a part answered Goodix's own read frame: its four bytes are in dg_chip_id";
	case VAYU_FP_DIAG_TA_READY:
		return "the application's image is in the qseecom region and QSEEOS knows it";
	default:
		return "nothing was read";
	}
}

/* The four bytes at 0x0000: all zeros or all ones is a bus that nobody drove. */
static bool
fp_chip_answers(uint32_t id)
{
	return id != 0 && id != 0xffffffffu;
}

/*
 * The probe. Everything it reads is a register, a TLMM block or the loader's own state; the only
 * thing it can write is the qseecom region, and only through vayu_fp_ta_stage(), which itself obeys
 * vayu_fp_ta_load. It answers 0 even when a step failed, because ioctl() only copies the argument
 * back on success (bsd/kern/sys_generic.c): the errno of the first failed step travels in dg_result,
 * the way tc_result does on the command channel.
 */
static int
fp_diag(struct vayu_fp_diag *diag)
{
	struct vayu_fp_ta_state ta;
	uint32_t id = 0;
	int error = 0;

	memset(diag, 0, sizeof(*diag));
	diag->dg_level = fp_level;
	diag->dg_wrapper_phys = fp_wrap_phys;
	diag->dg_se_phys = fp_se_phys;
	diag->dg_rst_gpio = fp_gpio_reset;
	diag->dg_irq_gpio = fp_gpio_irq;
	diag->dg_chip_type = fp_chip_type;

	lck_mtx_lock(fp_lock);
	if (fp.se != 0) {
		diag->dg_se_status = se_rd(SE_GENI_STATUS);
		diag->dg_se_fw_revision = se_rd(GENI_FW_REVISION_RO);
		diag->dg_se_protocol = (diag->dg_se_fw_revision & FW_REV_PROTOCOL_MSK) >>
		    FW_REV_PROTOCOL_SHFT;
		diag->dg_se_clk_cfg = se_rd(GENI_SER_M_CLK_CFG);
		diag->dg_se_clk_sel = se_rd(SE_GENI_CLK_SEL);
		diag->dg_se_spi_hz = fp.spi_hz;
		diag->dg_se_configured = fp.configured ? 1 : 0;
		if (fp_level >= 2 && fp.configured) {
			/* The part's own id, over the bus: the same frame gf_hw_get_chip_id sends. */
			if (fp_milan_chip_id(&id) == 0) {
				diag->dg_chip_id = id;
				diag->dg_chip_answer = fp_chip_answers(id) ? 1 : 0;
				fp.chip.fc_chip_id = id;
				fp.chip.fc_flags |= VAYU_FP_CF_PROBED;
			} else {
				error = EIO;
			}
		}
	}
	if (fp.wrapper != 0) {
		diag->dg_wrapper_rev = *(volatile uint32_t *)(fp.wrapper + QUPV3_HW_VER);
	}
	if (fp.rst_pin != 0) {
		diag->dg_rst_cfg = *(volatile uint32_t *)(fp.rst_pin + TLMM_CFG_OFF);
		diag->dg_rst_io = *(volatile uint32_t *)(fp.rst_pin + TLMM_IO_OFF);
	}
	if (fp.irq_pin != 0) {
		diag->dg_irq_cfg = *(volatile uint32_t *)(fp.irq_pin + TLMM_CFG_OFF);
		diag->dg_irq_io = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);
	}
	lck_mtx_unlock(fp_lock);

	/*
	 * The application: at 1 the loader is only asked what it knows, because nothing of the QSEEOS
	 * path exists at that level; at 2 and above the bundle is read, and written only with
	 * vayu_fp_ta_load=1. ts_note is the loader's own last line, so a step that failed says why in
	 * the structure as well as in the log.
	 */
	if (fp_level >= 2 && vayu_fp_ta_scm_allowed()) {
		int staged = vayu_fp_ta_stage(&ta);

		if (staged != 0 && error == 0) {
			error = ta.ts_result != 0 ? ta.ts_result : staged;
		}
	} else {
		/* (the calls are off, or the level is too low: what is known without asking) */
		vayu_fp_ta_state_get(&ta);
	}
	diag->dg_ta_level = ta.ts_level;
	diag->dg_ta_load = ta.ts_load;
	diag->dg_ta_image = ta.ts_image;
	diag->dg_ta_segments = ta.ts_segments;
	diag->dg_ta_elf_class = ta.ts_elf_class;
	diag->dg_ta_app_id = ta.ts_app_id;
	diag->dg_ta_ready = ta.ts_ready;
	diag->dg_ta_result = ta.ts_result;
	diag->dg_ta_header_bytes = ta.ts_header_bytes;
	diag->dg_ta_files_bytes = ta.ts_files_bytes;
	diag->dg_ta_image_bytes = ta.ts_image_bytes;
	diag->dg_ta_placed_phys = ta.ts_placed_phys;
	strlcpy(diag->dg_ta_note, ta.ts_note, sizeof(diag->dg_ta_note));
	if (ta.ts_ready != 0) {
		lck_mtx_lock(fp_lock);
		fp.chip.fc_flags |= VAYU_FP_CF_TA;
		lck_mtx_unlock(fp_lock);
	}

	diag->dg_verdict = fp_verdict(diag);
	diag->dg_result = error;
	/*
	 * The permissions the loader reads for itself (bsd/dev/vayu_fp_ta.c) are in this report because a
	 * run that asks "why is the client down" has to see them next to the application's id.
	 */
	fp_say("ta: vayu_fp_ta_scm=%u (the QSEECOM calls), vayu_fp_ta_load=%u (the image), "
	    "vayu_fp_ta_region=%u (the qseecom region)\n", ta.ts_scm, ta.ts_load, ta.ts_region);
	fp_say("probe: vayu_fp_real=%u, wrapper %#llx rev %#x, se %#llx status %#x fw %#x (protocol %u), "
	    "m_clk_cfg %#x sel %#x: %u Hz, rst GPIO %u %s, irq GPIO %u %s; chip %#010x (%s); "
	    "ta image %u, %u segment(s), placed %#llx, app %#x, ready %u: %s\n", diag->dg_level,
	    (unsigned long long)diag->dg_wrapper_phys, diag->dg_wrapper_rev,
	    (unsigned long long)diag->dg_se_phys, diag->dg_se_status, diag->dg_se_fw_revision,
	    diag->dg_se_protocol, diag->dg_se_clk_cfg, diag->dg_se_clk_sel, diag->dg_se_spi_hz,
	    diag->dg_rst_gpio, fp.rst_pin != 0 ? "mapped" : "not mapped (no tile)", diag->dg_irq_gpio,
	    fp.irq_pin != 0 ? "mapped" : "not mapped (no tile)", diag->dg_chip_id,
	    diag->dg_chip_answer != 0 ? "the part answered" : "blank", diag->dg_ta_image,
	    diag->dg_ta_segments, (unsigned long long)diag->dg_ta_placed_phys, diag->dg_ta_app_id,
	    diag->dg_ta_ready, fp_verdict_text(diag->dg_verdict));
	return 0;
}

/* ---- the biometrics face: group 'P', and the kernel's own client ------------------------------- */

/*
 * The structures of bsd/sys/vayu_fp.h's biometrics half are older than this driver, and two things
 * depend on them: userland/src/vayu_biod.c (the Mach service com.apple.biometrickitd) and
 * iokit/Kernel/MiniAppleBiometric.cpp (AppleBiometricServices). Both were written against the seven
 * calls at the end of that header. They are the operations this file already has -- the TA's
 * enrolment, its authentication, its id list, its mark for removal, the interrupt line -- and
 * nothing here answers "yes" on its own.
 */

static bool
fp_bio_opened(uint32_t magic, uint32_t version, const char *what)
{
	if (magic != VAYU_FP_MAGIC || version != VAYU_FP_VERSION) {
		fp_say("%s: magic %#x version %u is not this ABI's (%#x, %u)\n", what, magic, version,
		    VAYU_FP_MAGIC, VAYU_FP_VERSION);
		return false;
	}
	return true;
}

static int
fp_bio_info(struct vayu_fp_info *info)
{
	struct vayu_fp_ta_state ta;
	uint32_t id, flags;
	bool capture_possible;

	if (!fp_bio_opened(info->magic, info->version, "info")) {
		return EINVAL;
	}
	/* vayu_fp_bio_ta=1: the question itself is what brings the client up (see fp_bio_ta_ready) */
	(void)fp_bio_ta_ready();
	lck_mtx_lock(fp_lock);
	id = fp.chip.fc_chip_id;
	flags = fp.chip.fc_flags;
	info->level = fp_level;
	info->transfers = fp.xfers;
	info->faults = fp.xfer_faults;
	lck_mtx_unlock(fp_lock);

	vayu_fp_ta_state_get(&ta);
	info->magic = VAYU_FP_MAGIC;
	info->version = VAYU_FP_VERSION;
	{
		bool hw_ready = (flags & VAYU_FP_CF_PROBED) != 0 ||
		    (fp_tz_only && (flags & VAYU_FP_CF_IRQ_PIN) != 0 && (ta.ts_ready != 0 || fp_level >= 2));
		info->ready = hw_ready ? 1 : 0;
		info->flags = hw_ready ? VAYU_FP_F_READY : 0;
	}
	if ((flags & VAYU_FP_CF_IRQ_SAMPLED) != 0) {
		info->flags |= VAYU_FP_F_DETECT;
	}
	if (ta.ts_ready != 0) {
		info->flags |= VAYU_FP_F_TA | VAYU_FP_F_SECURE;
	}
	/*
	 * CAPTURE: a sample can be had when the trustlet can take one -- its own enrolment step is what
	 * captures (gf_ta_enroll), and the one thing that says whether that step can run is its dispatch
	 * code. The bus's FIFO is not a capture path (the image belongs to the trustlet), so this stays
	 * clear while the code is unknown, and BiometricKit's daemon is then told "cannot capture"
	 * rather than a yes this driver cannot keep. bsd/sys/vayu_fp.h has always meant this by the flag:
	 * "a sample can be read when a finger is on the part".
	 *
	 * POWERED stays clear on purpose: the supply (pm8150_l17) is the loader's, and this driver never
	 * votes it, so it cannot claim it is on.
	 */
	capture_possible = ta.ts_ready != 0 && fp_ta_rows[VAYU_FP_TA_ENROLL].code != 0;
	if (capture_possible) {
		info->flags |= VAYU_FP_F_CAPTURE;
	}
	info->max_fingers = VAYU_FP_MAX_FINGERS;
	info->enrolled = fp_bio_enrolled;
	info->sample_bytes = 0;
	info->chip_id = id;
	info->ta_version = ta.ts_version;
	lck_mtx_lock(fp_lock);
	snprintf(info->detail, sizeof(info->detail), "se %s, chip %#010x, ta %s, %s", fp.configured ?
	    "configured" : "read only", id, ta.ts_ready != 0 ? "reachable" : "not loaded",
	    fp.bio_open ? "held by the kernel's client" : "no client");
	lck_mtx_unlock(fp_lock);
	return 0;
}

static volatile int fp_gf_cancel_req = 0;

static bool
fp_wait_irq_rising_gen(uint32_t timeout_ms, bool allow_high, uint32_t start_gen, bool use_gen)
{
	if (fp.irq_pin == 0) return false;
	uint64_t deadline = fp_now_us() + (uint64_t)(timeout_ms != 0 ? timeout_ms : 4000) * 1000u;
	uint32_t io0 = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);
	int prev = (io0 & TLMM_IO_IN) != 0;
	fp.irq_line = prev;
	if (allow_high && prev != 0) {
		return true;
	}
	for (;;) {
		if (use_gen) {
			if (__atomic_load_n(&fp_gf_cancel_gen, __ATOMIC_ACQUIRE) != start_gen) return false;
		} else if (fp_gf_cancel_req != 0) {
			return false;
		}
		uint32_t io = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);
		int level = (io & TLMM_IO_IN) != 0;
		if (level != 0 && prev == 0) {
			fp.irq_line = 1;
			return true;
		}
		prev = level;
		fp.irq_line = level;
		if (fp_now_us() >= deadline) return false;
		uint32_t poll_us = fp_irq_poll_us != 0 ? fp_irq_poll_us : 2000u;
		if (fp_sleep_fix != 0 && vayu_cpufreq_display_is_off() && poll_us < 15000u) {
			poll_us = 15000u;
		}
		delay_for_interval(poll_us, NSEC_PER_USEC);
	}
}

static bool
fp_wait_irq_rising(uint32_t timeout_ms, bool allow_high)
{
	return fp_wait_irq_rising_gen(timeout_ms, allow_high, 0, false);
}

static bool
fp_wait_irq_low(uint32_t timeout_ms)
{
	if (fp.irq_pin == 0) return false;
	uint64_t deadline = fp_now_us() + (uint64_t)(timeout_ms != 0 ? timeout_ms : 400) * 1000u;
	for (;;) {
		if (fp_gf_cancel_req != 0) return false;
		uint32_t io = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);
		int level = (io & TLMM_IO_IN) != 0;
		fp.irq_line = level;
		if (level == 0) return true;
		if (fp_now_us() >= deadline) return false;
		delay_for_interval(fp_irq_poll_us != 0 ? fp_irq_poll_us : 2000, NSEC_PER_USEC);
	}
}

static uint32_t fp_gf_enroll_fid = 0;
static uint32_t fp_gf_enroll_done = 0;

bool vayu_fp_enroll_guard_active(void);
bool
vayu_fp_enroll_guard_active(void)
{
	if (fp_btn_guard == 0) {
		return false;
	}
	if (fp_bio_owner != 0) {
		return true;
	}
	uint64_t now = fp_now_us();
	uint64_t until = fp_enroll_guard_until_us;
	if (until != 0 && now < until) {
		return true;
	}
	if (fp_btn_guard >= 2) {
		uint64_t auntil = fp_auth_guard_until_us;
		if (auntil != 0 && now < auntil) {
			return true;
		}
	}
	return false;
}

static int
fp_bio_ids(struct vayu_fp_ids *ids)
{
	struct vayu_fp_id_list list;
	int error;

	if (!fp_bio_opened(ids->magic, ids->version, "ids")) {
		return EINVAL;
	}
	/* F43-11: gf_real && !fp.ta_ready -> ENOTCONN (ids) */
	{
		enum vayu_fp_f43_bio_route route = vayu_fp_f43_route_bio_op(
		    vayu_fp_ta_gf_real_enabled(), fp.ta_ready);
		if (route == VAYU_FP_F43_ROUTE_ENOTCONN) {
			fp_say("ids(gf_real): TA is not ready -> ENOTCONN (no legacy fallthrough)\n");
			return ENOTCONN;
		}
	}
	if (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {
		uint32_t fids[VAYU_FP_MAX_FINGERS];
		uint32_t cnt = 0;
		int32_t ta_rc = -1;
		if (fp_sleep_fix != 0) {
			lck_mtx_lock(fp_lock);
			if (fp_auth_owner != 0 && fp_ids_cache_valid) {
				cnt = fp_ids_cache_cnt;
				memcpy(fids, fp_ids_cache, cnt * sizeof(uint32_t));
				lck_mtx_unlock(fp_lock);
				ids->magic = VAYU_FP_MAGIC;
				ids->version = VAYU_FP_VERSION;
				ids->count = cnt;
				for (uint32_t i = 0; i < cnt; i++) {
					ids->fingers[i].finger_id = fids[i];
					ids->fingers[i].flags = VAYU_FP_ID_ENROLLED;
					ids->fingers[i].created = 0;
				}
				return 0;
			}
			lck_mtx_unlock(fp_lock);
		}
		error = vayu_fp_ta_gf_enumerate(fids, VAYU_FP_MAX_FINGERS, &cnt, &ta_rc);
		if (error != 0) {
			fp_say("ids(gf_real): enumerate err=%d ta_rc=%d\n", error, ta_rc);
			return error;
		}
		ids->magic = VAYU_FP_MAGIC;
		ids->version = VAYU_FP_VERSION;
		ids->count = cnt;
		lck_mtx_lock(fp_lock);
		fp_bio_enrolled = cnt;
		if (cnt <= VAYU_FP_MAX_FINGERS) {
			memcpy(fp_ids_cache, fids, cnt * sizeof(uint32_t));
			fp_ids_cache_cnt = cnt;
			fp_ids_cache_valid = true;
		}
		lck_mtx_unlock(fp_lock);
		for (uint32_t i = 0; i < cnt; i++) {
			ids->fingers[i].finger_id = fids[i];
			ids->fingers[i].flags = VAYU_FP_ID_ENROLLED;
			ids->fingers[i].created = 0;
		}
		return 0;
	}
	memset(&list, 0, sizeof(list));
	error = fp_op_id_list(&list);
	if (error != 0) {
		/* Not an empty store: without the TA's answer the number of identities is unknown. */
		fp_say("ids: the TA cannot be asked (%d), so the list is unknown, not empty\n", error);
		return error;
	}
	ids->magic = VAYU_FP_MAGIC;
	ids->version = VAYU_FP_VERSION;
	ids->count = list.il_count > VAYU_FP_MAX_FINGERS ? VAYU_FP_MAX_FINGERS : list.il_count;
	lck_mtx_lock(fp_lock);
	fp_bio_enrolled = ids->count;           /* (read under the same lock in fp_bio_info) */
	lck_mtx_unlock(fp_lock);
	for (uint32_t i = 0; i < ids->count; i++) {
		ids->fingers[i].finger_id = list.il_ids[i];
		ids->fingers[i].flags = VAYU_FP_ID_ENROLLED;
		ids->fingers[i].created = 0;    /* the TA keeps no time; the daemon's store has it */
	}
	return 0;
}

/*
 * The token the TA gives a finished enrolment: LOAD_AUTH_TOKEN wants the slot, and its answer is the
 * same pa_token the authentication carries. A TA that does not answer leaves the token empty and the
 * errno in result, which is what the daemon then reports -- it never enrols an identity with no
 * template behind it.
 */
static int
fp_bio_token(uint32_t finger, uint8_t *token)
{
	struct vayu_fp_q_slot question = { 0 };
	struct vayu_fp_p_auth answer = { 0 };
	uint32_t length = 0, status = 0;
	int error;

	question.qs_finger = finger;
	error = fp_ta_invoke(VAYU_FP_TA_LOAD_AUTH_TOKEN, 0, &question, sizeof(question), &answer,
	    sizeof(answer), &length, &status);
	if (error != 0) {
		return error;
	}
	if (status != 0) {
		fp_say("token: the TA says %#x\n", status);
		return EIO;
	}
	if (length < 8 || answer.pa_token_len == 0 || answer.pa_token_len > VAYU_FP_TOKEN_BYTES) {
		fp_say("token: the answer is %u bytes with %u of token\n", length,
		    answer.pa_token_len);
		return EIO;
	}
	memcpy(token, answer.pa_token, answer.pa_token_len);
	return 0;
}

/*
 * START, STEP, FINISH and ABORT are the TA's own four steps, and the number goes in the request's
 * flags field, which is where the vendor's HAL puts it too. The TA keeps the state of the enrolment
 * and answers with the slot and the progress; this file counts no images of its own, so a caller
 * that asked for sixteen samples hears the TA's progress, not a count of this file's making.
 */
static int
fp_bio_enroll(struct vayu_fp_enroll *enroll, int pid)
{
	struct vayu_fp_op_enroll request;
	uint32_t wanted;
	int error;

	if (!fp_bio_opened(enroll->magic, enroll->version, "enroll")) {
		return EINVAL;
	}
	/*
	 * An enrolment is a sequence -- start, one step per capture, commit or abort -- and the
	 * trustlet keeps it in its own state. Two clients (BiometricKit's daemon and the kernel's IOKit
	 * client) interleaved into it would each get half of the other's finger, so the first one to
	 * start owns the sequence until it commits or aborts. Anyone else is refused with EBUSY, which
	 * the caller reports as "the scanner is busy" -- the truth, and not a lost capture.
	 */
	lck_mtx_lock(fp_lock);
	if (fp_bio_owner != 0 && fp_bio_owner != pid) {
		int owner = fp_bio_owner;

		lck_mtx_unlock(fp_lock);
		fp_say("enroll: %s refused: pid %d is inside an enrolment\n", fp_op_name(VAYU_FP_TA_ENROLL),
		    owner);
		enroll->result = -EBUSY;
		return EBUSY;
	}
	if (enroll->action == VAYU_FP_ENROLL_START) {
		fp_bio_owner = pid;
	}
	lck_mtx_unlock(fp_lock);
	memset(&request, 0, sizeof(request));
	request.en_finger = enroll->action == VAYU_FP_ENROLL_FINISH ? enroll->finger_id : 0;
	request.en_flags = enroll->action;
	enroll->magic = VAYU_FP_MAGIC;
	enroll->version = VAYU_FP_VERSION;
	/* what the caller will give, so that the trustlet's own count can be reported back to it */
	wanted = enroll->samples_wanted;
	if (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {
		int32_t ta_rc = -1;
		if (enroll->action == VAYU_FP_ENROLL_START) {
			fp_gf_cancel_req = 0;
			fp_gf_enroll_fid = 0;
			fp_gf_enroll_done = 0;
			error = vayu_fp_ta_gf_enroll_start(0, &ta_rc);
			if (error != 0) {
				fp_say("enroll(gf_real): START failed err=%d ta_rc=%d\n", error, ta_rc);
				enroll->result = -error;
				lck_mtx_lock(fp_lock); fp_bio_owner = 0; lck_mtx_unlock(fp_lock);
				return error;
			}
			enroll->finger_id = 0;
			enroll->samples_done = 0;
			enroll->result = 0;
			return 0;
		} else if (enroll->action == VAYU_FP_ENROLL_STEP) {
			uint64_t end_us = fp_now_us() + 4500000ULL;
			bool allow_high = true;
			while (fp_now_us() < end_us) {
				if (fp_gf_cancel_req != 0) {
					enroll->result = -ECANCELED;
					return ECANCELED;
				}
				uint32_t rem_ms = (uint32_t)((end_us - fp_now_us()) / 1000ULL);
				if (rem_ms == 0) break;
				bool fired = fp_wait_irq_rising(rem_ms > 1000u ? 1000u : rem_ms, allow_high);
				allow_high = false;
				if (fp_gf_cancel_req != 0) {
					enroll->result = -ECANCELED;
					return ECANCELED;
				}
				if (!fired) continue;
				uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
				error = vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &ta_rc);
				fp_say("enroll(gf_real): IRQ err=%d ta_rc=%d irq=%#x op=%u mode=%u grp=%u fid=%u rem=%u\n",
				    error, ta_rc, irq_type, op, mode, grp, fid, rem);
				if (error != 0 || ta_rc != 0 || (irq_type & 0x80u) == 0) {
					delay_for_interval(50000, NSEC_PER_USEC);
					continue;
				}
				/* Require a real TA-assigned finger_id (ignore rejected/empty images) */
				if (fid == 0 && fp_gf_enroll_fid == 0) {
					fp_say("enroll(gf_real): image ignored (fid=0 rem=%u), waiting for next touch\n", rem);
					delay_for_interval(80000, NSEC_PER_USEC);
					continue;
				}
				if (fid != 0) fp_gf_enroll_fid = fid;
				if (fp_enroll_rem != 0 && wanted != 0 && rem <= wanted) {
					fp_gf_enroll_done = wanted - rem;
					enroll->samples_wanted = wanted;
				} else {
					fp_gf_enroll_done++;
					enroll->samples_wanted = fp_gf_enroll_done + rem;
				}
				enroll->finger_id = fp_gf_enroll_fid;
				enroll->samples_done = fp_gf_enroll_done;
				enroll->result = 0;
				fp_say("enroll(gf_real): STEP captured! fid=%u done=%u total=%u ta_rem=%u irq=%#x\n",
				    fp_gf_enroll_fid, fp_gf_enroll_done, enroll->samples_wanted, rem, irq_type);
				return 0;
			}
			enroll->result = -EAGAIN;
			return EAGAIN;
		} else if (enroll->action == VAYU_FP_ENROLL_FINISH) {
			uint32_t fid = enroll->finger_id != 0 ? enroll->finger_id : fp_gf_enroll_fid;
			memset(enroll->token, 0, sizeof(enroll->token));
			error = vayu_fp_ta_gf_enroll_save(0, fid, enroll->token, &ta_rc);
			enroll->finger_id = fid;
			enroll->result = error != 0 ? -error : 0;
			lck_mtx_lock(fp_lock);
			fp_bio_owner = 0;
			if (error == 0) {
				if (fp_bio_enrolled < VAYU_FP_MAX_FINGERS) fp_bio_enrolled++;
				fp_enroll_guard_until_us = fp_now_us() + 45000000ULL;
			}
			lck_mtx_unlock(fp_lock);
			fp_say("enroll(gf_real): FINISH save fid=%u err=%d ta_rc=%d\n", fid, error, ta_rc);
			return error;
		} else {
			fp_gf_cancel_req = 1;
			(void)vayu_fp_ta_gf_cancel(&ta_rc);
			lck_mtx_lock(fp_lock); fp_bio_owner = 0; fp_enroll_guard_until_us = 0; lck_mtx_unlock(fp_lock);
			enroll->result = 0;
			return 0;
		}
	}
	error = fp_op_enroll(&request);
	if (error != 0) {
		enroll->result = -error;
		lck_mtx_lock(fp_lock);
		fp_bio_owner = 0;
		lck_mtx_unlock(fp_lock);
		return error;
	}
	enroll->finger_id = request.en_finger;
	/*
	 * The captures the trustlet holds for this finger: it answers with what is left of the run
	 * (py_remaining), so what is done is the caller's own count less that. The driver used to
	 * report 0 here, which made every enrolment look like it had taken nothing.
	 */
	if (wanted != 0 && request.en_remaining <= wanted) {
		enroll->samples_done = wanted - request.en_remaining;
	} else {
		enroll->samples_done = 0;
	}
	if (enroll->samples_wanted == 0) {
		enroll->samples_wanted = wanted;        /* the caller's own count, when it gave one */
	}
	enroll->result = 0;
	if (enroll->action == VAYU_FP_ENROLL_FINISH && enroll->finger_id != 0) {
		memset(enroll->token, 0, sizeof(enroll->token));
		error = fp_bio_token(enroll->finger_id, enroll->token);
		enroll->result = error != 0 ? -error : 0;
	}
	lck_mtx_lock(fp_lock);
	if (error != 0 || enroll->action == VAYU_FP_ENROLL_FINISH ||
	    enroll->action == VAYU_FP_ENROLL_ABORT) {
		fp_bio_owner = 0;
	}
	if (enroll->action == VAYU_FP_ENROLL_FINISH && error == 0 && fp_bio_enrolled < VAYU_FP_MAX_FINGERS) {
		fp_bio_enrolled++;              /* the trustlet holds one more; the next id list confirms */
	}
	lck_mtx_unlock(fp_lock);
	return error;
}

#define GF_ERROR_NOT_MATCH 1064

static void
fp_bio_auth_release(int pid)
{
	if (fp_auth_owner_on == 0 || pid == 0) return;
	lck_mtx_lock(fp_lock);
	if (fp_auth_owner == pid) fp_auth_owner = 0;
	lck_mtx_unlock(fp_lock);
}

/* One match, taken from the TA's answer: this file never compares a template itself. */
static int
fp_bio_auth(struct vayu_fp_auth *auth, int pid)
{
	struct vayu_fp_op_auth request;
	int error;

	if (!fp_bio_opened(auth->magic, auth->version, "auth")) {
		return EINVAL;
	}
	memset(&request, 0, sizeof(request));
	auth->magic = VAYU_FP_MAGIC;
	auth->version = VAYU_FP_VERSION;
	/* F43-11: gf_real && !fp.ta_ready -> ENOTCONN (auth) */
	{
		enum vayu_fp_f43_bio_route route = vayu_fp_f43_route_bio_op(
		    vayu_fp_ta_gf_real_enabled(), fp.ta_ready);
		if (route == VAYU_FP_F43_ROUTE_ENOTCONN) {
			fp_say("auth(gf_real): TA is not ready -> ENOTCONN (no legacy fallthrough)\n");
			auth->finger_id = 0;
			auth->result = -ENOTCONN;
			return ENOTCONN;
		}
	}
	if (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {
		int32_t ta_rc = -1;
		uint32_t wait_ms = auth->timeout_ms != 0 ? auth->timeout_ms : 5000;
		bool mismatch = false;
		uint32_t err1094_retries = 0;
		uint64_t op_id = (fp_gf_op_id_on != 0) ? ++fp_gf_op_id : 0;
		if (fp_auth_owner_on != 0) {
			lck_mtx_lock(fp_lock);
			if (fp_bio_owner != 0) {
				int owner = fp_bio_owner;
				lck_mtx_unlock(fp_lock);
				fp_say("auth(gf_real): refused: pid %d is inside an enrolment\n", owner);
				auth->finger_id = 0;
				auth->result = -EBUSY;
				return EBUSY;
			}
			if (fp_auth_owner != 0 && fp_auth_owner != pid) {
				int owner = fp_auth_owner;
				lck_mtx_unlock(fp_lock);
				fp_say("auth(gf_real): refused: pid %d is inside an authentication\n", owner);
				auth->finger_id = 0;
				auth->result = -EBUSY;
				return EBUSY;
			}
			fp_auth_owner = pid;
			lck_mtx_unlock(fp_lock);
		}
		uint32_t start_cgen = __atomic_load_n(&fp_gf_cancel_gen, __ATOMIC_ACQUIRE);
		fp_gf_cancel_req = 0;
		/* F45-01 + F46-15: hardware-accurate rising-edge debounce + hold-safe lift gate + FDT drift guard */
		if (fp_f45_cfg.f45_enabled) {
			struct vayu_f46_15_fp_hold_sm hold_sm;
			uint64_t end_us;
			if (!fp_f46_fdt_inited) {
				vayu_f46_15_fp_fdt_init(&fp_f46_fdt);
				fp_f46_fdt_inited = true;
			}
			vayu_f46_15_fp_hold_init(&hold_sm, fp_f45_cfg.lift_low_samples,
			    fp_f45_cfg.edge_high_samples, fp_f45_cfg.max_pre_drains,
			    VAYU_F46_15_FP_STUCK_HIGH_MS, VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS);
			hold_sm.recal_pending = fp_f46_recal_pending;
			auth->finger_id = 0;
			auth->result = -EAGAIN;
			/* Wait for clean air-idle LOW; NEVER recal_fdt() while GPIO 120 is HIGH (power button hold!) */
			if (fp.irq_pin != 0) {
				uint64_t lift_deadline = fp_now_us() + 400000ULL;
				while (fp_now_us() < lift_deadline && hold_sm.state != VAYU_F46_15_FP_ARMED) {
					if (fp_gf_cancel_req != 0) {
						auth->result = -ECANCELED;
						fp_bio_auth_release(pid);
						return 0;
					}
					uint64_t now_us = fp_now_us();
					int lvl = (*(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF) & TLMM_IO_IN) != 0;
					if (lvl == 0) {
						(void)vayu_f46_15_fp_fdt_note_clean_low(&fp_f46_fdt, now_us);
					}
					enum vayu_f46_15_fp_hold_action act = vayu_f46_15_fp_hold_sample(&hold_sm, lvl, now_us);
					if (act == VAYU_F46_15_FP_ACT_DRAIN) {
						uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
						int32_t d_rc = 0;
						(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
						(void)vayu_fp_ta_gf_cancel(NULL);
					} else if (act == VAYU_F46_15_FP_ACT_DEFERRED_RECAL_AIR) {
						fp_f46_recal_pending = false;
						if (vayu_f46_15_fp_recal_allowed(fp_f45_cfg.fdt_auto_recal, false,
						    VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS, VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS)) {
							fp_say("auth(f46-15): deferred clean-air FDT recal (GPIO %u LOW >= %u ms)\n",
							    fp_gpio_irq, VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS);
							(void)vayu_fp_ta_gf_recal_fdt(NULL);
							vayu_f46_15_fp_fdt_note_recalibrated(&fp_f46_fdt);
						}
					} else if (act == VAYU_F46_15_FP_ACT_STUCK_BACKOFF_NO_RECAL) {
						fp_f46_recal_pending = true;
						fp_say("auth(f46-15): GPIO %u sustained HIGH >= %u ms -> silent -EAGAIN (recal deferred until air LOW)\n",
						    fp_gpio_irq, VAYU_F46_15_FP_STUCK_HIGH_MS);
						auth->result = -EAGAIN;
						fp_bio_auth_release(pid);
						return 0;
					}
					delay_for_interval(10, NSEC_PER_MSEC);
				}
				if (hold_sm.state != VAYU_F46_15_FP_ARMED) {
					/* Power button / finger still held past 400 ms lift window: silent -EAGAIN, NO FDT wipe! */
					auth->result = -EAGAIN;
					fp_bio_auth_release(pid);
					return 0;
				}
			}
			/* Now arm AUTH_START cleanly and compute end_us AFTER lift wait (Bug D fix) */
			error = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);
			if (error != 0) {
				fp_say("auth(f45): AUTH_START err=%d ta_rc=%d\n", error, ta_rc);
				auth->finger_id = 0;
				auth->result = -error;
				fp_bio_auth_release(pid);
				return error;
			}
			end_us = vayu_f46_15_fp_compute_auth_deadline(fp_now_us(), wait_ms);
			while (fp_now_us() < end_us) {
				if (fp_gf_cancel_req != 0) {
					auth->result = -ECANCELED;
					break;
				}
				if (fp.irq_pin == 0) {
					delay_for_interval(10, NSEC_PER_MSEC);
					continue;
				}
				uint64_t now_us = fp_now_us();
				int lvl = (*(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF) & TLMM_IO_IN) != 0;
				if (lvl == 0) {
					(void)vayu_f46_15_fp_fdt_note_clean_low(&fp_f46_fdt, now_us);
				}
				enum vayu_f46_15_fp_hold_action act = vayu_f46_15_fp_hold_sample(&hold_sm, lvl, now_us);
				if (act == VAYU_F46_15_FP_ACT_NONE) {
					delay_for_interval(fp_irq_poll_us != 0 ? fp_irq_poll_us : 2000u, NSEC_PER_USEC);
					continue;
				}
				if (act == VAYU_F46_15_FP_ACT_DEFERRED_RECAL_AIR) {
					fp_f46_recal_pending = false;
					if (vayu_f46_15_fp_recal_allowed(fp_f45_cfg.fdt_auto_recal, false,
					    VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS, VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS)) {
						fp_say("auth(f46-15): deferred clean-air FDT recal during idle wait\n");
						(void)vayu_fp_ta_gf_recal_fdt(NULL);
						vayu_f46_15_fp_fdt_note_recalibrated(&fp_f46_fdt);
						auth->result = -EAGAIN;
						break;
					}
					continue;
				}
				if (act == VAYU_F46_15_FP_ACT_STUCK_BACKOFF_NO_RECAL) {
					fp_f46_recal_pending = true;
					fp_say("auth(f46-15): stuck-HIGH >= %u ms during wait -> silent -EAGAIN (no recal while HIGH)\n",
					    VAYU_F46_15_FP_STUCK_HIGH_MS);
					auth->result = -EAGAIN;
					break;
				}
				if (act == VAYU_F46_15_FP_ACT_DRAIN) {
					uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
					int32_t d_rc = 0;
					(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
					delay_for_interval(10, NSEC_PER_MSEC);
					continue;
				}
				/* act == VAYU_F46_15_FP_ACT_CAPTURE: genuine debounced rising edge */
				uint64_t clean_gap_us = fp_f46_fdt.last_clean_idle_us;
				if (fp_btn_guard >= 2) {
					fp_auth_guard_until_us = fp_now_us() + 700000ULL;
				}
				uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
				int gerr = vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &ta_rc);
				if (gerr != 0 || irq_type == 0xffffffffu || fid == 0xffffffffu) {
					fp_say("auth(f45): transient SPI/DMA err=%d irq=%#x -> silent retry\n", gerr, irq_type);
					vayu_f46_15_fp_hold_require_lift(&hold_sm);
					delay_for_interval(15, NSEC_PER_MSEC);
					continue;
				}
				if ((irq_type & VAYU_FP_F45_GF_IRQ_IMAGE) == 0u) {
					/* RESET / FDT_UP / NAV / UPDATE_BASE: NOT a finger mismatch */
					vayu_f46_15_fp_hold_require_lift(&hold_sm);
					continue;
				}
				if (ta_rc == 0 && vayu_fp_f45_finger_id_valid(fid)) {
					fp_say("auth(f45): REAL MATCH fid=%u grp=%u!\n", fid, grp);
					vayu_f46_15_fp_fdt_note_match(&fp_f46_fdt);
					fp_f46_recal_pending = false;
					auth->finger_id = fid;
					auth->result = 0;
					(void)vayu_fp_ta_gf_cancel(NULL);
					(void)fp_wait_irq_low(400);
					fp_bio_auth_release(pid);
					return 0;
				}
				if (ta_rc == VAYU_FP_F45_GF_ERR_NOT_MATCH) {
					bool accept = vayu_f46_15_fp_fdt_accept_mismatch(&fp_f46_fdt,
					    fp_now_us(), clean_gap_us, 0u);
					if (!accept && fp_f45_cfg.fdt_auto_recal) {
						/* Verify GPIO 120 is cleanly LOW on air before recalibrating FDT! */
						(void)vayu_fp_ta_gf_cancel(NULL);
						bool low_ok = fp_wait_irq_low(VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS);
						bool pin_high = (fp.irq_pin != 0) &&
						    ((*(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF) & TLMM_IO_IN) != 0);
						if (low_ok && vayu_f46_15_fp_recal_allowed(fp_f45_cfg.fdt_auto_recal,
						    pin_high, VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS,
						    VAYU_F46_15_FP_RECAL_MIN_CLEAN_LOW_MS)) {
							fp_say("auth(f46-15): air-drift FDT storm detected -> clean-air recalibrating (0 phantom -ENOENT)\n");
							(void)vayu_fp_ta_gf_recal_fdt(NULL);
							vayu_f46_15_fp_fdt_note_recalibrated(&fp_f46_fdt);
							fp_f46_recal_pending = false;
						} else {
							fp_f46_recal_pending = true;
							fp_say("auth(f46-15): air-drift storm deferred recal (GPIO %u not cleanly LOW)\n", fp_gpio_irq);
						}
						auth->result = -EAGAIN;
						break;
					}
					fp_say("auth(f45): genuine wrong finger (ta_rc=1064) -> -ENOENT + wait lift\n");
					(void)vayu_fp_ta_gf_cancel(NULL);
					(void)fp_wait_irq_low(400);
					auth->finger_id = 0;
					auth->result = -ENOENT;
					fp_bio_auth_release(pid);
					return 0;
				}
				/* Quality / partial capture code (1094..1099 etc.): silent re-arm, NEVER -ENOENT */
				fp_say("auth(f45): quality/non-match ta_rc=%d -> silent re-arm\n", ta_rc);
				(void)vayu_fp_ta_gf_cancel(NULL);
				vayu_f46_15_fp_hold_require_lift(&hold_sm);
				if (fp_gf_op_id_on != 0) op_id = ++fp_gf_op_id;
				{
					int rerr = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);
					int ioctl_rc = 0, ares = 0;
					if (!vayu_f46_15_fp_quality_retry_ok(rerr, &ioctl_rc, &ares)) {
						fp_say("auth(f46-15): quality-retry AUTH_START err=%d ta_rc=%d\n", ioctl_rc, ta_rc);
						auth->finger_id = 0;
						auth->result = ares;
						(void)vayu_fp_ta_gf_cancel(NULL);
						fp_bio_auth_release(pid);
						return ioctl_rc;
					}
				}
			}
			(void)vayu_fp_ta_gf_cancel(NULL);
			fp_bio_auth_release(pid);
			return 0;
		}
		if (fp_auth_settle == 1) {
			(void)vayu_fp_ta_gf_cancel(NULL);
			if (!fp_wait_irq_low(400)) {
				fp_say("auth(gf_real): IRQ still high after cancel\n");
			}
		} else if (fp_auth_settle >= 2) {
			/* Drain any latched Goodix IRQ via GF_CMD_IRQ before starting a fresh auth. */
			if (!fp_wait_irq_low(1)) {
				uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
				int32_t d_rc = 0;
				(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
			}
			(void)vayu_fp_ta_gf_cancel(NULL);
			(void)fp_wait_irq_low(250);
		}
		error = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);
		if (error != 0 && fp_sleep_fix != 0) {
			/* f38: recover once from transient Goodix/SPI post-sleep wake glitch */
			uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
			int32_t d_rc = 0;
			vayu_cpufreq_bio_wake();
			(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
			(void)vayu_fp_ta_gf_cancel(NULL);
			delay_for_interval(30, NSEC_PER_MSEC);
			if (fp_gf_op_id_on != 0) op_id = ++fp_gf_op_id;
			error = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);
			fp_say("auth(gf_real): post-sleep AUTH_START recovery -> err=%d ta_rc=%d\n", error, ta_rc);
		}
		if (error != 0) {
			fp_say("auth(gf_real): AUTH_START err=%d ta_rc=%d\n", error, ta_rc);
			auth->finger_id = 0;
			auth->result = -error;
			fp_bio_auth_release(pid);
			return error;
		}
		uint64_t end_us = fp_now_us() + (uint64_t)wait_ms * 1000u;
		auth->finger_id = 0;
		auth->result = -EAGAIN;
		bool allow_high = (fp_auth_settle != 1);
		while (fp_now_us() < end_us) {
			bool cancelled = fp_sleep_fix != 0 ?
			    (__atomic_load_n(&fp_gf_cancel_gen, __ATOMIC_ACQUIRE) != start_cgen) :
			    (fp_gf_cancel_req != 0);
			if (cancelled) {
				auth->result = -ECANCELED;
				break;
			}
			uint32_t rem_ms = (uint32_t)((end_us - fp_now_us()) / 1000u);
			if (rem_ms == 0) break;
			bool fired = fp_wait_irq_rising_gen(rem_ms > 1000u ? 1000u : rem_ms, allow_high,
			    start_cgen, fp_sleep_fix != 0);
			/* Goodix Milan-F latches IRQ high until GF_CMD_IRQ clears it: never ignore high IRQ when settle>=2. */
			if (fp_auth_settle < 2) allow_high = false;
			cancelled = fp_sleep_fix != 0 ?
			    (__atomic_load_n(&fp_gf_cancel_gen, __ATOMIC_ACQUIRE) != start_cgen) :
			    (fp_gf_cancel_req != 0);
			if (cancelled) {
				auth->result = -ECANCELED;
				break;
			}
			if (!fired) continue;
			if (fp_sleep_fix != 0) {
				vayu_cpufreq_bio_wake();
			}
			if (fp_btn_guard >= 2) {
				fp_auth_guard_until_us = fp_now_us() + 700000ULL;
			}
			if (fp_auth_capture_us != 0) {
				delay_for_interval(fp_auth_capture_us, NSEC_PER_USEC);
			}
			uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
			if (vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &ta_rc) == 0) {
				if ((irq_type & 0x80u) != 0) {
					if (fp_enroll_guard_until_us != 0 && fp_now_us() < fp_enroll_guard_until_us) {
						fp_enroll_guard_until_us = fp_now_us() + 45000000ULL;
					}
					if (ta_rc == 0 && fid != 0) {
						fp_say("auth(gf_real): REAL MATCH fid=%u grp=%u!\n", fid, grp);
						auth->finger_id = fid;
						auth->result = 0;
						if (fp_auth_settle != 0) {
							(void)vayu_fp_ta_gf_cancel(NULL);
							(void)fp_wait_irq_low(400);
						}
						fp_bio_auth_release(pid);
						return 0;
					}
					bool is_qual_err = (ta_rc == 1094) || (fp_qual_retry >= 2 && ta_rc >= 1094 && ta_rc <= 1099);
					if (fp_auth_retry != 0 && (ta_rc == GF_ERROR_NOT_MATCH || (is_qual_err && err1094_retries < 6))) {
						if (is_qual_err) {
							err1094_retries++;
						} else {
							mismatch = true;
						}
						fp_say("auth(gf_real): retryable ta_rc=%d, %u ms left\n", ta_rc, rem_ms);
						(void)vayu_fp_ta_gf_cancel(NULL);
						if (fp_qual_retry != 0 && fp_auth_settle >= 2 && !fp_wait_irq_low(5)) {
							uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
							int32_t d_rc = 0;
							(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
						}
						if (fp_auth_settle != 0) (void)fp_wait_irq_low(400);
						if (fp_gf_op_id_on != 0) op_id = ++fp_gf_op_id;
						if (vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc) != 0) break;
						continue;
					}
					if (fp_auth_retry != 0) {
						int32_t qres = fp_qual_retry >= 2 ? -EAGAIN : (fp_qual_retry != 0 ? -ENOENT : -EIO);
						fp_say("auth(gf_real): TA non-mismatch ta_rc=%d fid=%u (rc=%d)\n", ta_rc, fid, qres);
						(void)vayu_fp_ta_gf_cancel(NULL);
						auth->finger_id = 0;
						auth->result = qres;
						fp_bio_auth_release(pid);
						return 0;
					}
					fp_say("auth(gf_real): finger touched, no match (ta_rc=%d fid=%u)\n", ta_rc, fid);
					(void)vayu_fp_ta_gf_cancel(NULL);
					auth->finger_id = 0;
					auth->result = -ENOENT;
					fp_bio_auth_release(pid);
					return 0;
				}
			}
			delay_for_interval(fp_auth_settle >= 2 ? 10000 : 50000, NSEC_PER_USEC);
		}
		(void)vayu_fp_ta_gf_cancel(NULL);
		if (auth->result == -EAGAIN && mismatch) {
			auth->result = -ENOENT;
		}
		fp_bio_auth_release(pid);
		return 0;
	}
	error = fp_op_auth(&request);
	if (error != 0) {
		auth->finger_id = 0;
		auth->result = -error;
		return error;
	}
	if (request.au_matched == 0) {
		fp_say("auth: the TA answered, and this finger is not one of its identities\n");
		auth->finger_id = 0;
		auth->result = -EAGAIN;
		return 0;
	}
	auth->finger_id = request.au_finger;
	auth->result = 0;
	return 0;
}

static int
fp_bio_cancel(struct vayu_fp_cancel *cancel)
{
	int error;

	if (!fp_bio_opened(cancel->magic, cancel->version, "cancel")) {
		return EINVAL;
	}
	cancel->magic = VAYU_FP_MAGIC;
	cancel->version = VAYU_FP_VERSION;
	fp_enroll_guard_until_us = 0;
	fp_auth_guard_until_us = 0;
	if (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {
		int32_t ta_rc = -1;
		__atomic_add_fetch(&fp_gf_cancel_gen, 1, __ATOMIC_RELEASE);
		fp_gf_cancel_req = 1;
		error = vayu_fp_ta_gf_cancel(&ta_rc);
		if (fp_qual_retry != 0 && fp_auth_settle >= 2 && !fp_wait_irq_low(5)) {
			uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
			int32_t d_rc = 0;
			(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
		}
	} else {
		error = fp_op_cancel();
	}
	cancel->result = error != 0 ? -error : 0;
	return error;
}

/* A slot the TA is to forget: REMOVE carries it, and the TA's own status is the verdict. */
static int
fp_bio_remove(struct vayu_fp_remove *remove)
{
	struct vayu_fp_q_slot question = { 0 };
	struct vayu_fp_p_value answer = { 0 };
	uint32_t length = 0, status = 0;
	int error;

	if (!fp_bio_opened(remove->magic, remove->version, "remove")) {
		return EINVAL;
	}
	question.qs_finger = remove->finger_id;
	remove->magic = VAYU_FP_MAGIC;
	remove->version = VAYU_FP_VERSION;
	if (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {
		int32_t ta_rc = -1;
		lck_mtx_lock(fp_lock);
		fp_ids_cache_valid = false;
		lck_mtx_unlock(fp_lock);
		error = vayu_fp_ta_gf_remove(0, remove->finger_id, &ta_rc);
		remove->result = error != 0 ? -error : 0;
		return error;
	}
	error = fp_ta_invoke(VAYU_FP_TA_REMOVE, 0, &question, sizeof(question), &answer,
	    sizeof(answer), &length, &status);
	if (error != 0) {
		remove->result = -error;
		return error;
	}
	if (status != 0) {
		fp_say("remove: the TA says %#x\n", status);
		remove->result = EIO;
		return EIO;
	}
	remove->result = 0;
	return 0;
}

/*
 * A finger's presence, as the vendor's driver knows it too: the interrupt line's rising edge
 * (gf_spi.c:650-668 arms the handler on IRQF_TRIGGER_RISING). A pin whose TLMM tile was not given
 * cannot be watched, and that is ENXIO, not "no finger".
 */
static int
fp_bio_detect(struct vayu_fp_detect *detect)
{
	uint64_t deadline;

	if (!fp_bio_opened(detect->magic, detect->version, "detect")) {
		return EINVAL;
	}
	detect->magic = VAYU_FP_MAGIC;
	detect->version = VAYU_FP_VERSION;
	if (fp.irq_pin == 0) {
		detect->result = -ENXIO;
		fp_say("detect: GPIO %u has no TLMM tile (the pin table does not name it and the four-tile "
		    "read did not place it), so the line is not watched\n", fp_gpio_irq);
		return ENXIO;
	}
	deadline = fp_now_us() + (uint64_t)(detect->timeout_ms != 0 ? detect->timeout_ms : 1000) * 1000;
	for (;;) {
		uint32_t io = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);
		int level = (io & TLMM_IO_IN) != 0;

		if (fp.irq_line < 0) {
			fp.irq_line = level;
		} else if (level != fp.irq_line) {
			fp.irq_line = level;
			if (level != 0) {
				detect->result = 1;
				return 0;
			}
		}
		if (fp_now_us() >= deadline) {
			detect->result = 0;
			return 0;
		}
		delay_for_interval(fp_irq_poll_us != 0 ? fp_irq_poll_us : 2000, NSEC_PER_USEC);
	}
}

/* Whether a command is one of this face's: the seven of group 'P' and the capture's refusal. */
static bool
fp_bio_command(u_long command)
{
	switch (command) {
	case VAYU_FP_IOC_BIO_INFO:
	case VAYU_FP_IOC_BIO_IDS:
	case VAYU_FP_IOC_BIO_ENROLL:
	case VAYU_FP_IOC_BIO_AUTH:
	case VAYU_FP_IOC_BIO_CANCEL:
	case VAYU_FP_IOC_BIO_REMOVE:
	case VAYU_FP_IOC_BIO_DETECT:
	case VAYU_FP_IOC_BIO_CAPTURE:
		return true;
	default:
		return false;
	}
}

static int
fp_bio(u_long command, caddr_t data, int pid)
{
	bool first;

	/*
	 * Only a command of this face brings the client up (vayu_fp_bio_ta=1): it used to be every
	 * command that reached this file's tail -- including the loader's own group 'T' ioctls and
	 * anything unknown -- and a boot that then asked one question about the device also started the
	 * secure-world path.  fp_bio_ta_ready() costs nothing once it has answered, and answers at once
	 * when the argument is off.
	 */
	if (!fp_bio_command(command)) {
		return ENOTTY;
	}
	lck_mtx_lock(fp_lock);
	first = !fp.bio_seen;
	fp.bio_seen = true;
	lck_mtx_unlock(fp_lock);
	if (first) {
		fp_say("bio: the biometrics face is in use: first command %#lx from pid %d\n",
		    (unsigned long)command, pid);
	}
	(void)fp_bio_ta_ready();
	switch (command) {
	case VAYU_FP_IOC_BIO_INFO:
		return fp_bio_info((struct vayu_fp_info *)(void *)data);
	case VAYU_FP_IOC_BIO_IDS:
		return fp_bio_ids((struct vayu_fp_ids *)(void *)data);
	case VAYU_FP_IOC_BIO_ENROLL:
		return fp_bio_enroll((struct vayu_fp_enroll *)(void *)data, pid);
	case VAYU_FP_IOC_BIO_AUTH:
		return fp_bio_auth((struct vayu_fp_auth *)(void *)data, pid);
	case VAYU_FP_IOC_BIO_CANCEL:
		return fp_bio_cancel((struct vayu_fp_cancel *)(void *)data);
	case VAYU_FP_IOC_BIO_REMOVE:
		return fp_bio_remove((struct vayu_fp_remove *)(void *)data);
	case VAYU_FP_IOC_BIO_DETECT:
		return fp_bio_detect((struct vayu_fp_detect *)(void *)data);
	case VAYU_FP_IOC_BIO_CAPTURE:
		/*
		 * The image is the TA's (gf_ta_get_image): its dispatch code is in no source this tree
		 * holds, and reading the FIFO over this SE instead would be a protocol of our making.
		 */
		fp_say("capture: the image is the TA's, and its dispatch code is not known here\n");
		return EOPNOTSUPP;
	default:
		return ENOTTY;
	}
}

/* ---- the same face for the kernel's own client (iokit/Kernel/MiniAppleBiometric.cpp) ------------ */

int
vayu_fp_sensor_open(void)
{
	if (fp_level == 0) {
		return ENXIO;
	}
	lck_mtx_lock(fp_lock);
	fp.bio_open = true;
	lck_mtx_unlock(fp_lock);
	return 0;
}

void
vayu_fp_sensor_close(void)
{
	lck_mtx_lock(fp_lock);
	fp.bio_open = false;
	lck_mtx_unlock(fp_lock);
}

int
vayu_fp_sensor_status(struct vayu_fp_info *info)
{
	if (info == NULL) {
		return EINVAL;
	}
	if (fp_level == 0) {
		memset(info, 0, sizeof(*info));
		info->magic = VAYU_FP_MAGIC;
		info->version = VAYU_FP_VERSION;
		snprintf(info->detail, sizeof(info->detail), "the scanner's driver is not running");
		return ENXIO;
	}
	info->magic = VAYU_FP_MAGIC;
	info->version = VAYU_FP_VERSION;
	return fp_bio_info(info);
}

/*
 * The sample: the TA's, and not this file's to invent. EOPNOTSUPP says exactly that, and the caller
 * (AppleBiometricServices) reports a sensor without a capture path instead of a made-up image.
 */
int
vayu_fp_sensor_capture(uint8_t *buffer, uint32_t capacity, uint32_t *length, uint32_t timeout_ms)
{
	(void)buffer;
	(void)capacity;
	(void)timeout_ms;
	if (length != NULL) {
		*length = 0;
	}
	if (fp_level == 0) {
		return ENXIO;
	}
	fp_say("capture: the image is the TA's, and its dispatch code is not known here\n");
	return EOPNOTSUPP;
}

int
vayu_fp_sensor_detect(uint32_t timeout_ms)
{
	struct vayu_fp_detect detect = {
		.magic = VAYU_FP_MAGIC,
		.version = VAYU_FP_VERSION,
		.timeout_ms = timeout_ms,
		.result = 0,
	};
	int error;

	if (fp_level == 0) {
		return ENXIO;
	}
	error = fp_bio_detect(&detect);
	return error != 0 ? error : detect.result;
}

/* The reset pulse, which exists only behind vayu_fp_rst=1 and only then writes anything. */
int
vayu_fp_sensor_reset(void)
{
	if (fp_level < 2 || fp_rst == 0 || fp.rst_pin == 0) {
		return ENXIO;
	}
	return fp_reset_pulse() ? 0 : EIO;
}

/* The TA's own provisioning entry point: this generation's table has none, so the call is refused. */
int
vayu_fp_sensor_provision(const uint8_t *bytes, uint32_t length)
{
	(void)bytes;
	(void)length;
	if (fp_level == 0) {
		return ENXIO;
	}
	fp_say("provision: the TA's table has no provisioning entry point in this tree\n");
	return EOPNOTSUPP;
}

/* ---- the device --------------------------------------------------------------------------------- */

static int
fp_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int error = 0;

	lck_mtx_lock(fp_lock);
	if (fp_level == 0) {
		error = ENXIO;
	} else if (fp.open) {
		error = EBUSY;
	} else {
		fp.open = true;
		fp.ev_head = 0;
		fp.ev_count = 0;
	}
	lck_mtx_unlock(fp_lock);
	if (error == 0) {
		fp_say("/dev/vayu-fp is open (pid %d)\n", p != NULL ? proc_pid(p) : -1);
	}
	return error;
}

static int
fp_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(fp_lock);
	fp.open = false;
	/*
	 * A client that went away in the middle of an enrolment leaves the trustlet holding half a
	 * template; the next one to start must not be refused forever because of it.
	 */
	fp_bio_owner = 0;
	fp.ev_head = 0;
	fp.ev_count = 0;
	wakeup(&fp.ev_head);
	selwakeup(&fp.rsel);
	lck_mtx_unlock(fp_lock);
	fp_say("/dev/vayu-fp is closed: %llu event(s), %llu dropped, %llu read(s), %llu SPI "
	    "transfer(s), %llu TA call(s)\n", (unsigned long long)fp.ev_seq,
	    (unsigned long long)fp.ev_dropped, (unsigned long long)fp.reads,
	    (unsigned long long)fp.xfers, (unsigned long long)fp.ta_calls);
	return 0;
}

/*
 * write() is the probe's other half: userland/src/vayu_fp_probe.c says what it concluded and the
 * line lands in the kernel's log, so that a run whose console was lost still carries the verdict.
 * Nothing is stored and nothing is executed: one bounded line, at most, per call.
 */
static int
fp_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	char text[257];
	uint32_t want = (uint32_t)uio_resid(uio);
	int error;

	if (want == 0) {
		return 0;
	}
	if (want > sizeof(text) - 1) {
		want = sizeof(text) - 1;
	}
	error = uiomove(text, (int)want, uio);
	if (error != 0) {
		return error;
	}
	text[want] = 0;
	while (want != 0 && (text[want - 1] == '\n' || text[want - 1] == '\r')) {
		text[--want] = 0;
	}
	if (want != 0) {
		fp_say("%s\n", text);
	}
	return 0;
}

static int
fp_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	struct vayu_fp_event event;
	struct timespec step = { .tv_sec = 1, .tv_nsec = 0 };

	if (uio_resid(uio) < (user_ssize_t)sizeof(event)) {
		return EMSGSIZE;                /* one event per read, never part of one */
	}
	lck_mtx_lock(fp_lock);
	for (;;) {
		if (fp.ev_count > 0) {
			break;
		}
		if (!fp.open) {
			lck_mtx_unlock(fp_lock);
			return ENXIO;
		}
		if ((ioflag & IO_NDELAY) != 0) {
			lck_mtx_unlock(fp_lock);
			return EAGAIN;
		}
		if (msleep(&fp.ev_head, fp_lock, PRIBIO, "vayu-fp-ev", &step) == EWOULDBLOCK) {
			continue;
		}
	}
	event = fp.ring[fp.ev_head];
	fp.ev_head = (fp.ev_head + 1) % FP_EVENTS;
	fp.ev_count--;
	fp.reads++;
	lck_mtx_unlock(fp_lock);
	return uiomove((caddr_t)&event, sizeof(event), uio);
}

static int
fp_select(__unused dev_t dev, int rw, void *wql, proc_t p)
{
	int ready = 0;

	lck_mtx_lock(fp_lock);
	if ((rw & FREAD) != 0) {
		if (fp.ev_count > 0) {
			ready = 1;
		} else {
			selrecord(p, &fp.rsel, wql);
		}
	}
	lck_mtx_unlock(fp_lock);
	return ready;
}

/* One full-duplex transfer for a user buffer: the shell's own bus, for identifying the chip. */
static int
fp_ioctl_xfer(struct vayu_fp_xfer *request)
{
	uint8_t *tx = NULL, *rx = NULL;
	uint32_t length = request->length;
	int error = 0;

	if (fp_level < 2 || !fp.configured) {
		return ENXIO;
	}
	if (length == 0 || length > VAYU_FP_XFER_MAX) {
		return EINVAL;
	}
	if (request->tx_addr != 0) {
		tx = kalloc_data(length, Z_WAITOK);
		if (tx == NULL) {
			return ENOMEM;
		}
		if ((error = copyin((user_addr_t)request->tx_addr, tx, length)) != 0) {
			goto out;
		}
	}
	if (request->rx_addr != 0) {
		rx = kalloc_data(length, Z_WAITOK);
		if (rx == NULL) {
			error = ENOMEM;
			goto out;
		}
	}
	lck_mtx_lock(fp_lock);
	error = fp_xfer(tx, rx, length);
	if (error != 0) {
		fp.xfer_faults++;
	}
	lck_mtx_unlock(fp_lock);
	if (error == 0 && rx != NULL) {
		error = copyout(rx, (user_addr_t)request->rx_addr, length);
	}
out:
	if (tx != NULL) {
		kfree_data(tx, length);
	}
	if (rx != NULL) {
		kfree_data(rx, length);
	}
	return error;
}

static int
fp_ioctl_ta(struct vayu_fp_ta_call *call)
{
	uint32_t length = 0, status = 0;
	int error;

	if (call->tc_op >= VAYU_FP_TA_COUNT) {
		return EINVAL;
	}
	if (call->tc_req_len > FP_TA_REQ - sizeof(struct vayu_fp_ta_hdr) || call->tc_rsp_len > FP_TA_RSP) {
		return EINVAL;
	}
	if (call->tc_req_len > fp_ta_rows[call->tc_op].req_max) {
		fp_say("ta: %s takes at most %u request bytes, %u given\n", fp_op_name(call->tc_op),
		    fp_ta_rows[call->tc_op].req_max, call->tc_req_len);
		return EINVAL;
	}
	call->tc_result = 0;
	call->tc_status = 0;
	error = fp_ta_invoke(call->tc_op, call->tc_code, call->tc_req, call->tc_req_len, call->tc_rsp,
	    call->tc_rsp_len, &length, &status);
	call->tc_result = error;
	call->tc_status = status;
	if (error == 0) {
		call->tc_rsp_len = length;
	}
	return error;
}

static int
fp_ioctl_table(struct vayu_fp_ta_table *table)
{
	memset(table, 0, sizeof(*table));
	table->tt_count = VAYU_FP_TA_COUNT;
	for (uint32_t op = 0; op < VAYU_FP_TA_COUNT; op++) {
		struct vayu_fp_ta_info *info = &table->tt_entry[op];

		info->ti_op = op;
		info->ti_code = fp_ta_rows[op].code;
		info->ti_req_max = fp_ta_rows[op].req_max;
		info->ti_rsp_max = fp_ta_rows[op].rsp_max;
		if (fp_ta_rows[op].name != NULL) {
			strlcpy(info->ti_name, fp_ta_rows[op].name, sizeof(info->ti_name));
		}
	}
	return 0;
}

static int
fp_ioctl_ta_map(struct vayu_fp_ta_table *table)
{
	uint32_t applied = 0;

	if (table->tt_count > VAYU_FP_TA_COUNT) {
		return EINVAL;
	}
	lck_mtx_lock(fp_lock);
	for (uint32_t i = 0; i < table->tt_count; i++) {
		uint32_t op = table->tt_entry[i].ti_op;

		if (op >= VAYU_FP_TA_COUNT) {
			continue;
		}
		fp_ta_rows[op].code = table->tt_entry[i].ti_code;
		if (table->tt_entry[i].ti_code != 0) {
			applied++;
		}
	}
	lck_mtx_unlock(fp_lock);
	fp_say("ta: %u dispatch code(s) installed\n", applied);
	return 0;
}

static int
fp_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flag, struct proc *p)
{
	if (fp_level == 0) {
		return ENXIO;
	}
	switch (command) {
	case VAYU_FP_IOC_CHIP:
		fp_chip_refresh((struct vayu_fp_chip *)data, true);
		return 0;
	case VAYU_FP_IOC_STATUS:
		fp_chip_refresh((struct vayu_fp_chip *)data, false);
		return 0;
	case VAYU_FP_IOC_ENROLL:
		return fp_op_enroll((struct vayu_fp_op_enroll *)data);
	case VAYU_FP_IOC_AUTH:
		return fp_op_auth((struct vayu_fp_op_auth *)data);
	case VAYU_FP_IOC_CANCEL:
		return fp_op_cancel();
	case VAYU_FP_IOC_ID_LIST:
		return fp_op_id_list((struct vayu_fp_id_list *)data);
	case VAYU_FP_IOC_TA:
		return fp_ioctl_ta((struct vayu_fp_ta_call *)data);
	case VAYU_FP_IOC_TA_TABLE:
		return fp_ioctl_table((struct vayu_fp_ta_table *)data);
	case VAYU_FP_IOC_TA_MAP:
		return fp_ioctl_ta_map((struct vayu_fp_ta_table *)data);
	case VAYU_FP_IOC_HW:
		fp_hw_fill((struct vayu_fp_hw *)data);
		return 0;
	case VAYU_FP_IOC_XFER:
		return fp_ioctl_xfer((struct vayu_fp_xfer *)data);
	case VAYU_FP_IOC_RESET:
		if (fp_level < 2 || fp_rst == 0 || fp.rst_pin == 0) {
			return ENXIO;
		}
		return fp_reset_pulse() ? 0 : ENXIO;
	case VAYU_FP_IOC_DIAG:
		return fp_diag((struct vayu_fp_diag *)data);
	default:
		/*
		 * Two more doors, both of them real: the trusted app's loader (bsd/dev/vayu_fp_ta.c, group
		 * 'T': the probe, the image, the lookup, the send, the release) and the biometrics face
		 * (group 'P': what BiometricKit's daemon and the IOKit client speak). Each answers ENOTTY
		 * for a command it does not know.
		 */
		{
			int error = fp_bio(command, data, p != NULL ? proc_pid(p) : 0);

			return error != ENOTTY ? error : vayu_fp_ta_ioctl(command, data);
		}
	}
}

static const struct cdevsw fp_cdevsw = {
	.d_open = fp_open, .d_close = fp_close, .d_read = fp_read, .d_write = fp_write,
	.d_ioctl = fp_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = fp_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool
fp_device_make(void)
{
	int major = cdevsw_add(-1, &fp_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0660,
	    VAYU_FP_DEVICE + 5) == NULL) {
		fp_say("the device cannot be created\n");
		return false;
	}
	return true;
}

/* ---- the interrupt line, sampled ------------------------------------------------------------------ */

/*
 * This kernel has no interrupt route for a TLMM line (bsd/dev/vayu_ir.c's header says the same of the
 * QUP's own line), so the line is sampled: a change of level is the event, the rising edge being the
 * one the vendor's driver triggers on (gf_spi.c:650-668). Which interrupt class it was is the TA's
 * answer (gf_hw_get_irq_type), so the class stays IRQ_UNKNOWN until the TA is asked; the level is
 * reported exactly as the pin has it.
 */
static void
fp_sample_once(void)
{
	uint32_t io;
	int level;

	if (fp.irq_pin == 0) {
		return;
	}
	io = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);
	level = (io & TLMM_IO_IN) != 0;
	if (fp.irq_line >= 0 && level != fp.irq_line) {
		fp_ev_post(VAYU_FP_EV_IRQ, VAYU_FP_IRQ_UNKNOWN, 0, (uint32_t)level, 0, 0);
	}
	fp.irq_line = level;
}

static void fp_probe(void);

static void
fp_thread(__unused void *parameter, __unused wait_result_t result)
{
	if (fp_pause != 0) {
		delay_for_interval(fp_pause, NSEC_PER_MSEC);
	}
	fp_probe();
	while (!fp.leaving) {
		if (fp.irq_pin != 0 && fp_irq_poll_us != 0) {
			fp_sample_once();
			delay_for_interval(fp_irq_poll_us, NSEC_PER_USEC);
		} else {
			delay_for_interval(100, NSEC_PER_MSEC);
		}
	}
	thread_terminate(current_thread());
}

/* ---- boot-args and the probe --------------------------------------------------------------------- */

/* vayu_fp_ta_codes=a,b,0x..: the dispatch codes, in table order. */
static void
fp_parse_codes(const char *text)
{
	const char *c = text;
	uint32_t op = 0;

	while (*c != 0 && op < VAYU_FP_TA_COUNT) {
		uint32_t base = 10, digit;
		uint64_t value = 0;
		bool any = false;

		while (*c == ' ' || *c == ',' || *c == '\t') {
			c++;
		}
		if (*c == 0) {
			break;
		}
		if (c[0] == '0' && (c[1] == 'x' || c[1] == 'X')) {
			base = 16;
			c += 2;
		}
		while (*c != 0 && *c != ',' && *c != ' ' && *c != '\t') {
			if (*c >= '0' && *c <= '9') {
				digit = (uint32_t)(*c - '0');
			} else if (base == 16 && *c >= 'a' && *c <= 'f') {
				digit = (uint32_t)(*c - 'a' + 10);
			} else if (base == 16 && *c >= 'A' && *c <= 'F') {
				digit = (uint32_t)(*c - 'A' + 10);
			} else {
				break;
			}
			value = value * base + digit;
			any = true;
			c++;
		}
		if (any) {
			fp_ta_rows[op].code = (uint32_t)value;
			op++;
		}
	}
	fp_say("ta: %u dispatch code(s) taken from vayu_fp_ta_codes\n", op);
}

static void
fp_parse_args(void)
{
	char codes[512];
	uint64_t value = 0;

	(void)PE_parse_boot_argn("vayu_fp_real", &fp_level, sizeof(fp_level));
	(void)PE_parse_boot_argn("vayu_fp_se_phys", &value, sizeof(value));
	if (value != 0) {
		fp_se_phys = value;
	}
	value = 0;
	(void)PE_parse_boot_argn("vayu_fp_se_size", &value, sizeof(value));
	if (value != 0) {
		fp_se_size = value;
	}
	value = 0;
	(void)PE_parse_boot_argn("vayu_fp_wrap_phys", &value, sizeof(value));
	if (value != 0) {
		fp_wrap_phys = value;
	}
	(void)PE_parse_boot_argn("vayu_fp_spi_hz", &fp_spi_hz, sizeof(fp_spi_hz));
	(void)PE_parse_boot_argn("vayu_fp_gpio_reset", &fp_gpio_reset, sizeof(fp_gpio_reset));
	(void)PE_parse_boot_argn("vayu_fp_gpio_irq", &fp_gpio_irq, sizeof(fp_gpio_irq));
	(void)PE_parse_boot_argn("vayu_fp_rst_tile", &fp_rst_tile, sizeof(fp_rst_tile));
	(void)PE_parse_boot_argn("vayu_fp_irq_tile", &fp_irq_tile, sizeof(fp_irq_tile));
	(void)PE_parse_boot_argn("vayu_fp_tile_v2", &fp_tile_v2, sizeof(fp_tile_v2));
	(void)PE_parse_boot_argn("vayu_fp_rst", &fp_rst, sizeof(fp_rst));
	(void)PE_parse_boot_argn("vayu_fp_pwr", &fp_pwr, sizeof(fp_pwr));
	(void)PE_parse_boot_argn("vayu_fp_dummy", &fp_dummy, sizeof(fp_dummy));
	(void)PE_parse_boot_argn("vayu_fp_otp_addr", &fp_otp_addr, sizeof(fp_otp_addr));
	(void)PE_parse_boot_argn("vayu_fp_otp_len", &fp_otp_len, sizeof(fp_otp_len));
	(void)PE_parse_boot_argn("vayu_fp_chip_type", &fp_chip_type, sizeof(fp_chip_type));
	(void)PE_parse_boot_argn("vayu_fp_ta", &fp_ta_on, sizeof(fp_ta_on));
	(void)PE_parse_boot_argn("vayu_fp_ta_app_id", &fp_ta_app_id_arg, sizeof(fp_ta_app_id_arg));
	(void)PE_parse_boot_argn("vayu_fp_bio_ta", &fp_bio_ta, sizeof(fp_bio_ta));
	(void)PE_parse_boot_argn("vayu_fp_tz_only", &fp_tz_only, sizeof(fp_tz_only));
	(void)PE_parse_boot_argn("vayu_fp_irq_poll_us", &fp_irq_poll_us, sizeof(fp_irq_poll_us));
	(void)PE_parse_boot_argn("vayu_fp_pause", &fp_pause, sizeof(fp_pause));
	{
		uint32_t fp_f15 = 0;
		if (PE_parse_boot_argn("vayu_fp_f15", &fp_f15, sizeof(fp_f15)) && fp_f15 != 0) {
			fp_auth_retry = 1;
		}
	}
	{ uint32_t ff = 0; if (PE_parse_boot_argn("vayu_fp_f15", &ff, sizeof(ff)) && ff >= 2) fp_auth_settle = 2; }
	{ uint32_t f37 = 0; if (PE_parse_boot_argn("vayu_f37", &f37, sizeof(f37)) && f37 != 0) {
		fp_auth_settle = 2; fp_auth_owner_on = 1; fp_btn_guard = 2; fp_qual_retry = 1;
	} }
	{ uint32_t f38 = 0; if (PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) {
		fp_auth_settle = 2; fp_auth_retry = 1; fp_auth_owner_on = 1;
		fp_btn_guard = 2; fp_qual_retry = 2; fp_sleep_fix = 1;
	} }
	(void)PE_parse_boot_argn("vayu_fp_auth_settle", &fp_auth_settle, sizeof(fp_auth_settle));
	(void)PE_parse_boot_argn("vayu_fp_auth_retry", &fp_auth_retry, sizeof(fp_auth_retry));
	(void)PE_parse_boot_argn("vayu_fp_auth_capture_us", &fp_auth_capture_us, sizeof(fp_auth_capture_us));
	(void)PE_parse_boot_argn("vayu_fp_gf_op_id", &fp_gf_op_id_on, sizeof(fp_gf_op_id_on));
	(void)PE_parse_boot_argn("vayu_fp_auth_owner", &fp_auth_owner_on, sizeof(fp_auth_owner_on));
	(void)PE_parse_boot_argn("vayu_fp_enroll_rem", &fp_enroll_rem, sizeof(fp_enroll_rem));
	(void)PE_parse_boot_argn("vayu_fp_btn_guard", &fp_btn_guard, sizeof(fp_btn_guard));
	(void)PE_parse_boot_argn("vayu_fp_qual_retry", &fp_qual_retry, sizeof(fp_qual_retry));
	(void)PE_parse_boot_argn("vayu_fp_sleep_fix", &fp_sleep_fix, sizeof(fp_sleep_fix));
	/* F45-01: parse vayu_fp_f45 / vayu_f45 with explicit =0 override */
	{
		struct vayu_fp_f45_boot_inputs fin;
		memset(&fin, 0, sizeof(fin));
		fin.has_f45 = PE_parse_boot_argn("vayu_f45", &fin.f45, sizeof(fin.f45));
		fin.has_fp_f45 = PE_parse_boot_argn("vayu_fp_f45", &fin.fp_f45, sizeof(fin.fp_f45));
		fin.has_fdt_recal = PE_parse_boot_argn("vayu_fp_fdt_recal", &fin.fdt_recal, sizeof(fin.fdt_recal));
		vayu_fp_f45_resolve_cfg(&fin, &fp_f45_cfg);
		fp_say("f45: enabled=%d fdt_recal=%d bio_sleep_fix=%d lift_low=%u edge_high=%u stuck_high_ms=%u (f46-15)\n",
		    fp_f45_cfg.f45_enabled ? 1 : 0,
		    fp_f45_cfg.fdt_auto_recal ? 1 : 0,
		    fp_f45_cfg.bio_sleep_fix ? 1 : 0,
		    fp_f45_cfg.lift_low_samples,
		    fp_f45_cfg.edge_high_samples,
		    VAYU_F46_15_FP_STUCK_HIGH_MS);
	}

	if (fp_dummy > 4) {
		fp_dummy = 4;
	}
	if (fp_chip_type > VAYU_FP_CHIP_3658DN3) {
		fp_chip_type = VAYU_FP_CHIP_UNKNOWN;
	}
	if (PE_parse_boot_argn("vayu_fp_ta_codes", codes, sizeof(codes))) {
		fp_parse_codes(codes);
	}
}

/*
 * The probe: the SE (read only below vayu_fp_real=2, configured at 2 and above), the two pins as far
 * as their tiles are known, the sensor's id and OTP over that bus, and the TA client when it was
 * asked for. Each step says what it found, a step that fails does not stop the next one, and the node
 * is made even then, so that a run can be inspected.
 */
static void
fp_probe(void)
{
	if (fp_tz_only != 0) {
		fp.se = 0;
		fp.wrapper = 0;
		fp_say("se: skipped (vayu_fp_tz_only=1: QUPv3 wrapper 0 SE3 %#llx is TZ-owned; zero AP SPI MMIO)\n",
		    (unsigned long long)fp_se_phys);
	} else {
		fp.se = ml_io_map((vm_offset_t)fp_se_phys, (vm_size_t)fp_se_size);
		fp.wrapper = ml_io_map((vm_offset_t)fp_wrap_phys, (vm_size_t)FP_WRAPPER_SIZE);
		if (fp.se == 0) {
			fp_say("the SE at %#llx could not be mapped\n", (unsigned long long)fp_se_phys);
		} else {
			fp_say("se: %#llx..%#llx mapped: status %#x, fw %#x, if_fifo_disable %u\n",
			    (unsigned long long)fp_se_phys, (unsigned long long)(fp_se_phys + fp_se_size - 1),
			    se_rd(SE_GENI_STATUS), se_rd(GENI_FW_REVISION_RO),
			    se_rd(GENI_IF_FIFO_DISABLE_RO) & 1);
			fp_say("se: clk_ctrl_ro %#x, m_clk_cfg %#x, clk_sel %#x\n", se_rd(GENI_CLK_CTRL_RO),
			    se_rd(GENI_SER_M_CLK_CFG), se_rd(SE_GENI_CLK_SEL));
			fp.chip.fc_flags |= VAYU_FP_CF_SE_READY;
		}
		if (fp.wrapper != 0) {
			fp_say("qup: wrapper %#llx, revision %#x\n", (unsigned long long)fp_wrap_phys,
			    *(volatile uint32_t *)(fp.wrapper + QUPV3_HW_VER));
		}
	}

	fp.rst_pin = fp_pin_map(fp_pin_tile(fp_gpio_reset, fp_rst_tile, "rst"), fp_gpio_reset, "rst");
	fp.irq_pin = fp_pin_map(fp_pin_tile(fp_gpio_irq, fp_irq_tile, "irq"), fp_gpio_irq, "irq");
	if (fp.rst_pin != 0) {
		fp.chip.fc_flags |= VAYU_FP_CF_RST_PIN;
	}
	if (fp.irq_pin != 0) {
		fp.chip.fc_flags |= VAYU_FP_CF_IRQ_PIN;
	}
	fp_pin_report("rst", fp.rst_pin, fp_gpio_reset);
	fp_pin_report("irq", fp.irq_pin, fp_gpio_irq);

	if (fp_level >= 2 && fp_pwr != 0) {
		uint32_t addr = vayu_rpmh_address("ldoa17");
		if (addr == 0) {
			fp_say("power: vayu_fp_pwr=%u: no cmd-db address for ldoa17 (pm8150_l17)\n", fp_pwr);
		} else {
			uint32_t cmds[3] = { addr, addr + 8, addr + 4 };
			uint32_t vals[3] = { 3000, 7, 1 }; /* 3.0 V, PMIC5 LDO HPM, enable */
			if (vayu_rpmh_send(cmds, vals, 3, "vayu-fp")) {
				delay(10000);
				fp_say("power: ldoa17 (pm8150_l17, %#x) 3000 mV HPM vote accepted\n", addr);
			} else {
				fp_say("power: ldoa17 (%#x) RPMh vote did not complete\n", addr);
			}
		}
	}
	if (fp_level >= 2 && fp_rst != 0) {
		(void)fp_reset_pulse();
	} else if (fp_rst != 0) {
		fp_say("rst: vayu_fp_rst=%u ignored at vayu_fp_real=%u (needs vayu_fp_real>=2): GPIO %u not driven\n",
		    fp_rst, fp_level, fp_gpio_reset);
	}
	lck_mtx_lock(fp_lock);
	if (fp_level >= 2 && fp.se != 0) {
		if (fp_se_configure()) {
			uint32_t id = 0;
			int chip_error = fp_milan_chip_id(&id);

			/* F45-01: reject dead-bus 0x00000000 / 0xffffffff chip_id */
			if (chip_error == 0 && vayu_fp_f45_chip_id_valid(id)) {
				fp.chip.fc_chip_id = id;
				fp.chip.fc_flags |= VAYU_FP_CF_PROBED;
				fp_say("chip: register %#06x answers %#010x\n", GF_REG_CHIP_ID, id);
			} else if (chip_error == 0) {
				fp.chip.fc_chip_id = id;
				fp_say("chip: register %#06x returned dead-bus %#010x (all-0x00/0xFF rejected)\n",
				    GF_REG_CHIP_ID, id);
			} else {
				fp_say("chip: register %#06x did not answer (%d): the SE is configured, the "
				    "part is not (vayu_fp_rst=1 pulses GPIO %u, in case the loader left it in "
				    "reset)\n", GF_REG_CHIP_ID, chip_error, fp_gpio_reset);
			}
			if (fp_otp_len != 0 && fp_milan_otp() == 0) {
				fp.chip.fc_flags |= VAYU_FP_CF_OTP;
			}
			fp_say("chip: the IMAGE configuration register %#06x and the rescan one %#06x are "
			    "the TA's to write; its OTP check rewrites the first\n", GF_REG_CONFIG_IMAGE,
			    GF_REG_RESCAN);
		}
	} else if (fp.se != 0) {
		fp_say("se: read only (vayu_fp_real=%u): nothing is configured, no transfer is made\n",
		    fp_level);
	}
	lck_mtx_unlock(fp_lock);

	if (fp_level >= 3 && fp_ta_on != 0) {
		fp.ta_tried = true;
		if (fp_ta_start()) {
			fp.chip.fc_flags |= VAYU_FP_CF_TA;
		}
	} else if (fp_level >= 3) {
		fp_say("ta: vayu_fp_real=%u needs vayu_fp_ta=1 for the trusted app's client\n", fp_level);
	} else if (fp_bio_ta != 0) {
		fp_say("ta: vayu_fp_bio_ta=1: the client comes up with the first operation of the biometrics "
		    "face (vayu_fp_real=%u)\n", fp_level);
	}

	fp.irq_line = -1;
	if (fp.irq_pin != 0 && fp_irq_poll_us != 0) {
		fp.chip.fc_flags |= VAYU_FP_CF_IRQ_SAMPLED;
		fp_say("irq: GPIO %u sampled every %u us; a change of level is the event\n", fp_gpio_irq,
		    fp_irq_poll_us);
	}
	(void)fp_device_make();
	fp_say("probe done: flags %#x, node %s\n", fp.chip.fc_flags, VAYU_FP_DEVICE);
}

void
vayu_fp_init(void)
{
	thread_t thread;

	fp_parse_args();
	if (fp_level == 0) {
		if (fp_rst != 0 || fp_ta_on != 0 || fp_tile_v2 != 0) {
			fp_say("off: vayu_fp_real=0 (got vayu_fp_rst=%u vayu_fp_ta=%u vayu_fp_tile_v2=%u): "
			    "pass vayu_fp_real=1 (read-only), 2 (SPI probe; +vayu_fp_rst=1 for GPIO %u reset), "
			    "or 3 (+vayu_fp_ta=1 for TA)\n", fp_rst, fp_ta_on, fp_tile_v2, fp_gpio_reset);
		}
		return;
	}
	/*
	 * The trusted app's loader reads vayu_fp_ta_load and vayu_fp_ta_name here, and nothing else: it
	 * maps no memory, reads no file and makes no call until an ioctl asks it to (VAYU_FP_IOC_DIAG).
	 */
	vayu_fp_ta_init(fp_level);
	fp_say("vayu_fp_real=%u: se %#llx (%llu bytes), reset GPIO %u, irq GPIO %u; the probe places "
	    "the two pins in their tiles (vayu_fp_rst_tile / vayu_fp_irq_tile override)\n", fp_level,
	    (unsigned long long)fp_se_phys, (unsigned long long)fp_se_size, fp_gpio_reset,
	    fp_gpio_irq);
	if (kernel_thread_start(fp_thread, NULL, &thread) != KERN_SUCCESS) {
		fp_say("the probe's thread cannot be started\n");
		return;
	}
	thread_deallocate(thread);
}

/*
 * On the way back to the loader and on a panic: stop a transfer in flight with the bounded
 * cancel-then-abort and say so, through loader_log_putc() only -- interrupts are off here, so no
 * lock, no sleep and no printf.
 */
void
vayu_fp_quiesce(void)
{
	char line[192];
	uint32_t irq, status;
	int how;

	fp.leaving = true;
	vayu_fp_ta_quiesce();
	if (fp.se == 0) {
		return;
	}
	status = se_rd(SE_GENI_STATUS);
	if ((status & M_ACTIVE) == 0) {
		return;
	}
	irq = se_rd(SE_GENI_M_IRQ_STATUS);
	how = fp_se_stop(STOP_TIMEOUT_US);
	snprintf(line, sizeof(line), "vayu-fp: quiesce: a transfer was active (status %#x, irq %#x), "
	    "stopped by %s\n", status, irq, how == 1 ? "cancel" : how == 2 ? "abort" : "neither");
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}
