/*
 * vayu_fp_probe: what the fingerprint scanner of the POCO X3 Pro (vayu, SM8150-AC) actually is,
 * asked once and answered in one place.
 *
 * The scanner is a Goodix part in the power button: reset on TLMM 37, interrupt on TLMM 120, and
 * its bus is QUPv3 wrapper 0's serial engine 3 at 0x88c000 (vayu-sm8150.dtsi:449-455 and
 * /soc/fingerprint_goodix). The secure half of it is the signed Goodix application "gfvayu" in
 * TrustZone. bsd/dev/vayu_fp.c owns every register and every call; this program asks it
 * (VAYU_FP_IOC_DIAG) and prints the answer, then hands the same lines back through write() so that
 * the kernel's log -- and the loader's live.txt -- carry the verdict of the run that produced it.
 *
 * Three questions, and the driver answers each with what it read rather than with what it expects:
 *
 *   the bus    is the QUP wrapper alive, and is the serial engine in SPI mode? fw_revision's
 *              protocol field and m_clk_cfg's divider are the SE's own words.
 *   the pins   what are the two TLMM blocks now? The DT does not say which tile GPIO 37 and 120
 *              live in; the driver finds that itself (by reading, never by writing) and says so in
 *              its log, and a pin it could not place is reported as not mapped, never as "low".
 *   the part   does anything answer Goodix's own read frame at register 0x0000? The four bytes are
 *              printed as they came; a frame that came back all zeros or all ones is no answer, and
 *              this program does not turn either into a model name. The numeric ids of the Milan
 *              series (GF_CHIP_5658ZN1, 5658ZN2, 3658DN3 -- the names gfvayu.b02 logs) are in no
 *              source this tree holds, so a part is identified as "a part that answers Goodix's
 *              frame", and vayu_fp_chip_type=N is how a model is declared.
 *
 * Boot-args the driver reads (every one of them default 0; without vayu_fp_real nothing exists):
 *   vayu_fp_real=2            the SE is configured and the part can be read
 *   vayu_fp_ta_load=1         the trusted app's bundle may be written into the qseecom region
 *   vayu_fp_rst_tile=T        the TLMM tile of GPIO 37 by hand (default 0: the driver places the pin
 *   vayu_fp_irq_tile=T        itself -- from its pin table, or by reading the four TLMM tiles, and
 *                             it reports which on its own line of the log)
 *   vayu_fp_ta_name=NAME      the application, "gfvayu" by default
 *
 * Nothing here writes the flash, the PMIC or a pin. The only memory the driver can write is the
 * qseecom region, and only with vayu_fp_ta_load=1.
 *
 * Usage: vayu_fp_probe [-n] [-h]
 *   -n  do not hand the report back through the device (the log then has only the driver's line)
 *   -h  this text
 *
 * Exit status: 0 a part answered or the application is up; 1 some step failed (dg_result says
 * which); 2 /dev/vayu-fp cannot be opened (the driver is not running: vayu_fp_real=0); 3 the driver
 * ran and nothing established the sensor.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "vayu_fp.h"

#define PROBE_LINE      240

static const char *
verdict_name(uint32_t verdict)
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
		return "a part answered Goodix's own read frame: the four bytes are above";
	case VAYU_FP_DIAG_TA_READY:
		return "the application's image is in the qseecom region and QSEEOS knows it";
	default:
		return "nothing was read";
	}
}

static const char *
image_name(uint32_t image)
{
	switch (image) {
	case VAYU_FP_TA_IMAGE_READ:
		return "read and checked, not written (vayu_fp_ta_load=0)";
	case VAYU_FP_TA_IMAGE_PLACED:
		return "written into the qseecom region";
	case VAYU_FP_TA_IMAGE_FAILED:
		return "a step failed";
	default:
		return "not read";
	}
}

static const char *
elf_name(uint32_t elf_class)
{
	return elf_class == 1 ? "ELF32" : elf_class == 2 ? "ELF64" : "?";
}

/* One report line, printed and -- unless -n -- handed to the driver, whose log the loader keeps. */
static void
say(int fd, int echo, const char *format, ...)
{
	char text[PROBE_LINE];
	va_list list;
	size_t length;
	ssize_t ignored;

	va_start(list, format);
	length = (size_t)vsnprintf(text, sizeof(text), format, list);
	va_end(list);
	if (length >= sizeof(text)) {
		length = sizeof(text) - 1;
	}
	(void)fputs(text, stdout);
	if (echo && fd >= 0) {
		ignored = write(fd, text, length);
		(void)ignored;          /* the log is a courtesy: a driver without d_write is no error */
	}
}

static void
usage(void)
{
	(void)fputs("usage: vayu_fp_probe [-n] [-h]\n"
	    "  -n  do not hand the report back through /dev/vayu-fp\n"
	    "  -h  this text\n", stderr);
}

int
main(int argc, char **argv)
{
	struct vayu_fp_diag diag;
	int echo = 1;
	int fd, option;

	while ((option = getopt(argc, argv, "nh")) != -1) {
		switch (option) {
		case 'n':
			echo = 0;
			break;
		case 'h':
			usage();
			return 0;
		default:
			usage();
			return 2;
		}
	}

	fd = open(VAYU_FP_DEVICE, O_RDWR);
	if (fd < 0) {
		(void)fprintf(stderr, "vayu_fp_probe: %s: %s; the driver is not running, so "
		    "vayu_fp_real=0 was the boot's answer\n", VAYU_FP_DEVICE, strerror(errno));
		return 2;
	}

	memset(&diag, 0, sizeof(diag));
	if (ioctl(fd, VAYU_FP_IOC_DIAG, &diag) != 0) {
		(void)fprintf(stderr, "vayu_fp_probe: VAYU_FP_IOC_DIAG: %s\n", strerror(errno));
		(void)close(fd);
		return 2;
	}

	say(fd, echo, "probe: vayu_fp_real=%u\n", diag.dg_level);
	say(fd, echo, "probe: qup wrapper %#llx, revision %#x%s\n",
	    (unsigned long long)diag.dg_wrapper_phys, diag.dg_wrapper_rev,
	    diag.dg_wrapper_rev == 0 || diag.dg_wrapper_rev == 0xffffffffu ? " (does not answer)" : "");
	say(fd, echo, "probe: se3 %#llx: status %#x, fw %#x (protocol %u, version %u), if_fifo_disable "
	    "in the driver's line\n", (unsigned long long)diag.dg_se_phys, diag.dg_se_status,
	    diag.dg_se_fw_revision, diag.dg_se_protocol, diag.dg_se_fw_revision & 0xffu);
	say(fd, echo, "probe: se3 clock: m_clk_cfg %#x (enabled %u, divider %u), clk_sel %#x, %u Hz; "
	    "configured %s\n", diag.dg_se_clk_cfg, diag.dg_se_clk_cfg & 0x1u,
	    (diag.dg_se_clk_cfg >> 4) & 0xffffu, diag.dg_se_clk_sel, diag.dg_se_spi_hz,
	    diag.dg_se_configured != 0 ? "yes" : "no");
	say(fd, echo, "probe: reset GPIO %u: cfg %#x, io %#x%s\n", diag.dg_rst_gpio, diag.dg_rst_cfg,
	    diag.dg_rst_io, diag.dg_rst_cfg == 0 && diag.dg_rst_io == 0 ? " (not mapped)" : "");
	say(fd, echo, "probe: interrupt GPIO %u: cfg %#x, io %#x%s\n", diag.dg_irq_gpio,
	    diag.dg_irq_cfg, diag.dg_irq_io,
	    diag.dg_irq_cfg == 0 && diag.dg_irq_io == 0 ? " (not mapped)" : "");
	say(fd, echo, "probe: chip id at register 0x0000: %#010x, %s; declared type %u\n",
	    diag.dg_chip_id, diag.dg_chip_answer != 0 ? "the part drove MISO" : "blank (no answer)",
	    diag.dg_chip_type);
	say(fd, echo, "probe: trusted app: level %u, vayu_fp_ta_load=%u, image %s, %u segment(s) (%s), "
	    "%llu header bytes, %llu section bytes, %llu image bytes, placed %#llx\n",
	    diag.dg_ta_level, diag.dg_ta_load, image_name(diag.dg_ta_image), diag.dg_ta_segments,
	    elf_name(diag.dg_ta_elf_class), (unsigned long long)diag.dg_ta_header_bytes,
	    (unsigned long long)diag.dg_ta_files_bytes, (unsigned long long)diag.dg_ta_image_bytes,
	    (unsigned long long)diag.dg_ta_placed_phys);
	say(fd, echo, "probe: app id %#x, ready %u, the staging step says %d%s%s\n", diag.dg_ta_app_id,
	    diag.dg_ta_ready, diag.dg_ta_result, diag.dg_ta_note[0] != 0 ? ": " : "",
	    diag.dg_ta_note);
	say(fd, echo, "probe: DIAGNOSIS %u: %s\n", diag.dg_verdict, verdict_name(diag.dg_verdict));
	if (diag.dg_result != 0) {
		say(fd, echo, "probe: a step failed: %d (%s)\n", diag.dg_result,
		    strerror(diag.dg_result > 0 ? diag.dg_result : -diag.dg_result));
	}
	if (diag.dg_chip_answer != 0) {
		say(fd, echo, "probe: the part speaks Goodix's framing, which is the family gfvayu "
		    "drives (Milan: 5658ZN1/5658ZN2/3658DN3 in its own log). FPC parts do not answer "
		    "this frame, and this id is not one this tree has a name for: the model needs the "
		    "TA's own answer (gf_ta_get_device_info) or vayu_fp_chip_type\n");
	}

	(void)close(fd);
	if (diag.dg_result != 0) {
		return 1;
	}
	if (diag.dg_verdict != VAYU_FP_DIAG_CHIP_ID && diag.dg_verdict != VAYU_FP_DIAG_TA_READY) {
		return 3;
	}
	return 0;
}
