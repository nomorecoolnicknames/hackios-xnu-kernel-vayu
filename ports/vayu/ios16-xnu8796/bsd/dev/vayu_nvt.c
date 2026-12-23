/*
 * The touch screen of the POCO X3 Pro (vayu): a Novatek NT36672C behind the SPI pins of
 * QUPv3 wrapper 2, serial engine 0 (the controller at 0x00c80000), as a source of touches
 * for /dev/hakios-touch (sys/hakios.input.h). Only with boot-args
 * touchscreen=1 touch_driver=nvt (bit-banged) or touchscreen=1 nvt_qup=1 /
 * touch_driver=nvt_qup (QUPv3): every pin and address below belongs to this phone.
 *
 * This is the second touch driver in the kernel: redwood's Goodix GT9916/FocalTech FT3680
 * driver (bsd/dev/hakios.goodix.c) is for a different SoC and a different controller, and
 * hakios_input_init() starts that one unless touch_driver=nvt / nvt_qup (or nvt_qup=1) is
 * given. QEMU and redwood therefore behave exactly as before.
 *
 * There is no SPI, clock, pin or regulator framework in this kernel, and the boot loader
 * has no SPI or GPIO service either (its only shared services are the log, the storage and
 * the charger state). The existing Goodix driver talks to the SoC's registers directly
 * with ml_io_map(); this one does the same.
 *
 * The vayu bus is QUPv3 SPI, not bit-banged GPIO. Start the kernel with
 * "touchscreen=1 nvt_qup=1" (or "touch_driver=nvt_qup"): the loader muxes GPIO 55-58 to
 * qup17 and applies reset/VDDIO, and bsd/dev/vayu_qup_spi.c drives spi@c80000. XNU does
 * not write TLMM on this phone. Without nvt_qup the old bit-banged path below is selected;
 * it is kept for the record, but on vayu it writes the wrong TLMM tile and was the path
 * that never saw data.
 *
 *   pins    the vendor pinctrl window is 0x03000000; its four tiles are at +0x100000
 *           (west), +0x500000 (east), +0x900000 (north), +0xd00000 (south), so pins
 *           55-58 are 0x03d00000 + 0x1000 * pin, reset GPIO12 is 0x0390c000, and
 *           VDDIO GPIO100/INT GPIO122 are in the south tile. The old code below uses
 *           the bare 0x03000000 + 0x1000 * pin and is not the QUP path.
 *           MISO gpio55, MOSI gpio56, SCLK gpio57, CS gpio58 -- the device tree's
 *           "qup17" group; reset gpio12, interrupt gpio122, I/O supply enable gpio100
 *   bus     the four pins driven by hand in SPI mode 0. The serial engine is left alone:
 *           its clocks are votes in GCC (QUPV3_WRAP2_S0 at 0x1e148, votes at 0x52014
 *           bits 1, 2 and 4) and that path is not needed to read a 65-byte report every
 *           8 ms. The pins are muxed away from "qup17" to plain GPIO first.
 *   chip    Novatek NT36672C, the controller the phone's own kernel drives as
 *           drivers/input/touchscreen/nt36672c (MiCode, branch vayu-r-oss). Its SPI
 *           protocol, from that driver (nt36xxx.c, CTP_SPI_READ/WRITE and nvt_set_page):
 *             write: TX[0] = register | 0x80, then the data
 *             read:  TX[0] = register & 0x7f, then zeros; the chip returns two dummy
 *                    bytes followed by the data
 *             page:  write { 0xff, address >> 15, address >> 7 } first; the low seven
 *                    bits of the address then select the register in the page
 *           The report is 10 records of 6 bytes at the event-buffer page:
 *             byte 0: [7:3] finger (1..10), [2:0] 1 = down, 2 = move
 *             bytes 1,2: x and y, high 8 bits; byte 3: low 4 bits of each
 *           Panel size and firmware version come from the firmware-info block at
 *           event-buffer + 0x78 (the vendor's nvt_get_fw_info()).
 *   power   the panel's I/O supply is a fixed regulator on gpio100, enable active high,
 *           marked regulator-boot-on with a 4 ms startup delay; reset is active low.
 *
 * No interrupt is used: the driver reads the event buffer every touch_poll_us
 * microseconds (8000), whether or not the interrupt line moved; a report is
 * kept by the chip, so a missed edge is not a lost touch. Since S8 the default is the
 * panel's own 240 Hz (touch_hz=240, 4166 us): 8000 us is what touch_poll_us=N gives. touch_flip=N mirrors the
 * coordinates as in the Goodix driver. nvt_spi_us=N sets the bit-bang half period
 * (1 us by default, about 500 kHz).
 *
 * touch_hz=N instead samples the panel at N Hz (touch_hz=240: every 4166 us) and paces the
 * reads by their own start, so that the period is the period and not the period plus the
 * work. With the flag the page-set transfer is skipped while reports keep coming (the page
 * cannot change by itself), the timestamp handed to hakios_touch_post_at() is the instant
 * the read began rather than the instant it ended (0.85 ms earlier), and the minute line
 * reports how many reads per second and how many *new* reports per second the chip really
 * produces -- which is the number to compare with the 240 Hz Android sees. touch_hz also
 * lifts the QUP clock (vayu_qup_spi.c) to 9.6 MHz, the 10 MHz of the panel's device tree,
 * because at 960 kHz one 67-byte report costs 0.85 ms of a 4.17 ms period.
 *
 * vayu_fps_fix2=1 (default 0: the looks are paced and slept off exactly as before) puts the looks on the
 * display's own refresh grid and waits for them to the microsecond. The display driver keeps that grid
 * from the panel's frame timing engine (iokit/Kernel/MiniIOMobileFramebuffer.cpp, the same boot-arg), and
 * it does so whether or not a compositor has asked for the refreshes -- which is the hole the run of
 * 2026-11-30 showed: "nvt: fps-fix: 4999 ms: 300 looks, 0 placed on the refresh grid (300 given up)" while
 * the display driver answered "0 refreshes armed". Two things of the pacing above are guesses at 4 ms:
 * sleep_us() is delay_for_interval(), whose timer is coalesced by a kernel thread's slop -- an eighth of
 * the time left, no more than 1 ms (osfmk/arm/arm_timer.c:268,273; the test at osfmk/kern/timer_call.c:
 * 1886-1907) -- so a look that asks for 3.9 ms is woken up to 0.49 ms late; and the period is counted by
 * this driver, so the phase of the looks walks around the display's frames: the look that falls just after
 * a refresh holds a position a whole frame older than the one that falls just before it. Under the flag
 * the wait is an absolute deadline on a critical timer (no slop), and the deadline is the grid point
 * nearest to this driver's own pacing: a whole division of the frame, an eighth of a frame after its start
 * (hakios_fb_vsync_grid()). Five-second line, and no coordinates in it:
 *   nvt: fps-fix2: 5003 ms: 1201 looks (240 a second), 601 new reports (120 a second), 1201 placed on the
 *   refresh grid (0 given up, the largest move to it 902 us), 41 us late on average, 700 us the worst, a
 *   read 300 us on average, 850 us the worst, the last look 1043 us after a refresh
 * vayu_5finger_exit=1 (default 0: none of it is timed, and a look pays one test) makes five fingers held on the
 * screen for 1.5 s end the run and go back to the loader -- iola1999's gesture (k90_input.c: EXIT_FINGERS 5,
 * EXIT_HOLD_MS 1500). It fires once per run, never in the first ten seconds after the boot, and only while five
 * fingers stay down without a break: lift one and the 1.5 s begin again. Without a loader's return stub in this
 * run nothing is called -- one console line says so and the run goes on. The rules themselves are
 * sys/vayu_5finger_exit.h, tested on the host.
 *
 * nvt_cmd=0xNN sends one NVT host command (event buffer + 0x50, the register the firmware
 * download already uses for 0xAE) after the download and prints the answer: the vendor's
 * report-rate / game-mode command, if this firmware has one, is expected there.
 * touch_tail=1 prints the five bytes that follow the ten six-byte records every 750 looks:
 * they are unused by this driver, and a counter that moves at the panel's report rate would
 * be a chip-side timestamp.
 *
 * This file was written from the sources named above and has never run on the phone.
 * Code inspection says the addresses and the protocol are the vendor's; whether the
 * panel is already powered and out of reset when XNU starts, and whether the bit-banged
 * bus is fast enough for the report rate, are hypotheses for the hardware test.
 *
 * Sources: arch/arm64/boot/dts/vendor/qcom (vayu.dtb here), MiCode
 * Xiaomi_Kernel_OpenSource vayu-r-oss drivers/input/touchscreen/nt36672c/nt36xxx.c,
 * nt36xxx.h, nt36xxx_mem_map.h, and drivers/input/touchscreen/spi-xiaomi-tp.c.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/vayu_5finger_exit.h>
#include <sys/vayu_display_power.h>
#include <sys/vayu_i16_f46_15_logic.h> /* F46_15_I16_FIXES */

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

/*
 * Lines go to the loader's live log as well as printf (as hakios.buttons.c does): the loader
 * reads that ring while the kernel runs, so a bus hang on the touch path still leaves its
 * last line; printf alone only reaches the loader if the kernel comes back.
 */
extern void loader_log_putc(char c);

static int nvt_say(const char *format, ...) __printflike(1, 2);

static int
nvt_say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}
#define printf nvt_say

/*
 * The QUPv3 bus half (bsd/dev/vayu_qup_spi.c). The loader muxes GPIO 55-58 to
 * qup17 and applies reset/VDDIO; this file then speaks the same Novatek protocol
 * through the GENI serial engine instead of the (dead on vayu) bit-banged pins.
 */
extern bool vayu_qup_spi_init(void);
extern bool vayu_qup_spi_xfer(const uint8_t *tx, uint8_t *rx, uint32_t length);
extern void vayu_qup_spi_fini(void);
extern bool vayu_qup_nvt_resx(bool high);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

static bool nvt_qup;            /* boot arg nvt_qup=1 or touch_driver=nvt_qup */
/*
 * S8: 240 Hz by default, as Android reads this panel. The boot arg touch_hz=N still overrides it
 * (touch_hz=0 or touch_poll_us=N goes back to the plain sleep, 8000 us in the old default). A
 * finger-driven scroll at 120 frames a second needs the samples to come at the panel's own rate;
 * at the old 125 Hz every frame of a 120 Hz scroll had less than one new position to show.
 */
static uint32_t touch_hz = 240; /* boot arg touch_hz=N: sample at N Hz (0: touch_poll_us) */
/*
 * touch_idle_hz=N (o6; default 0: always touch_hz): with touch_hz, the panel is looked at only N times a
 * second (10..touch_hz) once no finger has been down for touch_idle_ms (default 2000), and at touch_hz again
 * from the first report of a finger. Every look is an SPI transfer this thread waits out busy (vayu_qup_spi.c
 * polls the FIFO: 149-158 us a report, 240 looks a second = 3.6-3.8 % of a core with no finger at all,
 * HEAT_REPORT.md, d1081c2), and 240 wakes a second of whatever core it runs on. The cost is the first touch
 * after a pause: it is seen up to 1/N s later (17 ms at 60).
 */
static uint32_t touch_idle_hz, touch_idle_ms = 2000;
static uint32_t vayu_nvt_idle_hz;       /* opt-in vayu_nvt_idle_hz=60 (default 0: legacy 240 Hz) F46_15_I16_FIXES */
static struct vayu_f46_15_nvt_idle nvt_f46_idle;
static uint32_t touch_idle_deep_hz = 20, touch_idle_deep_ms = 10000;
/*
 * scroll120: the display driver's once-a-second finger line (iokit/Kernel/MiniIOMobileFramebuffer.cpp).
 * It is called from this thread, not from the display driver's show(), so a second in which the
 * window server commits nothing still produces a line -- the interesting second of a scroll.
 */
extern void hakios_fb_finger_tick(void);
/*
 * vayu_fps_fix2=1: the display driver's refresh grid -- the start of the panel's next frame and the length
 * of one (iokit/Kernel/MiniIOMobileFramebuffer.cpp; false with the flag off there, and for the first
 * seconds of a run, until the panel's timing engine has answered). The looks are put on it; see the top of
 * this file. With touch_hz=0 they keep the plain sleep of touch_poll_us, grid or no grid.
 */
static uint32_t vayu_fps_fix2;
extern bool hakios_fb_vsync_grid(uint64_t *next_abs, uint64_t *period_abs);
static uint32_t nvt_host_cmd;   /* boot arg nvt_cmd=0xNN: one host command, after the download */
static bool touch_tail;         /* boot arg touch_tail=1: show the five bytes after the records */
static bool page_held;          /* the event-buffer page is selected and the last look saw data */
/*
 * scroll120b: the panel's own report rate, told apart from what this driver posted. The display
 * driver's once-a-second finger line (iokit/Kernel/MiniIOMobileFramebuffer.cpp) reads these; the
 * previous line counted only the samples hakios_touch_post_at() produced, so a finger held still
 * (or a report the driver dropped) could not be told from a slow panel.
 *
 *   fresh    looks in which the 65-byte event buffer changed -- one new position from the chip
 *   repeats  looks that saw the same non-blank report again -- the panel had nothing new
 *   max_gap  the longest wait between two fresh reports while a finger was down
 */
static volatile uint64_t nvt_fresh_total;
static volatile uint64_t nvt_dup_total;
static volatile uint64_t nvt_max_gap_abs;
static uint64_t nvt_last_fresh_abs;
static bool nvt_hop_off;        /* boot arg nvt_hop=0: send the vendor's frequency-hop disable */
static uint32_t nvt_dump;       /* boot arg nvt_dump=1: the raw report once a second under a finger */

void
hakios_nvt_stats(uint64_t *fresh, uint64_t *repeats, uint64_t *max_gap_abs)
{
	*fresh = os_atomic_load(&nvt_fresh_total, relaxed);
	*repeats = os_atomic_load(&nvt_dup_total, relaxed);
	*max_gap_abs = os_atomic_xchg(&nvt_max_gap_abs, 0, relaxed);   /* the longest since the last line */
}

/* ---- pins (TLMM) ------------------------------------------------------------------------------- */

#define TLMM_PHYS               0x03000000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm_west + 0x1000UL * (n)) /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (GPIO_CFG(n) + 4)     /* bit 0 in, bit 1 out */
#define PULL_NONE               0
#define PULL_DOWN               1
#define PULL_UP                 3

static unsigned pin_miso = 55;
static unsigned pin_mosi = 56;
static unsigned pin_clk = 57;
static unsigned pin_cs = 58;
static unsigned miso_pull = PULL_NONE;
static unsigned reset_release = 1;
static unsigned spi_mode;
static unsigned cs_active_low = 1;
static unsigned skip_rails;
static unsigned tlmm_test;
#define PIN_RESET               12
#define PIN_INT                 122
#define PIN_VDDIO               100
#define PIN_FUNCTION_SPI        1       /* "qup17" is the first mux after gpio on 55-58 (not used: bit-banged) */

static vm_offset_t tlmm_west;

static bool
tlmm_map(void)
{
	tlmm_west = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (tlmm_west == 0) {
		printf("nvt: cannot map the pins at %#lx\n", (unsigned long)TLMM_PHYS);
		return false;
	}
	return true;
}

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

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/*
 * vayu_fps_fix2: sleep until an absolute time, and be woken at it. delay_for_interval() above arms a timer
 * of this thread's own class, which the kernel coalesces by an eighth of the time left -- at 4 ms a look
 * that asked for 3.9 ms can wake 0.49 ms late (osfmk/arm/arm_timer.c:268,273; timer_call_slop() in
 * osfmk/kern/timer_call.c:1886-1907, which answers 0 for TIMER_CALL_SYS_CRITICAL). The deadline is
 * absolute, so a look that is woken late does not carry the lateness into the period after it either.
 */
static void
sleep_until(uint64_t deadline)
{
	static char sleeper;            /* (an event of this file's own: nothing ever signals it) */

	if (assert_wait_deadline_with_leeway(&sleeper, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0) ==
	    THREAD_WAITING) {
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
gpio_configure(unsigned pin, unsigned function, unsigned pull, unsigned ma, bool output)
{
	wr(GPIO_CFG(pin), pull | function << 2 | (ma / 2 - 1) << 6 | (output ? 1u << 9 : 0));
}

static void
gpio_set(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), high ? 2 : 0);
}

static bool
gpio_get(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

static void
gpio_output(unsigned pin, bool high, unsigned pull, unsigned ma)
{
	gpio_set(pin, high);            /* the level first, so that the pin never drives the wrong one */
	gpio_configure(pin, 0, pull, ma, true);
}

/* ---- SPI, on the four pins, mode 0 ------------------------------------------------------------- */

static unsigned spi_half_us = 1;

static void
spi_delay(void)
{
	delay_for_interval(spi_half_us, NSEC_PER_USEC);
}

/* CS inactive, clock idle, data out low: the idle state before the chip is powered. */
static void
spi_pins_idle(void)
{
	gpio_output(pin_cs, cs_active_low, PULL_NONE, 6);
	gpio_output(pin_clk, (spi_mode & 1) != 0, PULL_NONE, 6);
	gpio_output(pin_mosi, false, PULL_NONE, 6);
	gpio_configure(pin_miso, 0, miso_pull, 2, false);
}

/* One transaction, chip selected throughout; rx may be NULL. */
static bool
spi_xfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	bool cpol = (spi_mode & 1) != 0;

	if (nvt_qup) {
		return vayu_qup_spi_xfer(tx, rx, length);
	}

	gpio_set(pin_cs, !cs_active_low);
	gpio_set(pin_clk, cpol);
	for (uint32_t i = 0; i < length; i++) {
		uint8_t out = tx ? tx[i] : 0, in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			gpio_set(pin_mosi, out >> bit & 1);
			spi_delay();
			if (cpol) {              /* mode 3: sample on the rising edge */
				gpio_set(pin_clk, false);
				spi_delay();
				in = (uint8_t)(in << 1 | (gpio_get(pin_miso) ? 1 : 0));
				gpio_set(pin_clk, true);
			} else {                 /* mode 0: sample on the rising edge */
				gpio_set(pin_clk, true);
				spi_delay();
				in = (uint8_t)(in << 1 | (gpio_get(pin_miso) ? 1 : 0));
				gpio_set(pin_clk, false);
			}
		}
		if (rx) {
			rx[i] = in;
		}
	}
	gpio_set(pin_clk, cpol);
	gpio_set(pin_cs, cs_active_low);
	spi_delay();
	return true;
}

/* ---- the Novatek protocol ---------------------------------------------------------------------- */

#define NVT_MAX_TRANSFER        80
#define NVT_MAX_TOUCHES         10
#define NVT_RECORD_SIZE         6
#define NVT_REPORT_SIZE         (NVT_RECORD_SIZE * NVT_MAX_TOUCHES + 5)  /* 65 bytes, as the vendor reads */

#define NVT_PAGE_REG            0xff    /* "set page": { 0xff, address >> 15, address >> 7 } */
#define NVT_READ_MASK           0x7f
#define NVT_WRITE_MASK          0x80

#define NVT_CHIP_ID_PAGE        0x1f600
#define NVT_CHIP_ID_REG         0x4e
#define NVT_SWRST_N8_ADDR       0x3f0fe /* novatek,swrst-n8-addr in vayu's device tree */
#define NVT_SPI_RD_FAST_ADDR    0x3f310 /* novatek,spi-rd-fast-addr; 0 disables fast read */
#define NVT_ENG_RST_ADDR        0x7fff80

#define NVT_EVENT_MAP_FWINFO    0x78    /* the firmware-info block inside the event-buffer page */
#define NVT_EVENT_MAP_RESET_COMPLETE 0x60 /* ... and the reset-state byte the download clears */
#define NVT_EVENT_MAP_HOST_CMD  0x50    /* the one-byte host command register (see nvt_host_command) */
#define NVT_EVENT_MAP_NT36672A  0x21c00
#define NVT_EVENT_MAP_NT36675   0x22d00

static bool
nvt_write(uint8_t reg, const uint8_t *data, uint32_t length)
{
	uint8_t tx[NVT_MAX_TRANSFER];

	if (length + 1 > sizeof(tx)) {
		return false;
	}
	tx[0] = (uint8_t)(reg | NVT_WRITE_MASK);
	if (length) {
		memcpy(tx + 1, data, length);
	}
	return spi_xfer(tx, NULL, length + 1);
}

/* The chip returns two dummy bytes before the data (the vendor's CTP_SPI_READ). */
static bool
nvt_read(uint8_t reg, uint8_t *data, uint32_t length)
{
	uint8_t tx[NVT_MAX_TRANSFER], rx[NVT_MAX_TRANSFER];
	uint32_t total = length + 2;

	if (total > sizeof(tx)) {
		return false;
	}
	memset(tx, 0, total);
	tx[0] = (uint8_t)(reg & NVT_READ_MASK);
	if (!spi_xfer(tx, rx, total)) {
		return false;
	}
	memcpy(data, rx + 2, length);
	return true;
}

static bool
nvt_set_page(uint32_t address)
{
	uint8_t page[2] = { (uint8_t)(address >> 15), (uint8_t)(address >> 7) };

	return nvt_write(NVT_PAGE_REG, page, sizeof(page));
}

static bool
nvt_write_addr(uint32_t address, uint8_t value)
{
	if (!nvt_set_page(address)) {
		return false;
	}
	return nvt_write((uint8_t)address, &value, 1);
}

static bool
nvt_read_addr(uint32_t address, uint8_t *data, uint32_t length)
{
	if (!nvt_set_page(address)) {
		return false;
	}
	return nvt_read((uint8_t)address, data, length);
}

static uint32_t event_map;
static uint32_t max_x = 1080, max_y = 2400;
static uint32_t flip;

/*
 * The vendor's host command, as the stock vayu kernel implements it (nt36xxx.c):
 * the event-buffer page's register 0x50 takes one command byte, and the firmware clears the
 * register to 0 when it has carried the command out. The one command that can be named from
 * the stock binary is 0x66: nvt_switch_FreqHopEnDis() (file offset 0x9c2d34 in the stock
 * Image) writes {0x50, 0x66} with the page set to event_buffer | 0x50, sleeps 35 ms, then
 * reads register 0x50 until it answers 0 -- at most twenty times, and its caller logs
 * "switch frequency hopping disable failed!" (string at 0x214da40) when it does not.
 *
 * There is NO report-rate command in that driver: the only writes to 0x50 outside the
 * firmware download are 0x13 (sleep, sent from the suspend path) and 0x66 (this one); the
 * report-rate strings and DT properties a Xiaomi "game mode" would need are absent from the
 * Image, and nvt_xiaomi_config_info is a read-only seq_file. So nvt_rate= does not pretend to
 * change the panel; it changes how often this driver looks (see nvt_thread), and nvt_hop=0
 * is the one chip-side knob the vendor actually has.
 */
#define NVT_HOST_CMD_FREQ_HOP_DISABLE 0x66

static bool
nvt_host_command(uint8_t command)
{
	uint8_t status = 0xff;
	int polls = 0;

	if (!nvt_set_page(event_map | NVT_EVENT_MAP_HOST_CMD)) {
		printf("nvt: host command %02x: the page could not be set\n", command);
		return false;
	}
	if (!nvt_write(NVT_EVENT_MAP_HOST_CMD, &command, 1)) {
		printf("nvt: host command %02x: the write failed\n", command);
		return false;
	}
	for (polls = 1; polls <= 20; polls++) {
		sleep_ms(35);
		if (nvt_read(NVT_EVENT_MAP_HOST_CMD, &status, 1) && status == 0) {
			break;
		}
	}
	nvt_set_page(event_map);                /* the report reads start at offset 0 of this page */
	page_held = true;
	printf("nvt: host command %02x %s after %d poll(s) (register 50 last read %02x)\n", command,
	    polls <= 20 ? "done" : "NOT acknowledged", polls, status);
	return polls <= 20;
}

/* ---- the chip ----------------------------------------------------------------------------------- */

/* Pins idle, chip held in reset, then its I/O supply; the device tree gives the supply 4 ms. */
static void
power_on(void)
{
	if (nvt_qup) {
		/*
		 * The loader did this before it jumped here: GPIO100 (I/O supply) high,
		 * GPIO12 (reset) released, GPIO55-58 muxed to qup17. XNU must not write
		 * TLMM on vayu; only the read-only report in vayu_qup_spi.c looks at it.
		 */
		printf("nvt: power, reset and pins belong to the loader (QUP mode); 4 ms\n");
		sleep_ms(4);
		return;
	}
	spi_pins_idle();
	gpio_output(PIN_RESET, false, PULL_UP, 8);
	if (!skip_rails) {
		gpio_configure(PIN_INT, 0, PULL_DOWN, 8, false);
		gpio_output(PIN_VDDIO, true, PULL_NONE, 2);
	}
	sleep_ms(4);
}

static bool
nvt_fw_info(uint32_t map, uint8_t *info)
{
	uint32_t x, y;

	if (!nvt_read_addr(map | NVT_EVENT_MAP_FWINFO, info, 17)) {
		return false;
	}
	/* the firmware says its version and its complement; either all zeros or all ones is no answer */
	if ((uint8_t)(info[0] + info[1]) != 0xff || info[0] == 0 || info[0] == 0xff) {
		return false;
	}
	x = (uint32_t)info[4] << 8 | info[5];
	y = (uint32_t)info[6] << 8 | info[7];
	return x >= 100 && x <= 10000 && y >= 100 && y <= 10000;
}

/*
 * The whole 17-byte block, once per boot: this driver reads only the version pair and the panel
 * size out of it. If the firmware states its report period anywhere, it is likely here (a byte
 * 0x78 = 120 or 0xf0 = 240, a word 0x1046 = 4166 us = 240 Hz, 0x208d = 8333 us = 120 Hz).
 */
static void
nvt_fw_info_dump(const uint8_t *info, unsigned length)
{
	char text[3 * 17 + 1];
	char *p = text;

	for (unsigned i = 0; i < length && i < 17; i++) {
		*p++ = "0123456789abcdef"[info[i] >> 4];
		*p++ = "0123456789abcdef"[info[i] & 0xf];
		if (i + 1 < length && i + 1 < 17) {
			*p++ = ' ';
		}
	}
	*p = 0;
	printf("nvt: fw info %s\n", text);
}

/* ---- firmware download: vayu's NT36675 is flashless ------------------------------------------- */
/*
 * vendor nt36xxx_fw_update.c nvt_update_firmware() -> nvt_download_firmware_hw_crc() (:912-983), run every
 * boot. Pieces, all ported 1:1 except the SPI transfer size (vendor NVT_TRANSFER_LEN 63 KB per write,
 * nt36xxx.h:237; here NVT_DL_CHUNK, the page re-selected per chunk -- the chip auto-increments either way):
 * bin checks (end flag "NVT"/"MOD" per 4 KB sector, FW_VER + ~FW_VER = 0xff at need_size - 4 KB; :59-94,
 * :327-335), header parser for hw_crc chips (:148-290), SRAM writes of size+1 bytes per partition
 * (:522-616), BLD CRC banks for ILM/DLM (:673-738, hw_crc 2 = 3-byte length), BLD CRC enable, FW CRC enable,
 * boot ready, reset state >= 0xA0 (nt36xxx.c:350-410, :569-600). Addresses: NT36675_memory_map
 * (nt36xxx_mem_map.h:66-105), hw_crc = 2 (:199-202). File: fw/ of the small image; the vendor loads
 * j20s_novatek_ts_fw01.bin only for panel dsi_j20s_36_02_0a, else fw02 (nt36xxx.c:1096-1112, :1160-1172;
 * DT novatek,cfg_0/1); vayu's panel is dsi_j20s_42_02_0b (recovery dmesg :1294) -> fw02. nvt_fw=1|2.
 */
#define NVT_DL_CHUNK            2048
#define NVT_BOOT_RDY_ADDR       0x3f10d
#define NVT_ILM_LENGTH_ADDR     0x3f118
#define NVT_DLM_LENGTH_ADDR     0x3f130
#define NVT_ILM_DES_ADDR        0x3f128
#define NVT_DLM_DES_ADDR        0x3f12c
#define NVT_G_ILM_CHECKSUM_ADDR 0x3f100
#define NVT_G_DLM_CHECKSUM_ADDR 0x3f104
#define NVT_R_ILM_CHECKSUM_ADDR 0x3f120
#define NVT_R_DLM_CHECKSUM_ADDR 0x3f124
#define NVT_BLD_CRC_EN_ADDR     0x3f30e
#define NVT_BLD_ILM_DLM_CRC_ADDR 0x3f133
#define NVT_MAX_PARTS           32

static struct {
	uint32_t bin, sram, size, crc;
} nvt_parts[NVT_MAX_PARTS];
static unsigned nvt_nparts;

static uint32_t
nvt_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
nvt_fw_parse(const uint8_t *fw, uint64_t fwsize)
{
	uint64_t need = 0;
	uint32_t end, pos, info_sec = 0, ovly_sec;

	for (uint64_t i = fwsize / 4096; i > 0; i--) {
		const uint8_t *flag = fw + i * 4096 - 3;

		if ((flag[0] == 'N' && flag[1] == 'V' && flag[2] == 'T') || (flag[0] == 'M' && flag[1] == 'O' && flag[2] == 'D')) {
			need = i * 4096;
			break;
		}
	}
	if (need == 0 || (uint8_t)(fw[need - 4096] + fw[need - 4096 + 1]) != 0xff) {
		printf("nvt: firmware file: no NVT/MOD end flag or bad version bar (need %llu)\n", (unsigned long long)need);
		return false;
	}
	end = nvt_le32(fw);
	for (pos = 0x30; pos < end; pos += 0x10) {
		info_sec++;
	}
	ovly_sec = (fw[0x28] & 0x10) ? (fw[0x28] & 0x0f) : 0;
	nvt_nparts = 2 + ovly_sec + info_sec;
	if (nvt_nparts > NVT_MAX_PARTS) {
		return false;
	}
	for (unsigned i = 0; i < nvt_nparts; i++) {
		if (i < 2) {                    /* ILM, DLM: BIN, SRAM, size at 12*i; crc at 0x18 + 4*i */
			nvt_parts[i].bin = nvt_le32(fw + 12 * i);
			nvt_parts[i].sram = nvt_le32(fw + 4 + 12 * i);
			nvt_parts[i].size = nvt_le32(fw + 8 + 12 * i);
			nvt_parts[i].crc = nvt_le32(fw + 0x18 + 4 * i);
		} else {                        /* info sections at 0x30, overlays at DLM's BIN address: SRAM, size, BIN, crc */
			pos = i < 2 + info_sec ? 0x30 + 0x10 * (i - 2) : nvt_parts[1].bin + 0x10 * (i - 2 - info_sec);
			if (pos + 16 > fwsize) {
				return false;
			}
			nvt_parts[i].sram = nvt_le32(fw + pos);
			nvt_parts[i].size = nvt_le32(fw + pos + 4);
			nvt_parts[i].bin = nvt_le32(fw + pos + 8);
			nvt_parts[i].crc = nvt_le32(fw + pos + 12);
		}
		if ((uint64_t)nvt_parts[i].bin + nvt_parts[i].size > fwsize) {
			printf("nvt: firmware partition %u (bin %#x size %#x) runs past the file\n", i, nvt_parts[i].bin,
			    nvt_parts[i].size);
			return false;
		}
	}
	printf("nvt: firmware file: %u partitions (2 + %u info + %u overlay), version %#x, ILM %#x+%#x crc %#x, DLM %#x+%#x crc %#x\n",
	    nvt_nparts, info_sec, ovly_sec, fw[need - 4096], nvt_parts[0].sram, nvt_parts[0].size, nvt_parts[0].crc,
	    nvt_parts[1].sram, nvt_parts[1].size, nvt_parts[1].crc);
	return true;
}

/* A write of any length: { addr & 0x7f | 0x80, data... } per chunk, page selected for each. */
static bool
nvt_write_long(uint32_t address, const uint8_t *data, uint32_t length)
{
	static uint8_t tx[NVT_DL_CHUNK + 1];

	while (length > 0) {
		uint32_t n = length < NVT_DL_CHUNK ? length : NVT_DL_CHUNK;

		if (!nvt_set_page(address)) {
			return false;
		}
		tx[0] = (uint8_t)((address & 0x7f) | NVT_WRITE_MASK);
		memcpy(tx + 1, data, n);
		if (!spi_xfer(tx, NULL, n + 1)) {
			return false;
		}
		address += n;
		data += n;
		length -= n;
	}
	return true;
}

static void
nvt_crc_bank(uint32_t des, uint32_t sram, uint32_t length_addr, uint32_t size, uint32_t golden_addr, uint32_t crc)
{
	uint8_t b[4];

	nvt_set_page(des);                      /* DES, LENGTH and golden CRC share one 128-byte page */
	b[0] = sram & 0xff; b[1] = (sram >> 8) & 0xff; b[2] = (sram >> 16) & 0xff;
	nvt_write((uint8_t)(des & 0x7f), b, 3);
	b[0] = size & 0xff; b[1] = (size >> 8) & 0xff; b[2] = (size >> 16) & 0x01;
	nvt_write((uint8_t)(length_addr & 0x7f), b, 3);         /* hw_crc 2: 4-byte write = reg + 3 */
	b[0] = crc & 0xff; b[1] = (crc >> 8) & 0xff; b[2] = (crc >> 16) & 0xff; b[3] = (crc >> 24) & 0xff;
	nvt_write((uint8_t)(golden_addr & 0x7f), b, 4);
}

static void
nvt_crc_report(void)
{
	uint8_t flag = 0, g[4] = { 0 }, r[4] = { 0 }, gd[4] = { 0 }, rd[4] = { 0 };

	nvt_read_addr(NVT_BLD_ILM_DLM_CRC_ADDR, &flag, 1);
	nvt_read_addr(NVT_G_ILM_CHECKSUM_ADDR, g, 4);
	nvt_read_addr(NVT_R_ILM_CHECKSUM_ADDR, r, 4);
	nvt_read_addr(NVT_G_DLM_CHECKSUM_ADDR, gd, 4);
	nvt_read_addr(NVT_R_DLM_CHECKSUM_ADDR, rd, 4);
	printf("nvt: crc done %u ilm flag %u dlm flag %u; ilm bin %#x golden %#x result %#x; dlm bin %#x golden %#x result %#x\n",
	    (flag >> 2) & 1, flag & 1, (flag >> 1) & 1, nvt_parts[0].crc, nvt_le32(g), nvt_le32(r), nvt_parts[1].crc,
	    nvt_le32(gd), nvt_le32(rd));
}

static bool
nvt_fw_download(uint32_t event_buf)
{
	uint32_t which = 2;
	char name[32];
	uint64_t fwsize = 0;
	const uint8_t *fw;
	uint64_t t0 = mach_absolute_time(), ns;

	PE_parse_boot_argn("nvt_fw", &which, sizeof(which));
	snprintf(name, sizeof(name), "j20s_novatek_ts_fw%02u.bin", which == 1 ? 1 : 2);
	fw = hakios_image_file("fw", name, &fwsize, NULL);
	if (fw == NULL) {
		printf("nvt: no fw/%s in the small image; the chip has no firmware (blank reports)\n", name);
		return false;
	}
	printf("nvt: downloading fw/%s (%llu bytes)\n", name, (unsigned long long)fwsize);
	if (!nvt_fw_parse(fw, fwsize)) {
		return false;
	}
	for (int attempt = 1; attempt <= 3; attempt++) {
		bool ok = true;
		uint8_t b[5];

		nvt_write_addr(NVT_SWRST_N8_ADDR, 0x69);        /* boot-loader reset */
		sleep_ms(5);
		nvt_write_addr(NVT_SPI_RD_FAST_ADDR, 0x00);
		for (unsigned i = 0; i < nvt_nparts && ok; i++) {
			uint32_t size = nvt_parts[i].size;

			if (size == 0) {
				continue;
			}
			size += 1;                      /* the vendor writes size + 1 bytes (nvt_write_firmware :601) */
			if ((uint64_t)nvt_parts[i].bin + size > fwsize) {
				size = (uint32_t)(fwsize - nvt_parts[i].bin);
			}
			ok = nvt_write_long(nvt_parts[i].sram, fw + nvt_parts[i].bin, size);
		}
		if (!ok) {
			printf("nvt: download attempt %d: SRAM write failed\n", attempt);
			continue;
		}
		nvt_crc_bank(NVT_ILM_DES_ADDR, nvt_parts[0].sram, NVT_ILM_LENGTH_ADDR, nvt_parts[0].size,
		    NVT_G_ILM_CHECKSUM_ADDR, nvt_parts[0].crc);
		nvt_crc_bank(NVT_DLM_DES_ADDR, nvt_parts[1].sram, NVT_DLM_LENGTH_ADDR, nvt_parts[1].size,
		    NVT_G_DLM_CHECKSUM_ADDR, nvt_parts[1].crc);
		b[0] = 0xff;                            /* BLD CRC enable: bit 7 */
		nvt_read_addr(NVT_BLD_CRC_EN_ADDR, b, 1);
		b[0] |= 0x80;
		nvt_write((uint8_t)(NVT_BLD_CRC_EN_ADDR & 0x7f), b, 1);
		nvt_set_page(event_buf);                /* FW CRC enable: clear reset state, host command 0xAE */
		b[0] = 0x00;
		nvt_write(NVT_EVENT_MAP_RESET_COMPLETE, b, 1);
		b[0] = 0xae;
		nvt_write(NVT_EVENT_MAP_HOST_CMD, b, 1);
		nvt_write_addr(NVT_BOOT_RDY_ADDR, 1);   /* boot ready */
		sleep_ms(5);
		nvt_set_page(event_buf | NVT_EVENT_MAP_RESET_COMPLETE);
		for (int poll = 0; poll < 50; poll++) {   /* reset state >= 0xA0 (vendor: 10 x 10 ms) */
			nvt_read(NVT_EVENT_MAP_RESET_COMPLETE, b, 5);
			if (b[0] >= 0xa0 && b[0] <= 0xaf) {
				absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
				printf("nvt: firmware downloaded and running (attempt %d, reset state %#x after %d polls, %llu ms)\n",
				    attempt, b[0], poll, (unsigned long long)(ns / 1000000));
				return true;
			}
			sleep_ms(10);
		}
		printf("nvt: download attempt %d: reset state %02x %02x %02x %02x %02x, not >= 0xA0\n", attempt, b[0], b[1], b[2],
		    b[3], b[4]);
		nvt_crc_report();
	}
	return false;
}

/*
 * The vendor's trim_id_table (nt36xxx_mem_map.h:232-273): six id bytes, a mask of which bytes count,
 * and the chip family. The vendor rejects an unknown id (nt36xxx.c:1581-1641); this only warns, so a
 * chip the table does not list still gets its reports read.
 */
static const struct {
	uint8_t id[6], mask[6];
	const char *chip;
} nvt_trim_ids[] = {
	{ { 0x0c, 0xff, 0xff, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36675" },
	{ { 0xff, 0xff, 0xff, 0x75, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 }, "NT36675" },
	{ { 0x0b, 0xff, 0xff, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x0b, 0xff, 0xff, 0x82, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x0b, 0xff, 0xff, 0x25, 0x65, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x0a, 0xff, 0xff, 0x72, 0x65, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x0a, 0xff, 0xff, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x0a, 0xff, 0xff, 0x82, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x0a, 0xff, 0xff, 0x70, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x0b, 0xff, 0xff, 0x70, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x0a, 0xff, 0xff, 0x72, 0x67, 0x03 }, { 1, 0, 0, 1, 1, 1 }, "NT36672A" },
	{ { 0x55, 0x00, 0xff, 0x00, 0x00, 0x00 }, { 1, 1, 0, 1, 1, 1 }, "NT36772" },
	{ { 0x55, 0x72, 0xff, 0x00, 0x00, 0x00 }, { 1, 1, 0, 1, 1, 1 }, "NT36772" },
	{ { 0xaa, 0x00, 0xff, 0x00, 0x00, 0x00 }, { 1, 1, 0, 1, 1, 1 }, "NT36772" },
	{ { 0xaa, 0x72, 0xff, 0x00, 0x00, 0x00 }, { 1, 1, 0, 1, 1, 1 }, "NT36772" },
	{ { 0xff, 0xff, 0xff, 0x72, 0x67, 0x03 }, { 0, 0, 0, 1, 1, 1 }, "NT36772" },
	{ { 0xff, 0xff, 0xff, 0x70, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 }, "NT36772" },
	{ { 0xff, 0xff, 0xff, 0x70, 0x67, 0x03 }, { 0, 0, 0, 1, 1, 1 }, "NT36772" },
	{ { 0xff, 0xff, 0xff, 0x72, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 }, "NT36772" },
	{ { 0xff, 0xff, 0xff, 0x25, 0x65, 0x03 }, { 0, 0, 0, 1, 1, 1 }, "NT36525" },
	{ { 0xff, 0xff, 0xff, 0x76, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 }, "NT36676F" },
};

static const char *
nvt_chip_check(const uint8_t *id)
{
	for (unsigned row = 0; row < sizeof(nvt_trim_ids) / sizeof(nvt_trim_ids[0]); row++) {
		unsigned i;

		for (i = 0; i < 6; i++) {
			if (nvt_trim_ids[row].mask[i] && id[i] != nvt_trim_ids[row].id[i]) {
				break;
			}
		}
		if (i == 6) {
			printf("nvt: chip id matches the vendor table row %u (%s)\n", row, nvt_trim_ids[row].chip);
			return nvt_trim_ids[row].chip;
		}
	}
	printf("nvt: WARNING: chip id is in no row of the vendor table (the vendor would stop here); going on\n");
	return NULL;
}

/*
 * Hold the chip in reset, run its boot loader's reset command, then ask who it is. The vendor
 * driver does the same (nvt_eng_reset, nvt_bootloader_reset, nvt_ts_check_chip_ver_trim).
 */
static bool
nvt_probe(void)
{
	uint32_t maps[] = { NVT_EVENT_MAP_NT36672A, NVT_EVENT_MAP_NT36675 };
	uint8_t id[6] = { 0 }, info[17];
	bool answered = false;
	const char *chip;

	if (nvt_qup) {
		/*
		 * vayu's NT36675 is flashless: the vendor downloads its firmware on every boot
		 * (nt36xxx_fw_update.c:1063-1135, Boot_Update_Firmware) and its chip check starts with a
		 * boot-loader reset (nt36xxx.c:1593), after which no firmware runs until the download. So
		 * before any reset: is the firmware Android loaded still running? (NT36675 map first: v26
		 * read chip id 0c 00 00 72 66 03 = vendor table row 0, NT36675.)
		 */
		nvt_write_addr(NVT_SPI_RD_FAST_ADDR, 0x00);
		for (unsigned i = 0; i < 2; i++) {
			uint32_t map = i == 0 ? NVT_EVENT_MAP_NT36675 : NVT_EVENT_MAP_NT36672A;

			if (nvt_fw_info(map, info)) {
				event_map = map;
				max_x = (uint32_t)info[4] << 8 | info[5];
				max_y = (uint32_t)info[6] << 8 | info[7];
				printf("nvt: firmware already running (no reset): %u (type %#x), panel %u x %u, event buffer at %#x\n",
				    info[0], info[13], max_x, max_y, event_map);
				nvt_fw_info_dump(info, sizeof(info));
				nvt_set_page(event_map);
				page_held = true;
				return true;
			}
		}
		printf("nvt: no running firmware before reset (fw info %02x %02x ... at both maps)\n", info[0], info[1]);
		/*
		 * The loader released reset. The vendor sends ENG_RST (0x5a to 0x7fff80) with RESX low, then
		 * raises RESX and waits 10 ms (nt36xxx.c:424-430, :2397-2405). On the QUP path that takes one
		 * TLMM write (GPIO12), granted narrowly (the bring-up notes); off by default (it loses a flashless
		 * chip's firmware), nvt_qup_xnu_reset=1 to use it; otherwise the
		 * boot-loader reset below (SWRST_N8 = 0x69) has to do.
		 */
		if (vayu_qup_nvt_resx(false)) {
			sleep_ms(10);
			nvt_write_addr(NVT_ENG_RST_ADDR, 0x5a);
			sleep_ms(1);
			if (!vayu_qup_nvt_resx(true)) {
				printf("nvt: WARNING: RESX did not read back high; the chip may still be in reset\n");
			}
			sleep_ms(10);
			printf("nvt: eng reset sent with RESX low, RESX released, 10 ms (vendor order)\n");
		} else {
			printf("nvt: reset is the loader's (released; GPIO12 write off or refused); "
			    "boot-loader reset only\n");
		}
	} else {
		/* reset is already low and the supply on; the vendor's order: eng reset, then release */
		nvt_write_addr(NVT_ENG_RST_ADDR, 0x5a);
		sleep_ms(1);
		gpio_output(PIN_RESET, reset_release ? true : false, PULL_UP, 8);
		sleep_ms(10);
		printf("nvt: after reset: MISO %u, RESET %u, INT %u\n", gpio_get(pin_miso) ? 1 : 0,
		    gpio_get(PIN_RESET) ? 1 : 0, skip_rails ? 0 : (gpio_get(PIN_INT) ? 1 : 0));
	}

	for (int attempt = 0; attempt < 5 && !answered; attempt++) {
		bool blank = true;

		nvt_write_addr(NVT_SWRST_N8_ADDR, 0x69);        /* boot loader reset */
		sleep_ms(10);
		nvt_write_addr(NVT_SPI_RD_FAST_ADDR, 0x00);     /* the fast-read mode would break the reads */
		if (nvt_read_addr(NVT_CHIP_ID_PAGE | NVT_CHIP_ID_REG, id, sizeof(id))) {
			for (unsigned i = 0; i < sizeof(id); i++) {
				blank &= id[i] == 0 || id[i] == 0xff;
			}
			answered = !blank;
		}
		if (!answered) {
			sleep_ms(10);
		}
	}
	printf("nvt: chip id %02x %02x %02x %02x %02x %02x%s\n", id[0], id[1], id[2], id[3], id[4], id[5],
	    answered ? "" : " (no answer)");
	if (!answered) {
		return false;
	}
	chip = nvt_chip_check(id);
	if (chip != NULL && strcmp(chip, "NT36675") == 0) {
		maps[0] = NVT_EVENT_MAP_NT36675;        /* vendor NT36675_memory_map EVENT_BUF_ADDR 0x22D00 (nt36xxx_mem_map.h:66-67) */
		maps[1] = NVT_EVENT_MAP_NT36672A;
	}

	/*
	 * The two maps differ only in where the event buffer lives; the firmware-info block tells.
	 * The boot loader reset above starts the firmware, which needs a moment before it answers.
	 */
	bool downloaded = nvt_qup && nvt_fw_download(maps[0]);

	for (int attempt = 0; attempt < 100; attempt++) {
		for (unsigned i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
			if (nvt_fw_info(maps[i], info)) {
				event_map = maps[i];
				max_x = (uint32_t)info[4] << 8 | info[5];
				max_y = (uint32_t)info[6] << 8 | info[7];
				printf("nvt: firmware %u (type %#x), panel %u x %u, event buffer at %#x\n", info[0],
				    info[13], max_x, max_y, event_map);
				nvt_fw_info_dump(info, sizeof(info));
				nvt_set_page(event_map);        /* report reads start at offset 0 of this page */
				page_held = true;
				return true;
			}
		}
		if (attempt % 20 == 19 && !downloaded) {        /* it may have answered before its firmware was up */
			nvt_write_addr(NVT_SWRST_N8_ADDR, 0x69);
			sleep_ms(10);
			nvt_write_addr(NVT_SPI_RD_FAST_ADDR, 0x00);
		}
		sleep_ms(10);
	}
	/*
	 * vendor nvt_get_fw_info() (nt36xxx.c:680-696): after its retries, 1080 x 2400 and carry on. On vayu
	 * this means no firmware is running (flashless, nothing downloaded): reports will stay blank until
	 * the firmware download exists.
	 */
	event_map = maps[0];
	max_x = 1080;
	max_y = 2400;
	printf("nvt: no valid firmware information in either event-buffer map; vendor fallback: panel %u x %u, "
	    "event buffer at %#x (chip %s); flashless chip -- no firmware download yet, expect blank reports\n", max_x, max_y,
	    event_map, chip ? chip : "?");
	nvt_set_page(event_map);
	page_held = true;
	return true;
}

/* ---- touch reports ------------------------------------------------------------------------------ */

static struct {
	bool down;
	uint32_t x, y;
} contact[NVT_MAX_TOUCHES];

static struct {
	uint32_t polls, reports, fresh, touches, bad, last_x, last_y;
} seen;

/* The previous non-blank report: what differs from it is a *new* report from the chip (seen.fresh). */
static uint8_t last_report[NVT_REPORT_SIZE];

static uint32_t
scale(uint32_t value, uint32_t maximum)
{
	if (maximum == 0) {
		return 0;
	}
	if (value >= maximum) {
		return 65535;
	}
	return (uint32_t)((uint64_t)value * 65535 / maximum);
}

static void
nvt_report(const uint8_t *report, uint64_t time)
{
	bool present[NVT_MAX_TOUCHES] = { false };
	static unsigned shown;

	for (unsigned i = 0; i < NVT_MAX_TOUCHES; i++) {
		const uint8_t *record = report + NVT_RECORD_SIZE * i;
		uint32_t id = record[0] >> 3, kind = record[0] & 0x07, x, y;

		/* 1 = finger down, 2 = moving; anything else is an empty slot */
		if (id == 0 || id > NVT_MAX_TOUCHES || (kind != 1 && kind != 2)) {
			continue;
		}
		x = (uint32_t)record[1] << 4 | record[3] >> 4;
		y = (uint32_t)record[2] << 4 | (record[3] & 0x0f);
		if (x > max_x || y > max_y) {           /* the vendor rejects these too */
			continue;
		}
		x = scale(x, max_x);
		y = scale(y, max_y);
		if (flip & 1) {
			x = 65535 - x;
		}
		if (flip & 2) {
			y = 65535 - y;
		}
		present[id - 1] = true;
		seen.touches++;
		seen.last_x = x;
		seen.last_y = y;
		if (shown < 16) {
			shown++;
			printf("nvt: finger %u %s at %u, %u (of %u x %u)\n", id - 1, kind == 1 ? "down" : "moved", x, y,
			    max_x, max_y);
		}
		if (!contact[id - 1].down) {
			contact[id - 1].down = true;
			vayu_display_touch_wake();      /* (wake_on_touch=1: the first finger lights the screen again) */
			hakios_touch_post_at(HAKIOS_TOUCH_DOWN, id - 1, x, y, time);
		} else if (contact[id - 1].x != x || contact[id - 1].y != y) {
			hakios_touch_post_at(HAKIOS_TOUCH_MOVE, id - 1, x, y, time);
		}
		contact[id - 1].x = x;
		contact[id - 1].y = y;
	}
	/* a finger whose slot is empty in this report has lifted */
	for (unsigned i = 0; i < NVT_MAX_TOUCHES; i++) {
		if (contact[i].down && !present[i]) {
			contact[i].down = false;
			hakios_touch_post_at(HAKIOS_TOUCH_UP, i, contact[i].x, contact[i].y, time);
		}
	}
}

/* A blank report means no finger, and also that a reset must not leave one held down. */
static void
nvt_release_all(uint64_t time)
{
	for (unsigned i = 0; i < NVT_MAX_TOUCHES; i++) {
		if (contact[i].down) {
			contact[i].down = false;
			hakios_touch_post_at(HAKIOS_TOUCH_UP, i, contact[i].x, contact[i].y, time);
		}
	}
}

/* ---- vayu_5finger_exit=1: five fingers held for 1.5 s go back to the loader --------------------- */

/*
 * osfmk/arm64/loader_return.c: the way back, and whether this run has one. loader_stub_slot is the slot the
 * loader patches with the physical address of its return stub (start.s), and loader_jump() reads slot 1 being
 * zero as "no loader is listening". On 8796 that test is made *after* loader_return() has stopped the other
 * processors and quiesced every block (there is no loader_present() there to ask first), so a run without a
 * loader has to be turned away here and not there.
 */
extern uint64_t loader_stub_slot[4];
extern void loader_return(void);

static struct vayu_5finger_exit exit_gesture;   /* boot arg vayu_5finger_exit=1; see nvt_thread() */

static bool
loader_return_available(void)
{
	return loader_stub_slot[1] != 0;
}

/* How many fingers the last decoded report left down (contact[] is what nvt_report() keeps). */
static uint32_t
nvt_fingers(void)
{
	uint32_t fingers = 0;

	for (unsigned i = 0; i < NVT_MAX_TOUCHES; i++) {
		fingers += contact[i].down ? 1 : 0;
	}
	return fingers;
}

/*
 * The way out itself. It runs in nvt_thread -- a kernel thread of this driver's own, at normal context, with no
 * lock of this driver held (vayu_nvt.c takes none at all) and the SPI transaction of the look already over -- so
 * the blocking loader_return() is in the right context here; a thread_call would only add a hop, which is what
 * k90_input.c needs for a driver whose samples arrive from an interrupt. The gesture is spent either way:
 * triggered stays set, one ask per run.
 */
static void
nvt_five_finger_exit(void)
{
	if (!loader_return_available()) {
		printf("nvt: %u fingers held for %llu ms: no return stub in this run, so there is no loader to go "
		    "back to; the run goes on\n", exit_gesture.exit_fingers, (unsigned long long)exit_gesture.hold_ms);
		return;
	}
	printf("nvt: %u fingers held for %llu ms: back to the loader\n", exit_gesture.exit_fingers,
	    (unsigned long long)exit_gesture.hold_ms);
	loader_return();
}

/* One look's worth of the gesture: the fingers on the screen now, and the instant the look began. */
static void
nvt_five_finger_check(uint32_t fingers, uint64_t at)
{
	uint64_t ns;

	if (!exit_gesture.enabled) {
		return;                 /* the default boot: nothing beyond this test, 240 times a second */
	}
	absolutetime_to_nanoseconds(at, &ns);
	if (vayu_5finger_exit_update(&exit_gesture, fingers, ns / NSEC_PER_MSEC)) {
		nvt_five_finger_exit();
	}
}

/*
 * One look at the event buffer, stamped with the time it began (at): the chip is a snapshot, not a
 * queue, so the position it holds now was taken somewhere in the last report period, and the read
 * itself takes 0.85 ms at 960 kHz -- stamping the end would add that to every sample.
 *
 * The page set (three bytes, a whole extra transfer) is skipped while the previous look found data:
 * the page is a register the chip keeps, and a finger that keeps producing reports proves the chip
 * did not reset. A blank look sets it again, so a reset or an ESD event costs one look, not the
 * session. That is what makes a 4 ms period fit: 3 + 67 bytes became 67.
 */
static void
nvt_poll(uint64_t at)
{
	uint8_t report[NVT_REPORT_SIZE];
	bool blank = true;

	seen.polls++;
	if (!page_held && !nvt_set_page(event_map)) {
		seen.bad++;
		return;
	}
	if (!nvt_read(0x00, report, sizeof(report))) {
		seen.bad++;
		page_held = false;
		return;
	}
	for (unsigned i = 0; i < sizeof(report); i++) {
		blank &= report[i] == 0 || report[i] == 0xff;
	}
	if (blank) {                            /* no finger, or the chip reset: nothing may stay down */
		page_held = false;
		nvt_last_fresh_abs = 0;         /* the gap across a lift is not a report gap */
		nvt_release_all(at);
		nvt_five_finger_check(0, at);  /* a lift is no hold */
		return;
	}
	page_held = true;
	seen.reports++;
	if (memcmp(report, last_report, sizeof(report)) != 0) {
		seen.fresh++;
		os_atomic_inc(&nvt_fresh_total, relaxed);
		if (nvt_last_fresh_abs != 0 && at > nvt_last_fresh_abs) {
			uint64_t gap = at - nvt_last_fresh_abs;

			if (gap > os_atomic_load(&nvt_max_gap_abs, relaxed)) {
				os_atomic_store(&nvt_max_gap_abs, gap, relaxed);
			}
		}
		nvt_last_fresh_abs = at;
		memcpy(last_report, report, sizeof(report));
	} else {
		os_atomic_inc(&nvt_dup_total, relaxed);
	}
	if (nvt_dump != 0 && (seen.polls % 240) == 0) {
		char line[3 * NVT_REPORT_SIZE + 1];
		char *p = line;

		for (unsigned i = 0; i < sizeof(report); i++) {
			*p++ = "0123456789abcdef"[report[i] >> 4];
			*p++ = "0123456789abcdef"[report[i] & 0xf];
			*p++ = ' ';
		}
		*--p = 0;
		printf("nvt: raw %s\n", line);
	}
	if (touch_tail && (seen.polls % 750) == 0) {
		printf("nvt: tail %02x %02x %02x %02x %02x (after the ten records)\n", report[60], report[61],
		    report[62], report[63], report[64]);
	}
	nvt_report(report, at);
	nvt_five_finger_check(nvt_fingers(), at);
}

/* ---- the looks on the display's refresh grid (vayu_fps_fix2) ------------------------------------- */

/*
 * What the placement did, counted for the five-second line. Nothing here is about where the finger was:
 * the count is about the timing of the look and of the read it makes.
 */
static struct {
	uint32_t looks;                 /* looks since the last line */
	uint32_t placed;                /* ... that went on a grid point */
	uint32_t given_up;              /* ... for which the display driver had no grid */
	uint32_t movedMax;              /* the largest distance the grid moved a look from its own pacing (us) */
	uint32_t lateSum, lateMax;      /* by how much a look began after its deadline: together, and the worst (us) */
	uint32_t readSum, readMax;      /* the read's own time: together, and the worst (us) */
	uint32_t phase;                 /* the last look's distance after the frame start it was placed behind (us) */
} grid;

/*
 * vayu_fps_fix2: where in a frame a look is placed, as a division of it -- an eighth, 1.04 ms at 120 Hz. The
 * read takes 0.85 ms, so the position is in the input thread 1.9 ms into the frame the compositor is
 * drawing, as early as this driver can put one there, and the same distance into every frame after it. This
 * is the one number of the placement that is a guess; the five-second line prints the distance it produced
 * ("the last look N us after a refresh").
 */
#define NVT_GRID_OFFSET_DIV     8

/*
 * vayu_fps_fix2: the time of the next look, taken from the display's frames instead of from this driver's
 * own count of periods. `want` is where the pacing of the top of this file put the look; the answer is the
 * grid point nearest to it, and never sooner than half a step after `after`, so this moves the phase of the
 * looks and does not sample twice as often.
 */
static uint64_t
on_refresh_grid(uint64_t after, uint64_t want, uint64_t period)
{
	uint64_t frame, refresh, base, from, at, ns, step;

	if (!hakios_fb_vsync_grid(&refresh, &frame) || frame == 0 || period == 0) {
		grid.given_up++;
		return want;
	}
	/*
	 * A whole division of a frame -- two looks a frame at 240 Hz against 120 frames, and the same when the
	 * display is told at 60 -- so that a look holds a position of the same age in every frame instead of one
	 * that walks. A rate slower than the frames (touch_idle_hz) is a whole number of frames instead.
	 */
	if (period <= frame) {
		uint64_t looks_a_frame = (frame + period / 2) / period;

		step = frame / (looks_a_frame != 0 ? looks_a_frame : 1);
	} else {
		uint64_t frames_a_look = (period + frame / 2) / frame;

		step = frame * (frames_a_look != 0 ? frames_a_look : 1);
	}
	/*
	 * The grid is that distance after every frame start. The display driver answers with the start it will
	 * come to next, and this look is for the frame being drawn, so the anchor is the start before it.
	 */
	base = (refresh > frame ? refresh - frame : refresh) + frame / NVT_GRID_OFFSET_DIV;
	from = after + step / 2;                /* the soonest look that does not double the rate */
	if (from <= base) {
		at = base;
	} else {
		at = base + ((from - base + step - 1) / step) * step;
	}
	if (want > at && want - at > step / 2) {
		at += step;                     /* the grid point after it is nearer to this driver's own pacing */
	}
	grid.placed++;
	if (at != want) {
		uint64_t moved = at > want ? at - want : want - at;

		absolutetime_to_nanoseconds(moved, &ns);
		if (ns / NSEC_PER_USEC > grid.movedMax) {
			grid.movedMax = (uint32_t) (ns / NSEC_PER_USEC);
		}
	}
	absolutetime_to_nanoseconds((at - base) % frame + frame / NVT_GRID_OFFSET_DIV, &ns);
	grid.phase = (uint32_t) (ns / NSEC_PER_USEC);
	return at;
}

/* ---- all of it together ------------------------------------------------------------------------- */

static void
nvt_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t poll_us = 8000, status_every;
	uint64_t reading = 0, reads = 0;

	bool poll_given = PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));

	if (poll_us < 500) {
		poll_us = 500;
	}
	if (poll_us > 100000) {
		poll_us = 100000;
	}
	/*
	 * touch_hz=N: the sample rate, not the sleep. 240 Hz is 4166 us and is what Android sees from
	 * this panel; the number the chip really produces is printed once a minute (see "new reports").
	 * touch_hz wins over touch_poll_us when both are given. S8: with neither given, touch_hz stays
	 * at its default 240 -- the normal boot used to sample at touch_poll_us' 8000 us (125 Hz).
	 */
	if (PE_parse_boot_argn("touch_hz", &touch_hz, sizeof(touch_hz))) {
		if (touch_hz < 30 || touch_hz > 2000) {
			printf("nvt: touch_hz=%u is outside 30..2000; using touch_poll_us=%u\n", touch_hz, poll_us);
			touch_hz = 0;
		}
	} else if (poll_given) {
		touch_hz = 0;           /* an explicit touch_poll_us=N is the old sleep, as before */
	}
	if (touch_hz >= 30 && touch_hz <= 2000) {
		poll_us = 1000000 / touch_hz;
		if (poll_us < 500) {
			poll_us = 500;
		}
	}
	/*
	 * nvt_rate=N (scroll120b): how often this driver looks, not how often the panel reports.
	 * The stock vayu driver has no report-rate command (see nvt_host_command() above), so the
	 * boot arg cannot make the chip produce more positions; it does shorten the average age of
	 * the position the app is given, which is the part of "the scroll stutters" a host can fix.
	 * Named nvt_rate because that is the switch the owner asked for; touch_hz= is the same knob.
	 */
	{
		uint32_t rate = 0;

		if (PE_parse_boot_argn("nvt_rate", &rate, sizeof(rate))) {
			if (rate >= 30 && rate <= 2000) {
				touch_hz = rate;
				poll_us = 1000000 / rate;
				printf("nvt: nvt_rate=%u: polling every %u us; the firmware has no report-rate "
				    "command, so this shortens the sample's age, not the panel's period\n", rate, poll_us);
			} else {
				printf("nvt: nvt_rate=%u is outside 30..2000; ignored\n", rate);
			}
		}
	}
	/*
	 * vayu_fps_fix2=1: the looks go on the display's refresh grid and are waited for on a critical timer
	 * (see the top of this file). The same boot-arg turns the display driver's half on; off, this file
	 * sleeps and paces its looks exactly as before.
	 */
	PE_parse_boot_argn("vayu_fps_fix2", &vayu_fps_fix2, sizeof(vayu_fps_fix2));
	if (vayu_fps_fix2 != 0) {
		printf("nvt: vayu_fps_fix2=1: the looks go on the display's refresh grid (an eighth of a frame after its "
		    "start) and are waited for on a critical timer, to the microsecond\n");
	}
	{
		uint32_t tail = 0, command = 0, hop = 1, dump = 0;

		if (PE_parse_boot_argn("touch_tail", &tail, sizeof(tail))) {
			touch_tail = tail != 0;
		}
		if (PE_parse_boot_argn("nvt_cmd", &command, sizeof(command))) {
			nvt_host_cmd = command & 0xff;
		}
		if (PE_parse_boot_argn("nvt_hop", &hop, sizeof(hop))) {
			nvt_hop_off = hop == 0;         /* nvt_hop=0: the vendor's frequency-hop disable */
		}
		if (PE_parse_boot_argn("nvt_dump", &dump, sizeof(dump))) {
			nvt_dump = dump;
		}
	}
	/*
	 * vayu_5finger_exit=1 (default 0: nothing of it runs): five fingers held on the screen for 1.5 s end the
	 * run and go back to the loader -- iola1999's gesture (k90_input.c). The rules are
	 * sys/vayu_5finger_exit.h (tested on the host, test_f31_5finger.c); the way back is loader_return(),
	 * asked for only when loader_return_available() says this run has one.
	 */
	{
		uint32_t five = 0;

		(void)PE_parse_boot_argn("vayu_5finger_exit", &five, sizeof(five));
		vayu_5finger_exit_init(&exit_gesture, five != 0);
		if (exit_gesture.enabled) {
			printf("nvt: vayu_5finger_exit=1: %u fingers held for %llu ms go back to the loader%s\n",
			    exit_gesture.exit_fingers, (unsigned long long)exit_gesture.hold_ms,
			    loader_return_available() ? "" : "; this run has no loader to go back to");
		}
	}
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("nvt_spi_us", &spi_half_us, sizeof(spi_half_us));
	uint32_t nvt_pin;
	if (PE_parse_boot_argn("nvt_miso", &nvt_pin, sizeof(nvt_pin)) && nvt_pin < 150) {
		pin_miso = nvt_pin;
	}
	if (PE_parse_boot_argn("nvt_mosi", &nvt_pin, sizeof(nvt_pin)) && nvt_pin < 150) {
		pin_mosi = nvt_pin;
	}
	if (PE_parse_boot_argn("nvt_clk", &nvt_pin, sizeof(nvt_pin)) && nvt_pin < 150) {
		pin_clk = nvt_pin;
	}
	if (PE_parse_boot_argn("nvt_cs", &nvt_pin, sizeof(nvt_pin)) && nvt_pin < 150) {
		pin_cs = nvt_pin;
	}
	if (PE_parse_boot_argn("nvt_miso_pull", &nvt_pin, sizeof(nvt_pin)) && nvt_pin <= PULL_UP) {
		miso_pull = nvt_pin;
	}
	if (PE_parse_boot_argn("nvt_mode", &nvt_pin, sizeof(nvt_pin)) && nvt_pin <= 3) {
		spi_mode = nvt_pin;
	}
	if (PE_parse_boot_argn("nvt_reset_release", &nvt_pin, sizeof(nvt_pin))) {
		reset_release = nvt_pin ? 1 : 0;
	}
	if (PE_parse_boot_argn("nvt_cs_active", &nvt_pin, sizeof(nvt_pin))) {
		cs_active_low = nvt_pin ? 0 : 1;
	}
	if (PE_parse_boot_argn("nvt_skip_rails", &nvt_pin, sizeof(nvt_pin))) {
		skip_rails = nvt_pin ? 1 : 0;
	}
	if (spi_half_us < 1) {
		spi_half_us = 1;
	}
	if (spi_half_us > 20) {
		spi_half_us = 20;
	}
	status_every = 60000000 / poll_us;              /* a line a minute */
	if (status_every == 0) {
		status_every = 1;
	}

	if (nvt_qup) {
		printf("nvt: QUP backend: the loader muxed 55-58 to qup17 and applied reset/VDDIO; "
		    "XNU only reads the pins\n");
	} else {
		if (!tlmm_map()) {
			thread_terminate(current_thread());
			return;
		}
		printf("nvt: pins at west %#lx; MISO %u MOSI %u CLK %u CS %u pull %u; mode %u; %s CS; reset %s; "
		    "the bus at about %u Hz (half period %u us)\n",
		    (unsigned long)tlmm_west, pin_miso, pin_mosi, pin_clk, pin_cs, miso_pull, spi_mode,
		    cs_active_low ? "active-low" : "active-high", reset_release ? "released" : "held",
		    500000 / spi_half_us, spi_half_us);
	}
	power_on();
	if (!nvt_qup) {
		printf("nvt: MISO idle level %u before the first transaction\n", gpio_get(pin_miso) ? 1 : 0);
	}

	if (nvt_qup && !vayu_qup_spi_init()) {
		printf("nvt: the QUP bus did not come up; see the nvt-qup lines above\n");
		thread_terminate(current_thread());
		return;
	}

	if (!nvt_probe()) {
		printf("nvt: no Novatek touch screen\n");
		thread_terminate(current_thread());
		return;
	}
	printf("nvt: touch screen ready; the event buffer is read every %u us (%u Hz)%s; interrupt line %s\n", poll_us,
	    poll_us != 0 ? 1000000 / poll_us : 0, touch_hz != 0 ? ", paced by the read's start" : "",
	    nvt_qup ? "polled, not used" : (skip_rails ? "not used" : (gpio_get(PIN_INT) ? "high" : "low")));

	/*
	 * nvt_cmd=0xNN: one host command to the event buffer's command register (+0x50), the register the
	 * firmware download writes 0xAE to; the vendor's report-rate / game-mode command, if this firmware
	 * has one, goes here. Off unless asked for, and the answer is printed.
	 */
	if (nvt_host_cmd != 0) {
		uint8_t command = (uint8_t)nvt_host_cmd, answer[5] = { 0 };

		nvt_set_page(event_map | NVT_EVENT_MAP_HOST_CMD);
		if (nvt_write(NVT_EVENT_MAP_HOST_CMD, &command, 1)) {
			nvt_read(NVT_EVENT_MAP_HOST_CMD, answer, sizeof(answer));
			printf("nvt: host command %02x sent; answer %02x %02x %02x %02x %02x\n", command, answer[0], answer[1],
			    answer[2], answer[3], answer[4]);
		} else {
			printf("nvt: host command %02x not written\n", command);
		}
		nvt_set_page(event_map);
		page_held = true;
	}

	/*
	 * nvt_hop=0: the vendor's verification path (nt36xxx.c nvt_switch_FreqHopEnDis()) sends
	 * command 0x66 to the event-buffer page's register 0x50 and waits for the firmware to
	 * clear it. The panel's frequency hopping moves the scan between bands; disabling it is
	 * the only chip-side change the stock driver can make that may affect how often a slow
	 * finger produces a new report. Sent after the download and after nvt_cmd=, and only
	 * when asked for: the chip keeps the setting until its next reset, and this driver does
	 * not reset the chip again after boot.
	 */
	if (nvt_hop_off) {
		nvt_host_command(NVT_HOST_CMD_FREQ_HOP_DISABLE);
	}

	/*
	 * vayu_fps_fix2: the looks start on the display's grid, so this waits for it: the display driver
	 * measures the panel's timing engine once, a second of frames, and until that answer there is nothing
	 * to place a look on. Two seconds at most, and one line either way -- the alternative is a window of
	 * looks counted as given up for a grid that was one second from existing.
	 */
	if (vayu_fps_fix2 != 0) {
		uint64_t grid_next = 0, grid_frame = 0;
		unsigned waited;

		for (waited = 0; waited < 20 && !hakios_fb_vsync_grid(&grid_next, &grid_frame); waited++) {
			sleep_ms(100);
		}
		if (grid_frame != 0) {
			uint64_t ns, ahead_ns = 0, now = mach_absolute_time();

			absolutetime_to_nanoseconds(grid_frame, &ns);
			if (grid_next > now) {
				absolutetime_to_nanoseconds(grid_next - now, &ahead_ns);
			}
			printf("nvt: vayu_fps_fix2=1: the display's refresh grid is up after %u ms; one frame %llu ns, the "
			    "next start %llu us away\n", waited * 100, (unsigned long long) ns,
			    (unsigned long long) (ahead_ns / NSEC_PER_USEC));
		} else {
			printf("nvt: vayu_fps_fix2=1: the display's refresh grid is not up after %u ms; the looks keep "
			    "their own pacing until it is\n", waited * 100);
		}
	}
	uint64_t period = 0, next = mach_absolute_time(), status_at = next;
	uint64_t finger_period = 0, finger_at = next;
	uint64_t idle_period = 0, idle_after = 0;       /* touch_idle_hz */
	uint64_t deep_period = 0, deep_after = 0;       /* touch_idle_deep */
	uint64_t fix_at = next, fix_at0 = next, fix_period = 0;  /* vayu_fps_fix2: the five-second line */
	uint64_t due = 0;                               /* vayu_fps_fix2: the deadline the last look was woken for */
	uint32_t status_polls = 0, status_fresh = 0, fix_fresh = 0;

	if (touch_hz != 0) {
		uint32_t f20 = 0;
		if (PE_parse_boot_argn("vayu_f20", &f20, sizeof(f20)) && f20 != 0) {
			touch_idle_hz = 30;
		}
		nanoseconds_to_absolutetime((uint64_t)poll_us * NSEC_PER_USEC, &period);
		PE_parse_boot_argn("touch_idle_hz", &touch_idle_hz, sizeof(touch_idle_hz));
		PE_parse_boot_argn("touch_idle_ms", &touch_idle_ms, sizeof(touch_idle_ms));
		PE_parse_boot_argn("touch_idle_deep_hz", &touch_idle_deep_hz, sizeof(touch_idle_deep_hz));
		PE_parse_boot_argn("touch_idle_deep_ms", &touch_idle_deep_ms, sizeof(touch_idle_deep_ms));
		if (touch_idle_hz != 0 && touch_idle_hz >= 10 && touch_idle_hz < touch_hz) {
			nanoseconds_to_absolutetime(NSEC_PER_SEC / touch_idle_hz, &idle_period);
			nanoseconds_to_absolutetime((uint64_t)(touch_idle_ms > 600000 ? 600000 : touch_idle_ms) * NSEC_PER_MSEC,
			    &idle_after);
			printf("nvt: touch_idle_hz=%u: %u looks a second after %u ms with no finger, %u again from the first report\n",
			    touch_idle_hz, touch_idle_hz, touch_idle_ms, touch_hz);
		} else if (touch_idle_hz != 0) {
			printf("nvt: touch_idle_hz=%u is outside 10..%u; ignored\n", touch_idle_hz, touch_hz - 1);
		}
		{
			uint32_t deep = f20 != 0 ? 1 : 0;
			(void)PE_parse_boot_argn("touch_idle_deep", &deep, sizeof(deep));
			if (deep != 0 &&
			    touch_idle_deep_hz >= 10 && touch_idle_deep_hz < touch_hz) {
				if (touch_idle_deep_ms > 600000) touch_idle_deep_ms = 600000;
				nanoseconds_to_absolutetime(NSEC_PER_SEC / touch_idle_deep_hz, &deep_period);
				nanoseconds_to_absolutetime((uint64_t)touch_idle_deep_ms * NSEC_PER_MSEC, &deep_after);
				printf("nvt: touch_idle_deep=1: %u looks a second after %u ms with no finger\n",
				    touch_idle_deep_hz, touch_idle_deep_ms);
			}
		}
		(void)PE_parse_boot_argn("vayu_nvt_idle_hz", &vayu_nvt_idle_hz, sizeof(vayu_nvt_idle_hz));
		vayu_f46_15_nvt_idle_init(&nvt_f46_idle, touch_hz, vayu_nvt_idle_hz,
		    VAYU_F46_15_NVT_STEP1_IDLE_MS, VAYU_F46_15_NVT_STEP2_IDLE_MS);
		if (nvt_f46_idle.enabled) {
			printf("nvt: f46-15: vayu_nvt_idle_hz=%u (smooth %u -> %u @%ums -> %u Hz @%ums, instant wake on touch/IRQ)\n",
			    vayu_nvt_idle_hz, nvt_f46_idle.active_hz, nvt_f46_idle.mid_hz,
			    VAYU_F46_15_NVT_STEP1_IDLE_MS, nvt_f46_idle.idle_hz,
			    VAYU_F46_15_NVT_STEP2_IDLE_MS);
		}
	}
	nanoseconds_to_absolutetime(1000ULL * NSEC_PER_MSEC, &finger_period);
	nanoseconds_to_absolutetime(5ULL * NSEC_PER_SEC, &fix_period);
	for (unsigned tick = 1;; tick++) {
		uint64_t before = mach_absolute_time(), after;

		/*
		 * vayu_fps_fix2: how much later than its deadline the look began -- the one number that says whether
		 * the wait is precise at all -- and the read's own time beside it (the whole cost of a look).
		 */
		if (vayu_fps_fix2 != 0) {
			uint64_t late = due != 0 && before > due ? before - due : 0, ns;

			grid.looks++;
			if (late != 0) {
				absolutetime_to_nanoseconds(late, &ns);
				late = ns / NSEC_PER_USEC;
				grid.lateSum += (uint32_t) late;
				if (late > grid.lateMax) {
					grid.lateMax = (uint32_t) late;
				}
			}
		}
		uint32_t f46_fresh_before = seen.fresh;
		nvt_poll(before);
		bool f46_fresh_now = (seen.fresh != f46_fresh_before);
		after = mach_absolute_time();
		reading += after - before;
		reads++;
		if (vayu_fps_fix2 != 0) {
			uint64_t ns;

			absolutetime_to_nanoseconds(after - before, &ns);
			grid.readSum += (uint32_t) (ns / NSEC_PER_USEC);
			if (ns / NSEC_PER_USEC > grid.readMax) {
				grid.readMax = (uint32_t) (ns / NSEC_PER_USEC);
			}
		}
		/* scroll120: the display driver's finger line, once a second, finger or no finger */
		if (after >= finger_at) {
			hakios_fb_finger_tick();
			finger_at += finger_period;
			if (finger_at <= after) {
				finger_at = after + finger_period;
			}
		}
		if (tick % status_every == 0) {
			uint64_t ns, span;
			uint32_t looks = seen.polls - status_polls, fresh = seen.fresh - status_fresh;

			absolutetime_to_nanoseconds(reading / reads, &ns);
			absolutetime_to_nanoseconds(after - status_at, &span);
			status_at = after;
			status_polls = seen.polls;
			status_fresh = seen.fresh;
			printf("nvt: so far %u reports in %u looks (%u new, %u bad), %u finger positions, the last at %u, %u; "
			    "interrupt line %s; a report takes %llu us; every %u us: %u looks/s, %u new reports/s%s\n",
			    seen.reports, seen.polls, seen.fresh, seen.bad, seen.touches, seen.last_x, seen.last_y,
			    nvt_qup ? "polled, not used" : (skip_rails ? "not used" : (gpio_get(PIN_INT) ? "high" : "low")),
			    (unsigned long long)(ns / 1000), poll_us,
			    span != 0 ? (uint32_t)((uint64_t)looks * 1000000000ULL / span) : 0,
			    span != 0 ? (uint32_t)((uint64_t)fresh * 1000000000ULL / span) : 0,
			    touch_hz != 0 ? ", paced" : "");
		}
		if (vayu_fps_fix2 != 0 && after >= fix_at) {
			uint64_t ns;
			uint32_t looks = grid.looks, fresh = seen.fresh - fix_fresh;

			absolutetime_to_nanoseconds(after - fix_at0, &ns);
			printf("nvt: fps-fix2: %llu ms: %u looks (%u a second), %u new reports (%u a second), %u placed on the "
			    "refresh grid (%u given up, the largest move to it %u us), %u us late on average, %u us the worst, "
			    "a read %u us on average, %u us the worst, the last look %u us after a refresh\n",
			    (unsigned long long) (ns / NSEC_PER_MSEC), looks,
			    ns != 0 ? (uint32_t) ((uint64_t) looks * NSEC_PER_SEC / ns) : 0, fresh,
			    ns != 0 ? (uint32_t) ((uint64_t) fresh * NSEC_PER_SEC / ns) : 0, grid.placed, grid.given_up,
			    grid.movedMax, looks != 0 ? grid.lateSum / looks : 0, grid.lateMax,
			    looks != 0 ? grid.readSum / looks : 0, grid.readMax, grid.phase);
			fix_at0 = after;
			fix_fresh = seen.fresh;
			grid.looks = grid.placed = grid.given_up = grid.movedMax = 0;
			grid.lateSum = grid.lateMax = grid.readSum = grid.readMax = 0;
			fix_at += fix_period;
			if (fix_at <= after) {
				fix_at = after + fix_period;
			}
		}
		if (touch_hz != 0) {
			/*
			 * The next look is due one period after the previous one was due, not one period after
			 * the work ended: the sleep is short, but the wake is late, and at 4 ms both matter.
			 */
			uint32_t off_hz = vayu_display_touch_hz();      /* (touch_off_hz=N while the display is off; else 0) */
			uint64_t step = period;

			if (nvt_f46_idle.enabled) {
				uint64_t now_ns = 0;
				bool snap_wake = false;
				bool irq_hit = (!nvt_qup && !skip_rails && tlmm_west != 0) ? (gpio_get(PIN_INT) == 0) : false;
				absolutetime_to_nanoseconds(after, &now_ns);
				uint32_t eff_hz = vayu_f46_15_nvt_idle_step(&nvt_f46_idle,
				    now_ns / NSEC_PER_USEC, nvt_fingers(), f46_fresh_now, irq_hit,
				    off_hz, &snap_wake);
				if (eff_hz != 0) {
					nanoseconds_to_absolutetime(NSEC_PER_SEC / eff_hz, &step);
				}
				if (snap_wake) {
					next = after; /* instant snap to 240 Hz with 0 added latency */
				}
			} else if (off_hz != 0) {
				nanoseconds_to_absolutetime(NSEC_PER_SEC / off_hz, &step);
			} else if (idle_period != 0 || deep_period != 0) {
				uint64_t idle = hakios_touch_idle_abs();       /* (0: a finger is down; ~0: never touched) */

				if (idle_period != 0 && idle != 0 && idle > idle_after) step = idle_period;
				if (deep_period != 0 && idle != 0 && idle > deep_after) step = deep_period;
			}
			if (vayu_fps_fix2 != 0) {
				/* (vayu_fps_fix2: the deadline from the display's grid, and an absolute wait for it) */
				next = on_refresh_grid(after, next + step, step);
				due = next;
				if (next > after) {
					sleep_until(next);
				}
			} else {
				next += step;
				if (after < next) {
					uint64_t wait;

					absolutetime_to_nanoseconds(next - after, &wait);
					if (wait >= 1000) {
						sleep_us((uint32_t)(wait / 1000));
					}
				} else if (after - next > 4 * period) {
					next = after;           /* a long stall: start again from here, do not burst */
				}
			}
		} else {
			sleep_us(poll_us);
		}
	}
}

static bool
nvt_sync_probe(void)
{
	uint32_t v;

	PE_parse_boot_argn("nvt_spi_us", &spi_half_us, sizeof(spi_half_us));
	if (spi_half_us < 1) {
		spi_half_us = 1;
	}
	if (spi_half_us > 20) {
		spi_half_us = 20;
	}
	if (PE_parse_boot_argn("nvt_miso", &v, sizeof(v)) && v < 150) {
		pin_miso = v;
	}
	if (PE_parse_boot_argn("nvt_mosi", &v, sizeof(v)) && v < 150) {
		pin_mosi = v;
	}
	if (PE_parse_boot_argn("nvt_clk", &v, sizeof(v)) && v < 150) {
		pin_clk = v;
	}
	if (PE_parse_boot_argn("nvt_cs", &v, sizeof(v)) && v < 150) {
		pin_cs = v;
	}
	if (PE_parse_boot_argn("nvt_miso_pull", &v, sizeof(v)) && v <= PULL_UP) {
		miso_pull = v;
	}
	if (PE_parse_boot_argn("nvt_mode", &v, sizeof(v)) && v <= 3) {
		spi_mode = v;
	}
	if (PE_parse_boot_argn("nvt_reset_release", &v, sizeof(v))) {
		reset_release = v ? 1 : 0;
	}
	if (PE_parse_boot_argn("nvt_cs_active", &v, sizeof(v))) {
		cs_active_low = v ? 0 : 1;
	}
	if (PE_parse_boot_argn("nvt_skip_rails", &v, sizeof(v))) {
		skip_rails = v ? 1 : 0;
	}
	if (PE_parse_boot_argn("nvt_tlmm_test", &v, sizeof(v))) {
		tlmm_test = v ? 1 : 0;
	}

	if (nvt_qup) {
		printf("nvt: sync probe; QUP backend (the loader owns the pins, reset and VDDIO)\n");
		power_on();
		if (!vayu_qup_spi_init()) {
			printf("nvt: the QUP bus did not come up\n");
			return false;
		}
		return nvt_probe();
	}
	if (!tlmm_map()) {
		return false;
	}
	if (tlmm_test) {
		printf("nvt: tlmm read test begins\n");
		printf("nvt: tlmm read test west %#lx raw %#x cfg12 %#x io12 %#x\n", (unsigned long)tlmm_west,
		    rd(tlmm_west), rd(GPIO_CFG(PIN_RESET)), rd(GPIO_IO(PIN_RESET)));
		printf("nvt: tlmm read test done\n");
		return true;
	}
	printf("nvt: sync probe; pins at west %#lx; MISO %u MOSI %u CLK %u CS %u pull %u; mode %u; %s CS; reset %s; %u Hz\n",
	    (unsigned long)tlmm_west, pin_miso, pin_mosi, pin_clk, pin_cs, miso_pull, spi_mode,
	    cs_active_low ? "active-low" : "active-high", reset_release ? "released" : "held",
	    500000 / spi_half_us);
	power_on();
	printf("nvt: sync probe; MISO idle level %u before the first transaction\n", gpio_get(pin_miso) ? 1 : 0);
	printf("nvt: tlmm mapped %#lx raw %#x %#x %#x\n", (unsigned long)tlmm_west, rd(tlmm_west),
	    rd(tlmm_west + 4), rd(GPIO_CFG(PIN_RESET)));
	printf("nvt: cfg rst %#x io rst %#x; cfg cs %#x io cs %#x; cfg miso %#x io miso %#x\n",
	    rd(GPIO_CFG(PIN_RESET)), rd(GPIO_IO(PIN_RESET)), rd(GPIO_CFG(pin_cs)), rd(GPIO_IO(pin_cs)),
	    rd(GPIO_CFG(pin_miso)), rd(GPIO_IO(pin_miso)));
	return nvt_probe();
}

void
vayu_nvt_init(void)
{
	uint32_t enabled = 0, probe_only = 0, qup_arg = 0;
	char driver[16] = "";
	bool selected = false, driver_qup = false;
	thread_t thread;

	/* bsd_init calls this after devfs is mounted, i.e. only once there is a root (rd=md0 or a disk). */
	PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled));
	printf("nvt: init from bsd_init (root mounted); touchscreen=%u\n", enabled);
	if (!enabled) {
		return;
	}
	if (PE_parse_boot_argn("touch_driver", driver, sizeof(driver))) {
		if (strcmp(driver, "nvt") == 0) {
			selected = true;
		} else if (strcmp(driver, "nvt_qup") == 0) {
			selected = true;
			driver_qup = true;
		}
	}
	if (!selected) {
		/*
		 * "nvt_qup=1" alone also selects this driver: it names both the bus
		 * and the chip, and the loader uses the same word for its pin work.
		 */
		if (!PE_parse_boot_argn("nvt_qup", &qup_arg, sizeof(qup_arg)) || !qup_arg) {
			return;
		}
		selected = true;
	}
	if (PE_parse_boot_argn("nvt_qup", &qup_arg, sizeof(qup_arg))) {
		nvt_qup = qup_arg != 0;
	}
	if (driver_qup) {
		nvt_qup = true;
	}
	printf("nvt: selected; %s backend%s\n", nvt_qup ? "QUP" : "bit-banged",
	    (PE_parse_boot_argn("nvt_probe_only", &probe_only, sizeof(probe_only)) && probe_only) ?
	    ", synchronous probe only" : ", polling thread");
	if (probe_only) {
		bool ok = nvt_sync_probe();

		if (nvt_qup) {
			vayu_qup_spi_fini();    /* a GSI path is taken down again (nothing for the FIFO path) */
		}

		printf("nvt: sync probe %s\n", ok ? "answered" : "failed");
		return;
	}
	if (kernel_thread_start(nvt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
