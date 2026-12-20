/*
 * vayu IPA 4.1 / GSI 2.0 data transport, before MPSS and before WDS.
 *
 * Exact vayu-r-oss values (not the SM7325 driver): command EP5/ch4, LAN EP10/ch5,
 * WAN TX EP2/ch3 and WAN RX EP11/ch6. The GSI EE0 offset is 0x1c000 (GSI 2.0),
 * proven independently by vayu_qup_spi.c. Event rings are allocated dynamically.
 *
 * The four channels and the empty filter/route/header tables are real: every immediate
 * command must complete and the resulting SRAM headers are read back. data_ready is
 * never set by MMIO writes alone. A modem filter request not implemented yet clears it.
 * No default route, call, internet or configd success is claimed here.
 * vayu_cell_boundary_diag=1 (default 0): independent TX checksum/reference booleans,
 * RX parse reasons/common DL marker scalars, deferred and bounded.
 * vayu_ipa_tx_diag=1 (default 0): bounded, deferred read-only TX/RX diagnostics;
 * never changes MAP handling, endpoint setup or GSI writes.
 * vayu_ipa_flt_diag=1 (default 0): read-only AP table/EP2 snapshots on the IPA
 * thread every 2 s for 300 s, plus bounded LAN exception summaries (no addresses).
 * vayu_ipa_q6_smem=1: before MPSS, zero the three Q6 regions through DMA_SHARED_MEM
 * after table setup, like downstream ipa3_init_q6_smem(). Default 0 keeps the old commands.
 * vayu_ipa_flt_lift=1 (default 0): a modem filter request this AP cannot answer is counted and
 * said instead of closing the data path (vayu_ipa_data_filter_error()). 0 keeps the fail-closed
 * gate of the base tree; the flag only decides whether that gate is pulled. No register, table,
 * SRAM word or memory of any kind is written either way.
 * vayu_cell_probe_dl4=1 (default 0, in vayu_cell_net.c): the instrumented cell probe. Its steps
 * are published and vayu_cell_probe_dl4_check() reports a step that does not move, together with
 * the state that would explain it (ready, the fail-closed gate, a poisoned status stream, the
 * session generation, and how many diagnostic records were lost).
 * vayu_ipa_flt_req_diag=1 (default 0, in vayu_ipa_qmi.c): the modem's 0x23 request is decoded and
 * said without being answered.
 *
 * vayu_ipa_dl_fix4=1 (default 0, the whole block is vayu_ipa_dl_fix4.inc): one receiver for every
 * shape a downlink buffer can have -- bare IPv4/IPv6, a QMAP v1 element of any mux id, a QMAP
 * padding element, and a 32-byte status record in front of either, taken only while ENDP_STATUS
 * really has STATUS_EN set -- plus a read-only reading of the modem's own route rule for EP11 and of
 * the local header entry it points at. It prints whether that entry is a QMAP template with a mux id
 * or an empty entry of length 0 (neither adds a header, and only the first carries a mux), counts
 * every mux id it sees, and dumps the first 64 bytes of the first buffers it cannot parse. The
 * endpoint and the AP route slot are the ones the fix3 block writes: fix4 arms that block instead
 * of programming the same registers a second way. vayu_ipa_dl_fix4_mux=N sets the mux the AP's rule
 * compares against. With vayu_ipa_ep11_status=1 the WAN buffers reach this receiver before the
 * status stream, so a status record can no longer poison the frames behind it.
 * vayu_ipa_dl_fix3=1 (default 0, the whole block is vayu_ipa_dl_fix3.inc): the WAN consumer EP11
 * is programmed the way stock programs a WAN consumer for the "IP route" ingress shape -- no
 * header insertion, no metadata mask, no aggregation, and ENDP_STATUS naming EP11 only when
 * vayu_ipa_ep11_status asks for status capture (0 otherwise, so no 32-byte status record is ever
 * prepended) -- and the AP's own WAN route entries (slot 8 of the four route tables) get a
 * metadata/mux rule and a catch-all rule to EP11 with the local header table at offset 0. The
 * receiver then takes a bare IPv4/IPv6 packet, a 4-byte QMAP v1 element and a buffer with the
 * 32-byte status prefix, and delivers a MAP element whatever mux id it carries: the modem's own
 * route rule body carries mux 0 while WDS Bind Mux chose 1, so a mux-id check here would drop a
 * downlink that is otherwise intact. vayu_ipa_dl_fix3_mux=N (default the bound mux) sets the mux
 * the AP's own rule compares against. The system header table is not initialized: its entries are
 * shared with the modem's rules (the modem's slot 4 uses the system bit with hdr_off 14).
 *
 * vayu_ipa_ap_wan_route=1 (default 0): the AP's WAN route slot gets a rule the *hardware* resolves
 * without the modem's help, and the AP's header table is placed where such a rule expects it. Before
 * MPSS, and only there, three things happen: a 2 KiB DMA buffer in the same physically contiguous
 * pool (IPA 4.1 has no SRAM for the AP's headers: apps_hdr_size 0, apps_hdr_size_ddr 0x800 --
 * reports/r165/reference-cell166/ds-ipa_utils.c, ipa_4_1_mem_part) becomes the AP's system header
 * table through one IPA_HDR_INIT_SYSTEM immediate command (opcode 10, payload: the table's 64-bit
 * address, ipahal.h:203-208, ipa_hdr.c:255-268); one 8-byte route rule and the zero word that ends
 * its list go into a second small buffer; and slot 8 of the v4 route tables (the first index IPA 4.1
 * leaves the application processor, ds-ipa_utils.c: v4_apps_rt_index_lo 0x8) is pointed at it. The
 * rule is unconditional (en_rule 0, so the rule body is the header alone), dst_ep 11, system 1
 * (the header comes from the DDR table above), hdr_offset 0, proc_ctx 0, priority 0 -- the exact
 * bit fields of struct ipa3_0_rt_rule_hw_hdr (reports/r165/reference-cell174/ipahal_fltrt_i.h:95-111,
 * reports/r165/reference-cell174/ipahal_fltrt.c:224-266). Slot 8 goes into the image the
 * ROUTING_INIT commands carry, so the six table commands are the only writes; nothing is patched in
 * SRAM afterwards. modem slots 0..7 and the v6 tables are not touched, and nothing at all is
 * written once MPSS has started (the prepare path refuses that before any of this runs).
 *   vayu_ipa_ap_wan_hdr=0  the entry at hdr_offset 0 is filled with zeros instead of the QMAP mux 1
 *                          header {00 01 00 00}; default 1 writes the QMAP header, which
 *                          vayu_ipa_dl_fix5's receiver takes as a MAP element with no payload and
 *                          then delivers the frame behind it, and which an endpoint with HDR_LEN 0
 *                          simply does not have to insert.
 * The rest of the DDR table is zero, which is what the modem's own slot 4 rule (system 1,
 * hdr_offset 14, i.e. byte 56) was measured to expect: four zero metadata bytes (QMAP mux 0). The
 * line "vayu-ipa: [f12b] ap_wan_route=1 hdr_sys_init=... rt_slot=8 pre_mpss=1" says what happened,
 * and dl_fix3/dl_fix5's own readback (bsd/dev/vayu_ipa_dl_rules.inc) still shows slot 8 and the
 * modem's slots 0..7 afterwards. When vayu_ipa_dl_fix3=1 or vayu_ipa_dl_fix5=1 is also set, the
 * route slot is written once more after them, because both write slot 8 themselves with system 0;
 * the last writer is this one, so the flag decides which rule the hardware uses.
 * a10-gsi switches (e1-e4, 18.11: with vayu_ipa_data=1 the SoC stops right after "about to cmd",
 * the first GSI group of the command channel). All default 0, i.e. the old sequence:
 *   vayu_ipa_data_trace=1     (bit 0) from the cmd channel's setup until the tables are read back,
 *                             every single GSI/IPA register access is said first ("vayu-ipa-data: mmio
 *                             #N wr|rd <pa> (<name>) ...") and left as a persist breadcrumb, then a
 *                             pause of vayu_ipa_data_trace_ms (default 300) before the access itself;
 *                             a read's value follows ("mmio #N rd -> <value>"). Inside a poll loop only
 *                             the first read is said; the rest are breadcrumbs and one summary line.
 *                             Any nonzero value still gives the old per-packet lines (2: only those).
 *   vayu_gsi_mainline=1       channel_setup() as mainline v6.12 gsi.c does it for the v4.0 register set
 *                             (gsi_evt_ring_program, gsi_channel_program): EV_CH_E_CNTXT_8 MODT 32 /
 *                             MODC 1, CH_C_QOS WRR 15 for the command channel and 0 + USE_ESCAPE_BUF_ONLY
 *                             (bit 10) for the others, GPI scratch (max_outstanding_tre = tlv * 16,
 *                             outstanding_threshold = 2 * 16) with SCRATCH_3's low 16 bits kept, no
 *                             DOORBELL_1 and no ENDP_GSI_CFG1 read. ALLOCATE/START/... are polled
 *                             (interrupts stay off): SRC_CH/EV_IRQ bit or the CNTXT_0 state, and
 *                             each command says "vayu-ipa-data: mainline: ...".
 *   vayu_gsi_mainline=2       only: no DOORBELL_1 writes (event ring and channel), the rest as before.
 *   vayu_gsi_mainline=4       only: ENDP_GSI_CFG1 (0x1e42794 + 4 * ep) is not read.
 *
 * c-cell (hackios-raphael on the same SM8150, kernel/bsd/dev/hakios.ipa.c:801-853: all four channels
 * programmed, only command and LAN started before INIT_MODEM_DRIVER, WAN TX/RX started once 0x22 went
 * out). One switch, default 0 (all four started here, before MPSS, as before):
 *   vayu_ipa_dl_rules_relbase=1: read-only corrected local table addressing (requires dl_rules).
 *   vayu_ipa_ep11_status=1: consumer STATUS=1 and bounded status32/QMAP stream parser.
 *   vayu_ipa_ep2_status_modem=1: AP WAN producer STATUS=0x1b to Q6_WAN_CONS, all default 0.
 *   vayu_ipa_dl_rules=1    default 0: bounded rule-header/CB6/drop reads, requires dl_observe.
 *   vayu_ipa_dl_observe=1  default 0: bounded read-only EP3/10/11, AP table pointers, rings and RX mux aggregates.
 *   vayu_ipa_wan_after_qmi=1  vayu_ipa_data_prepare() still runs before MPSS and does everything it did --
 *                             the four channels and event rings allocated and programmed, the endpoints,
 *                             the six table commands and their readback -- but starts only cmd and
 *                             lan-rx. wan-tx (ch3/EP2) and wan-rx (ch6/EP11) stay allocated and stopped
 *                             until vayu_ipa_data_start_wan(), which vayu_ipa_qmi.c calls once
 *                             INIT_COMPLETE_IND (0x22) was sent (with vayu_ipa_ready_mainline=2 that is
 *                             after 0x35 too: Raphael's order). It issues GSI START for those two channels
 *                             of our own EE0 and posts the RX ring; no IPA SRAM, table or endpoint
 *                             register is written after MPSS, so the guard against rewriting
 *                             modem-owned tables holds. vayu_ipa_data_ready() is false until then.
 */
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <sys/vayu_f42_03_logic.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/vayu_ipa_tx_diag.h>
#include <sys/vayu_cell_probe.h>
#include <sys/vayu_cell_probe_l3.h>
#include <sys/vayu_ipa_status.h>
#include <vm/memory_types.h>
#include <sys/vayu_cell_net.h>
#include <sys/vayu_cell_qmap.h>
#include <sys/vayu_ipa.h>
#include <sys/vayu_ipa_data.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern void loader_log_putc(char c);
extern kern_return_t thread_terminate(thread_t thread);

#define IPA_PHYS                0x1e40000UL
#define IPA_SIZE                0x2000UL
#define IPA_DEBUG_PHYS          0x1e42000UL
#define IPA_DEBUG_SIZE          0x1000UL
#define IPA_SRAM_PHYS           0x1e50000UL   /* legacy v4.5 offset; real window comes from vayu_ipa_sram_base() */
#define IPA_SRAM_SIZE           0x2800UL
#define GSI_PHYS                0x1e04000UL
#define GSI_SIZE                0x28000UL
#define GSI_EE0                 0x1c000
#define ELEMENT_SIZE            16
#define IPA_POOL_SIZE           (1024 * 1024)
#define IPA_POOL_ALIGN          16384

#define CH_CNTXT(c, n)          (GSI_EE0 + 0x80 * (c) + 4 * (n))
#define CH_QOS(c)               (GSI_EE0 + 0x5c + 0x80 * (c))
#define CH_SCRATCH(c, n)        (GSI_EE0 + 0x60 + 0x80 * (c) + 4 * (n))
#define EV_CNTXT(e, n)          (GSI_EE0 + 0x1000 + 0x80 * (e) + 4 * (n))
#define CH_DOORBELL(c)          (GSI_EE0 + 0x2000 + 8 * (c))
#define EV_DOORBELL(e)          (GSI_EE0 + 0x2100 + 8 * (e))
#define GSI_STATUS              (GSI_EE0 + 0x3000)
#define GSI_CH_CMD              (GSI_EE0 + 0x3008)
#define GSI_EV_CMD              (GSI_EE0 + 0x3010)
#define GSI_HW_PARAM_2          (GSI_EE0 + 0x3040)
#define GSI_SW_VERSION          (GSI_EE0 + 0x3044)
#define CNTXT_TYPE_IRQ          (GSI_EE0 + 0x3080)
#define CNTXT_TYPE_IRQ_MSK      (GSI_EE0 + 0x3088)
#define CNTXT_SRC_CH_IRQ        (GSI_EE0 + 0x3090)
#define CNTXT_SRC_EV_IRQ        (GSI_EE0 + 0x3094)
#define CNTXT_SRC_CH_IRQ_MSK    (GSI_EE0 + 0x3098)
#define CNTXT_SRC_EV_IRQ_MSK    (GSI_EE0 + 0x309c)
#define CNTXT_SRC_CH_IRQ_CLR    (GSI_EE0 + 0x30a0)
#define CNTXT_SRC_EV_IRQ_CLR    (GSI_EE0 + 0x30a4)
#define CNTXT_SRC_IEOB_IRQ_MSK  (GSI_EE0 + 0x30b8)
#define CNTXT_SRC_IEOB_IRQ_CLR  (GSI_EE0 + 0x30c0)
#define CNTXT_GLOB_IRQ_STTS     (GSI_EE0 + 0x3100)
#define CNTXT_GLOB_IRQ_EN       (GSI_EE0 + 0x3108)
#define CNTXT_GLOB_IRQ_CLR      (GSI_EE0 + 0x3110)
#define CNTXT_GSI_IRQ_STTS      (GSI_EE0 + 0x3118)
#define CNTXT_GSI_IRQ_EN        (GSI_EE0 + 0x3120)
#define CNTXT_GSI_IRQ_CLR       (GSI_EE0 + 0x3128)
#define CNTXT_INTSET            (GSI_EE0 + 0x3180)
#define CNTXT_MSI_LSB           (GSI_EE0 + 0x3188)
#define CNTXT_MSI_MSB           (GSI_EE0 + 0x318c)
#define GSI_ERROR_LOG           (GSI_EE0 + 0x3200)
#define GSI_ERROR_LOG_CLR       (GSI_EE0 + 0x3210)
#define CNTXT_SCRATCH_0         (GSI_EE0 + 0x3400)
#define CNTXT_SCRATCH_1         (GSI_EE0 + 0x3404)

#define GSI_ALLOCATE            0
#define GSI_START               1
#define GSI_STOP                2
#define GSI_RESET               9
#define GSI_DEALLOCATE          10
#define GSI_TYPE_GPI            2
#define GSI_EVT_TYPE_GPI        2
#define GSI_EVT_RING_INT_MODT   32              /* mainline gsi.c: 1 ms of the 32 kHz clock */
#define GSI_ML_SEQUENCE         1u              /* vayu_gsi_mainline bits */
#define GSI_ML_NO_DB1           2u
#define GSI_ML_NO_CFG1          4u

#define ENDP_CTRL(ep)           (0x800 + 0x70 * (ep))
#define ENDP_CFG(ep)            (0x808 + 0x70 * (ep))
#define ENDP_NAT(ep)            (0x80c + 0x70 * (ep))
#define ENDP_HDR(ep)            (0x810 + 0x70 * (ep))
#define ENDP_HDR_EXT(ep)        (0x814 + 0x70 * (ep))
#define ENDP_METADATA_MASK(ep)  (0x818 + 0x70 * (ep))
#define ENDP_MODE(ep)           (0x820 + 0x70 * (ep))
#define ENDP_AGGR(ep)           (0x824 + 0x70 * (ep))
#define ENDP_HOLB(ep)           (0x82c + 0x70 * (ep))
#define ENDP_DEAGGR(ep)         (0x834 + 0x70 * (ep))
#define ENDP_RSRC_GRP(ep)       (0x838 + 0x70 * (ep))
#define ENDP_SEQ(ep)            (0x83c + 0x70 * (ep))
#define ENDP_STATUS(ep)         (0x840 + 0x70 * (ep))
#define ENDP_GSI_CFG1(ep)       (0x794 + 4 * (ep))
#define IPA_ENABLED_PIPES       0x38
#define IPA_LOCAL_PROC_BASE     0x1e8
#define IPA_HASH_FLUSH          0x14c

#define IPA_CMD_V4_FILTER       3
#define IPA_CMD_V6_FILTER       4
#define IPA_CMD_V4_ROUTE        7
#define IPA_CMD_V6_ROUTE        8
#define IPA_CMD_HDR_LOCAL       9
#define IPA_CMD_HDR_SYSTEM      10              /* IPA_IMM_CMD_HDR_INIT_SYSTEM (reports/r165/reference-cell175/ipahal.c:680) */
#define IPA_CMD_DMA_SHARED      19
#define TRE_CHAIN               (1u << 0)
#define TRE_IEOT                (1u << 9)
#define TRE_BEI                 (1u << 10)
#define TRE_TYPE_XFER           (2u << 16)
#define TRE_TYPE_COMMAND        (3u << 16)
#define GSI_EVT_SUCCESS         1
#define GSI_EVT_EOT             2
#define GSI_EVT_EOB             4

static int say(const char *format, ...) __printflike(1, 2);
static int
say(const char *format, ...)
{
	char line[320];
	va_list list;
	int length;
	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) loader_log_putc(*c);
	printf("%s", line);
	return length;
}

static vm_offset_t ipa_regs, ipa_debug, gsi_regs;
static LCK_GRP_DECLARE(ipa_data_lock_group, "vayu-ipa-data");
static LCK_MTX_DECLARE(ipa_data_lock, &ipa_data_lock_group);

/*
 * vayu_ipa_data_trace=1: the per-access trace. e1-e4 stopped somewhere in the cmd group with the
 * line before it already out; a line and a breadcrumb before each access, then a pause long enough
 * for the line to leave, make the last line in the live log the access that never finished.
 */
static bool mmio_trace, mmio_quiet;
static uint32_t mmio_trace_ms = 300, mmio_seq, mmio_quiet_reads, mmio_quiet_pa, mmio_quiet_value;
static char mmio_tag[32];
static uint32_t gsi_mainline = 1;
static uint32_t ep11_status = 1, ep2_status_modem;
struct channel;
static void receive_qmap(struct channel *,const uint8_t *,uint32_t,uint32_t);
static void status_capture(unsigned);
static bool vayu_ipa_dl_fix3_active(void);
static void dl_fix3_receive(struct channel *,const uint8_t *,size_t);
static uint32_t vayu_ipa_dl_fix3_hdr(void);
static uint32_t vayu_ipa_dl_fix3_hdr_ext(void);
static bool dl_fix3_parse(void);
static bool vayu_ipa_dl_fix3_prepare(void);
bool vayu_ipa_ap_wan_route_active(void);     /* vayu_ipa_qmi.c: the gate of vayu_ipa_dl_ex37 */
static bool vayu_ipa_dl_fix4_active(void);
static void dl_fix4_receive(struct channel *,const uint8_t *,size_t);
static bool dl_fix4_parse(void);
static void vayu_ipa_dl_fix4_prepare(void);
static uint32_t probe_dl4_ring;
static uint64_t status_seen_total;
static bool dl4_ring_mode(void);


static uint32_t
mmio_pa(char block, uint32_t off)
{
	return (uint32_t)(block == 'G' ? GSI_PHYS : block == 'I' ? IPA_PHYS : IPA_DEBUG_PHYS) + off;
}

static void
mmio_name(char block, uint32_t off, char *name, size_t size)
{
	static const struct { uint32_t off; const char *name; } gsi_fixed[] = {
		{ GSI_STATUS, "GSI_STATUS" }, { GSI_CH_CMD, "CH_CMD" }, { GSI_EV_CMD, "EV_CH_CMD" },
		{ GSI_HW_PARAM_2, "HW_PARAM_2" }, { GSI_SW_VERSION, "SW_VERSION" },
		{ CNTXT_TYPE_IRQ, "CNTXT_TYPE_IRQ" }, { CNTXT_TYPE_IRQ_MSK, "CNTXT_TYPE_IRQ_MSK" },
		{ CNTXT_SRC_CH_IRQ, "CNTXT_SRC_CH_IRQ" }, { CNTXT_SRC_EV_IRQ, "CNTXT_SRC_EV_IRQ" },
		{ CNTXT_SRC_CH_IRQ_MSK, "CNTXT_SRC_CH_IRQ_MSK" }, { CNTXT_SRC_EV_IRQ_MSK, "CNTXT_SRC_EV_IRQ_MSK" },
		{ CNTXT_SRC_CH_IRQ_CLR, "CNTXT_SRC_CH_IRQ_CLR" }, { CNTXT_SRC_EV_IRQ_CLR, "CNTXT_SRC_EV_IRQ_CLR" },
		{ CNTXT_SRC_IEOB_IRQ_MSK, "CNTXT_SRC_IEOB_MSK" }, { CNTXT_SRC_IEOB_IRQ_CLR, "CNTXT_SRC_IEOB_CLR" },
		{ CNTXT_GLOB_IRQ_STTS, "CNTXT_GLOB_IRQ_STTS" }, { CNTXT_GLOB_IRQ_EN, "CNTXT_GLOB_IRQ_EN" },
		{ CNTXT_GLOB_IRQ_CLR, "CNTXT_GLOB_IRQ_CLR" }, { CNTXT_GSI_IRQ_STTS, "CNTXT_GSI_IRQ_STTS" },
		{ CNTXT_GSI_IRQ_EN, "CNTXT_GSI_IRQ_EN" }, { CNTXT_GSI_IRQ_CLR, "CNTXT_GSI_IRQ_CLR" },
		{ CNTXT_INTSET, "CNTXT_INTSET" }, { CNTXT_MSI_LSB, "CNTXT_MSI_LSB" }, { CNTXT_MSI_MSB, "CNTXT_MSI_MSB" },
		{ GSI_ERROR_LOG, "ERROR_LOG" }, { GSI_ERROR_LOG_CLR, "ERROR_LOG_CLR" },
		{ CNTXT_SCRATCH_0, "CNTXT_SCRATCH_0" }, { CNTXT_SCRATCH_1, "CNTXT_SCRATCH_1" },
	};
	static const char *const endp[0x70 / 4] = {
		[0x00 / 4] = "CTRL", [0x08 / 4] = "CFG", [0x0c / 4] = "NAT", [0x10 / 4] = "HDR",
		[0x14 / 4] = "HDR_EXT", [0x18 / 4] = "HDR_METADATA_MASK", [0x20 / 4] = "MODE",
		[0x24 / 4] = "AGGR", [0x2c / 4] = "HOL_BLOCK_EN", [0x34 / 4] = "DEAGGR",
		[0x38 / 4] = "RSRC_GRP", [0x3c / 4] = "SEQ", [0x40 / 4] = "STATUS",
	};

	if (block == 'D') {
		if (off >= 0x794 && off < 0x794 + 4 * 32 && (off & 3) == 0) {
			snprintf(name, size, "EP%u_GSI_CFG1", (off - 0x794) / 4);
		} else {
			snprintf(name, size, "IPA_DEBUG+%#x", off);
		}
		return;
	}
	if (block == 'I') {
		uint32_t r = (off - 0x800) % 0x70;

		if (off >= 0x800 && off < 0x800 + 0x70 * 32 && (r & 3) == 0 && endp[r / 4] != NULL) {
			snprintf(name, size, "EP%u_%s", (off - 0x800) / 0x70, endp[r / 4]);
		} else {
			if (off == IPA_ENABLED_PIPES) strlcpy(name, "ENABLED_PIPES", size);
			else if (off == IPA_LOCAL_PROC_BASE) strlcpy(name, "LOCAL_PROC_BASE", size);
			else if (off == IPA_HASH_FLUSH) strlcpy(name, "HASH_FLUSH", size);
			else snprintf(name, size, "IPA+%#x", off);
		}
		return;
	}
	for (unsigned i = 0; i < sizeof(gsi_fixed) / sizeof(gsi_fixed[0]); i++) {
		if (gsi_fixed[i].off == off) {
			strlcpy(name, gsi_fixed[i].name, size);
			return;
		}
	}
	if (off >= GSI_EE0 && off < GSI_EE0 + 0x1000) {
		uint32_t c = (off - GSI_EE0) / 0x80, r = (off - GSI_EE0) % 0x80;

		if (r < 0x10) snprintf(name, size, "CH%u_CNTXT_%u", c, r / 4);
		else if (r == 0x5c) snprintf(name, size, "CH%u_QOS", c);
		else if (r >= 0x60 && r < 0x70) snprintf(name, size, "CH%u_SCRATCH_%u", c, (r - 0x60) / 4);
		else snprintf(name, size, "CH%u+%#x", c, r);
	} else if (off >= GSI_EE0 + 0x1000 && off < GSI_EE0 + 0x2000) {
		uint32_t e = (off - GSI_EE0 - 0x1000) / 0x80, r = (off - GSI_EE0 - 0x1000) % 0x80;

		if (r < 0x38) snprintf(name, size, "EV%u_CNTXT_%u", e, r / 4);
		else snprintf(name, size, "EV%u+%#x", e, r);
	} else if (off >= GSI_EE0 + 0x2000 && off < GSI_EE0 + 0x2200) {
		uint32_t at = off - GSI_EE0 - 0x2000;

		snprintf(name, size, "%s%u_DOORBELL_%u", at < 0x100 ? "CH" : "EV", (at & 0xff) / 8, (at & 7) / 4);
	} else {
		snprintf(name, size, "GSI+%#x", off);
	}
}

static void
mmio_before(char block, uint32_t off, bool write, uint32_t value)
{
	char name[32];
	uint32_t pa = mmio_pa(block, off);

	mmio_seq++;
	if (!write && mmio_quiet) {
		mmio_quiet_reads++;
		mmio_quiet_pa = pa;
		snprintf(mmio_tag, sizeof(mmio_tag), "d#%u rd poll", mmio_seq);
		vayu_ipa_data_mark(mmio_tag, pa, false, false);
		return;
	}
	mmio_name(block, off, name, sizeof(name));
	if (write) {
		say("vayu-ipa-data: mmio #%u wr %#x (%s) <- %#x, cpu %u\n", mmio_seq, pa, name, value,
		    (unsigned)cpu_number());
	} else {
		say("vayu-ipa-data: mmio #%u rd %#x (%s), cpu %u\n", mmio_seq, pa, name, (unsigned)cpu_number());
	}
	snprintf(mmio_tag, sizeof(mmio_tag), "d#%u %s %s", mmio_seq, write ? "wr" : "rd", name);
	vayu_ipa_data_mark(mmio_tag, pa, write, false);
	if (mmio_trace_ms != 0) delay_for_interval(mmio_trace_ms, NSEC_PER_MSEC);
}

static void
mmio_after(char block, uint32_t off, bool write, uint32_t value)
{
	vayu_ipa_data_mark(mmio_tag, mmio_pa(block, off), write, true);
	if (write) return;
	if (mmio_quiet) {
		mmio_quiet_value = value;
	} else {
		say("vayu-ipa-data: mmio #%u rd -> %#x\n", mmio_seq, value);
	}
}

/* Poll loops: after the first round only breadcrumbs, then one line for the rest. */
static inline void
poll_quiet(void)
{
	mmio_quiet = mmio_trace;
}
static void
poll_end(void)
{
	if (mmio_quiet && mmio_quiet_reads != 0) {
		say("vayu-ipa-data: mmio poll: %u more reads, the last %#x -> %#x (up to #%u)\n", mmio_quiet_reads,
		    mmio_quiet_pa, mmio_quiet_value, mmio_seq);
	}
	mmio_quiet = false;
	mmio_quiet_reads = 0;
}

static inline uint32_t
mmio_rd(char block, vm_offset_t base, uint32_t off)
{
	uint32_t value;

	if (mmio_trace) mmio_before(block, off, false, 0);
	value = *(volatile uint32_t *)(base + off);
	if (mmio_trace) mmio_after(block, off, false, value);
	return value;
}
static inline void
mmio_wr(char block, vm_offset_t base, uint32_t off, uint32_t value)
{
	if (mmio_trace) mmio_before(block, off, true, value);
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb sy" ::: "memory");
	if (mmio_trace) mmio_after(block, off, true, value);
}

static inline uint32_t
ipa_rd(uint32_t off) { return mmio_rd('I', ipa_regs, off); }
static inline void
ipa_wr(uint32_t off, uint32_t value) { mmio_wr('I', ipa_regs, off, value); }
static inline uint32_t
debug_rd(uint32_t off) { return mmio_rd('D', ipa_debug, off); }
static inline uint32_t
gsi_rd(uint32_t off) { return mmio_rd('G', gsi_regs, off); }
static inline void
gsi_wr(uint32_t off, uint32_t value) { mmio_wr('G', gsi_regs, off, value); }
static inline uint64_t
sram_rd64(vm_offset_t sram, uint32_t off) { return *(volatile uint64_t *)(sram + off); }

struct dma {
	vm_offset_t virt;
	uint64_t phys;
};

static uint8_t ipa_pool[IPA_POOL_SIZE] __attribute__((aligned(IPA_POOL_ALIGN)));
static uint64_t pool_phys;
static size_t pool_used;

static bool
pool_init(void)
{
	pool_phys = kvtophys((vm_offset_t)ipa_pool);
	if (pool_phys < 0x80000000ULL || pool_phys + sizeof(ipa_pool) - 1 > 0xffffffffULL ||
	    (pool_phys & 0xfff)) {
		say("vayu-ipa-data: pool phys %#llx is outside the IPA SMMU DDR identity window\n",
		    (unsigned long long)pool_phys);
		return false;
	}
	for (size_t at = 0; at < sizeof(ipa_pool); at += PAGE_SIZE) {
		if (kvtophys((vm_offset_t)ipa_pool + at) != pool_phys + at) {
			say("vayu-ipa-data: pool is not contiguous at %#zx\n", at);
			return false;
		}
	}
	pool_used = 0;                       /* a failed/stopped prepare may be retried */
	memset(ipa_pool, 0, sizeof(ipa_pool));
	say("vayu-ipa-data: DMA pool %#llx..%#llx, physically contiguous, IOVA=PA\n",
	    (unsigned long long)pool_phys, (unsigned long long)(pool_phys + sizeof(ipa_pool) - 1));
	return true;
}

static bool
pool_take(struct dma *d, size_t size, size_t align)
{
	size_t at = (pool_used + align - 1) & ~(align - 1);

	if (align == 0 || (align & (align - 1)) || at > sizeof(ipa_pool) || size > sizeof(ipa_pool) - at) {
		say("vayu-ipa-data: pool exhausted: used %#zx need %#zx align %#zx\n", pool_used, size, align);
		return false;
	}
	d->virt = (vm_offset_t)ipa_pool + at;
	d->phys = pool_phys + at;
	pool_used = at + size;
	memset((void *)d->virt, 0, size);
	return true;
}

static void
dma_sync(vm_offset_t virt, size_t size)
{
	vm_offset_t from = virt & ~63ul;

	FlushPoC_DcacheRegion(from, ((virt + size + 63) & ~63ul) - from);
	__asm__ volatile("dsb sy" ::: "memory");
}

struct tre {
	uint64_t addr;
	uint16_t len_opcode;
	uint16_t reserved;
	uint32_t flags;
};
struct event {
	uint64_t xfer;
	uint16_t len;
	uint8_t reserved1;
	uint8_t code;
	uint16_t reserved2;
	uint8_t type;
	uint8_t chid;
};
static_assert(sizeof(struct tre) == 16, "GSI TRE is 16 bytes");
static_assert(sizeof(struct event) == 16, "GSI event is 16 bytes");

struct channel {
	const char *name;
	uint8_t id, endpoint;
	uint32_t event_id;
	bool to_ipa, command, qmap, aggregate, close_eof;
	uint32_t slots, buffer_size, low_weight;
	uint32_t tlv;                            /* msm-4.14 ipa_utils.c IPA_4_1 ipa_if_tlv */
	struct dma tre_ring, event_ring, data;
	uint32_t next, done, events;
	bool event_allocated, allocated, started;
	uint64_t packets, bytes, dropped, errors;
};

static struct channel channels[] = {
	{ .name = "cmd", .id = 4, .endpoint = 5, .event_id = ~0u, .to_ipa = true,
	  .command = true, .slots = 16, .buffer_size = 256, .low_weight = 15, .tlv = 20 },
	{ .name = "lan-rx", .id = 5, .endpoint = 10, .event_id = ~0u,
	  .aggregate = true, .slots = 8, .buffer_size = 8192, .low_weight = 1, .tlv = 9 },
	{ .name = "wan-tx", .id = 3, .endpoint = 2, .event_id = ~0u, .to_ipa = true,
	  .qmap = true, .slots = 64, .buffer_size = 2048, .low_weight = 1, .tlv = 16 },
	{ .name = "wan-rx", .id = 6, .endpoint = 11, .event_id = ~0u,
	  .qmap = true, .aggregate = true, .close_eof = true, .slots = 16,
	  .buffer_size = 16384, .low_weight = 1, .tlv = 9 },
};
#define NCHANNELS (sizeof(channels) / sizeof(channels[0]))
#define COMMAND (&channels[0])
#define LAN_RX (&channels[1])
#define WAN_TX (&channels[2])
#define WAN_RX (&channels[3])
static uint32_t max_event_rings;
static bool prepared, ready, filter_failed, stopping, thread_running;
/* vayu_ipa_flt_lift=1: the modem's filter request is counted and said, and the data path is left
 * as it is instead of being closed by it. 0 keeps the fail-closed behaviour of the base tree. */
static uint32_t flt_lift;
static uint64_t flt_lifted;
/* vayu_ipa_wan_after_qmi=1: WAN TX/RX are started by vayu_ipa_data_start_wan(), after 0x22. */
static uint32_t wan_after_qmi;
/* vayu_ipa_tx_nopad=1 (default 0): mainline SM8150 WAN_TX EP2 (HDR=0x44 HDR_EXT=0x1, pad=0). */
static uint32_t tx_nopad;
static bool wan_pending;
static uint32_t trace;
static bool first_packet_seen;
/* QMAP boundary counters: the demux is mux 1 only; command frames are dropped.
 * tx_diag classifies their control header without changing that legacy policy. */
static uint32_t qmap_commands, qmap_unknown_mux;
static bool qmap_rx_logged;

/* vayu-data: S10: the first packet either way, once. The counters in vayu_cell_net_get_status()
 * carry the rest. */
static void
first_packet(const char *way, const char *channel, uint32_t bytes)
{
	if (first_packet_seen) return;
	first_packet_seen = true;
	say("vayu-data: S10 FIRST PACKET: OK %s via %s, %u bytes\n", way, channel, bytes);
}

static inline vm_offset_t
slot_virt(const struct channel *ch, uint32_t slot)
{
	return ch->data.virt + (vm_offset_t)slot * ch->buffer_size;
}
static inline uint64_t
slot_phys(const struct channel *ch, uint32_t slot)
{
	return ch->data.phys + (uint64_t)slot * ch->buffer_size;
}
static inline struct tre *
tre_at(struct channel *ch, uint32_t index)
{
	return (struct tre *)(ch->tre_ring.virt + (index % ch->slots) * ELEMENT_SIZE);
}

static void
gsi_error(const char *what)
{
	uint32_t log = gsi_rd(GSI_ERROR_LOG);

	say("vayu-ipa-data: %s: GSI status %#x error %#x (code %u type %u EE %u index %u), global %#x general %#x\n",
	    what, gsi_rd(GSI_STATUS), log, (log >> 12) & 0xf, (log >> 24) & 0xf,
	    log >> 28, (log >> 19) & 0x1f, gsi_rd(CNTXT_GLOB_IRQ_STTS), gsi_rd(CNTXT_GSI_IRQ_STTS));
}

static uint32_t
channel_state(const struct channel *ch, bool event)
{
	return (gsi_rd(event ? EV_CNTXT(ch->event_id, 0) : CH_CNTXT(ch->id, 0)) >> 20) & 0xf;
}

static bool
gsi_command(struct channel *ch, bool event, uint32_t opcode, uint32_t wanted)
{
	uint32_t number = event ? ch->event_id : ch->id, state = 0, source = 0, us;
	uint32_t source_reg = event ? CNTXT_SRC_EV_IRQ : CNTXT_SRC_CH_IRQ;
	bool mainline = (gsi_mainline & GSI_ML_SEQUENCE) != 0;

	/* vayu_gsi_mainline=1: gsi_irq_{ch,ev}_ctrl_enable() clears every stale completion first; the
	 * completion mainline waits for is this context's bit in CNTXT_SRC_{CH,EV_CH}_IRQ (gsi_isr_*_ctrl),
	 * polled here because the GSI interrupt stays masked. */
	if (mainline) gsi_wr(event ? CNTXT_SRC_EV_IRQ_CLR : CNTXT_SRC_CH_IRQ_CLR, ~0u);
	gsi_wr(event ? GSI_EV_CMD : GSI_CH_CMD, number | opcode << 24);
	for (us = 0; us < 250000; us += 100) {
		if (mainline) {
			source = gsi_rd(source_reg);
			if (source & 1u << number) break;
		}
		state = channel_state(ch, event);
		if (state == wanted) break;
		poll_quiet();
		delay_for_interval(100, NSEC_PER_USEC);
	}
	poll_end();
	if (mainline) {
		uint32_t type = gsi_rd(CNTXT_TYPE_IRQ);

		if (!(source & 1u << number)) source = gsi_rd(source_reg);
		state = channel_state(ch, event);
		say("vayu-ipa-data: mainline: %s command %u on %s %u: state %u (wanted %u) after %u us, "
		    "TYPE_IRQ %#x, SRC_%s_IRQ %#x\n", ch->name, opcode, event ? "event" : "channel", number, state,
		    wanted, us, type, event ? "EV" : "CH", source);
	}
	gsi_wr(event ? CNTXT_SRC_EV_IRQ_CLR : CNTXT_SRC_CH_IRQ_CLR, 1u << number);
	if (state != wanted) {
		say("vayu-ipa-data: %s command %#x on %s %u: state %u, expected %u\n",
		    ch->name, opcode, event ? "event" : "channel", number, state, wanted);
		gsi_error(ch->name);
		return false;
	}
	return true;
}

static void
gsi_interrupts_off(void)
{
	gsi_wr(CNTXT_INTSET, 1);               /* IRQ mode, but every source is polled/masked */
	gsi_wr(CNTXT_MSI_LSB, 0);
	gsi_wr(CNTXT_MSI_MSB, 0);
	gsi_wr(GSI_ERROR_LOG, 0);
	gsi_wr(CNTXT_TYPE_IRQ_MSK, 0);
	gsi_wr(CNTXT_SRC_CH_IRQ_MSK, 0);
	gsi_wr(CNTXT_SRC_EV_IRQ_MSK, 0);
	gsi_wr(CNTXT_SRC_IEOB_IRQ_MSK, 0);
	gsi_wr(CNTXT_GLOB_IRQ_EN, 0);
	gsi_wr(CNTXT_GSI_IRQ_EN, 0);
	gsi_wr(CNTXT_SRC_CH_IRQ_CLR, ~0u);
	gsi_wr(CNTXT_SRC_EV_IRQ_CLR, ~0u);
	gsi_wr(CNTXT_SRC_IEOB_IRQ_CLR, ~0u);
	gsi_wr(CNTXT_GLOB_IRQ_CLR, ~0u);
	gsi_wr(CNTXT_GSI_IRQ_CLR, ~0u);
	gsi_wr(GSI_ERROR_LOG_CLR, ~0u);
	gsi_wr(CNTXT_SCRATCH_0, 0);
	gsi_wr(CNTXT_SCRATCH_1, 0);
}

static bool
event_claim(struct channel *ch)
{
	for (uint32_t e = 0; e < max_event_rings; e++) {
		bool used = false;
		for (unsigned i = 0; i < NCHANNELS; i++) {
			if (channels[i].event_allocated && channels[i].event_id == e) used = true;
		}
		if (!used && ((gsi_rd(EV_CNTXT(e, 0)) >> 20) & 0xf) == 0) {
			ch->event_id = e;
			return true;
		}
	}
	say("vayu-ipa-data: %s: no free event ring\n", ch->name);
	return false;
}

static bool
endpoint_check(const struct channel *ch)
{
	uint32_t expected = 1u << 16 | (uint32_t)ch->id << 8, cfg = 0;

	/* TZ/FW owns this binding. It may still be finishing ipa_fws startup; never
	 * write the register, but allow a bounded 100 ms for it to appear. */
	for (unsigned ms = 0; ms < 100; ms++) {
		cfg = debug_rd(ENDP_GSI_CFG1(ch->endpoint));
		if ((cfg & 0x11f0f) == expected) {
			poll_end();
			return true;
		}
		poll_quiet();
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	poll_end();
	say("vayu-ipa-data: EP%u GSI_CFG1 %#x, expected %#x after 100 ms (TZ owns binding); refusing\n",
	    ch->endpoint, cfg, expected);
	return false;
}

static void
endpoint_program(const struct channel *ch)
{
	uint32_t ep = ch->endpoint, value;

	ipa_wr(ENDP_CTRL(ep), 0);
	ipa_wr(ENDP_CFG(ep), 0);                    /* no checksum offload */
	ipa_wr(ENDP_NAT(ep), 0);
	value = 0;
	if (ch->qmap) {
		if (ch->to_ipa && tx_nopad == 1) {
			value = 4 | 1u << 6;
		} else {
			value = 4 | 1u << 6 | 2u << 20;
			if (!ch->to_ipa) {
				/* RX: metadata in header byte 1 and packet size at bytes 2..3 is valid. */
				value |= 1u << 7 | 1u << 19;
			}
		}
	}
	/* LAN exceptions have no header at this stage: IPA_ROUTE does not retain one. */
	if (vayu_ipa_dl_fix3_active() && ch == WAN_RX) value = vayu_ipa_dl_fix3_hdr();
	ipa_wr(ENDP_HDR(ep), value);
	value = 0;
	if (ch->qmap) {
		if (ch->to_ipa && tx_nopad == 1) {
			value = 1;                             /* big endian only (mainline SM8150 TX) */
		} else {
			value = 1 | 1u << 1 | 1u << 3;        /* big endian, pad valid, length includes pad */
			if (ch->to_ipa) value |= 2u << 10;    /* 4-byte alignment */
		}
	} else if (!ch->to_ipa) {
		value = 1 | 1u << 1 | 2u << 10;       /* LAN header padding */
	}
	if (vayu_ipa_dl_fix3_active() && ch == WAN_RX) value = vayu_ipa_dl_fix3_hdr_ext();
	ipa_wr(ENDP_HDR_EXT(ep), value);
	value = !ch->to_ipa && ch->qmap ? 0xff000000 : 0;
	if (vayu_ipa_dl_fix3_active() && ch == WAN_RX) value = 0;   /* no metadata in the packet */
	ipa_wr(ENDP_METADATA_MASK(ep), value);
	if (ch->to_ipa) ipa_wr(ENDP_MODE(ep), ch->command ? 3 | LAN_RX->endpoint << 4 : 0);
	value = 0;
	if (!ch->to_ipa && ch->aggregate && !(vayu_ipa_dl_fix3_active() && ch == WAN_RX)) {
		uint32_t kb = ch->qmap ? 14 : 6;       /* WDA 0x3800 = 14 KiB; stock LAN = 6 */
		uint32_t packets = ch->qmap ? 16 : 0;
		value = 1 | 4u << 2 | kb << 5 | 1u << 10 | packets << 15 |
		    (ch->close_eof ? 1u << 21 : 0);  /* generic, 0.5 ms tick */
	} else if (ch->to_ipa && ch->qmap) {
		value = 2 | 6u << 2;                  /* deaggregate QCMAP */
	}
	ipa_wr(ENDP_AGGR(ep), value);
	if (ch->to_ipa) ipa_wr(ENDP_DEAGGR(ep), 0);
	else ipa_wr(ENDP_HOLB(ep), 0);
	ipa_wr(ENDP_RSRC_GRP(ep), 1);              /* IPA_v4_0_GROUP_UL_DL */
	if (ch->to_ipa) ipa_wr(ENDP_SEQ(ep), ch->command ? 0 : 0x804);
	value = ep == 11 && ep11_status == 1 ? 1 : ep == 2 && ep2_status_modem == 1 ? 0x1b : 0;
	/* vayu_ipa_dl_fix3=1: STATUS_ENDP names the endpoint whose header settings the status record
	 * describes (ipahal_reg: ENDP_STATUS bits 5..1). Without status capture the register is 0,
	 * so the hardware prepends nothing to a buffer the receiver reads as a frame. */
	if (ep == 11 && vayu_ipa_dl_fix3_active())
		value = ep11_status == 1 ? 1 | (uint32_t)ep << 1 : 0;
	ipa_wr(ENDP_STATUS(ep), value);
}

static bool
channel_setup(struct channel *ch)
{
	uint32_t c = ch->id;
	bool mainline = (gsi_mainline & GSI_ML_SEQUENCE) != 0;
	bool doorbell_1 = (gsi_mainline & (GSI_ML_SEQUENCE | GSI_ML_NO_DB1)) == 0;
	bool gsi_cfg1 = (gsi_mainline & (GSI_ML_SEQUENCE | GSI_ML_NO_CFG1)) == 0;

	if (!event_claim(ch)) return false;
	if (!gsi_cfg1) {
		say("vayu-ipa-data: %s: EP%u GSI_CFG1 not read (vayu_gsi_mainline=%u; mainline never reads it)\n",
		    ch->name, ch->endpoint, gsi_mainline);
	} else if (!endpoint_check(ch)) {
		return false;
	}
	if (((gsi_rd(CH_CNTXT(c, 0)) >> 20) & 0xf) != 0) {
		say("vayu-ipa-data: %s channel %u is already in use\n", ch->name, c);
		return false;
	}
	if (!gsi_command(ch, true, GSI_ALLOCATE, 1)) return false;
	ch->event_allocated = true;
	uint32_t e = ch->event_id;
	gsi_wr(EV_CNTXT(e, 0), GSI_EVT_TYPE_GPI | 1u << 16 | ELEMENT_SIZE << 24);
	gsi_wr(EV_CNTXT(e, 1), ch->slots * ELEMENT_SIZE);
	gsi_wr(EV_CNTXT(e, 2), (uint32_t)ch->event_ring.phys);
	gsi_wr(EV_CNTXT(e, 3), (uint32_t)(ch->event_ring.phys >> 32));
	/* mainline gsi_evt_ring_program: moderation MODT 1 ms, MODC 1, no counter; 9..13 (MSI data and
	 * address, RP update address) zero, as here. */
	gsi_wr(EV_CNTXT(e, 8), mainline ? GSI_EVT_RING_INT_MODT | 1u << 16 : 0);
	for (unsigned n = 9; n <= 13; n++) gsi_wr(EV_CNTXT(e, n), 0);
	if (doorbell_1) gsi_wr(EV_DOORBELL(e) + 4, (uint32_t)(ch->event_ring.phys >> 32));
	gsi_wr(EV_DOORBELL(e), (uint32_t)(ch->event_ring.phys + (ch->slots - 1) * ELEMENT_SIZE));

	if (!gsi_command(ch, false, GSI_ALLOCATE, 1)) return false;
	ch->allocated = true;
	gsi_wr(CH_CNTXT(c, 0), GSI_TYPE_GPI | (ch->to_ipa ? 1u << 3 : 0) |
	    e << 14 | ELEMENT_SIZE << 24);
	gsi_wr(CH_CNTXT(c, 1), ch->slots * ELEMENT_SIZE);
	gsi_wr(CH_CNTXT(c, 2), (uint32_t)ch->tre_ring.phys);
	gsi_wr(CH_CNTXT(c, 3), (uint32_t)(ch->tre_ring.phys >> 32));
	if (mainline) {
		/* gsi_channel_program, v4.0..v4.4: the command channel the highest WRR weight and the
		 * prefetch buffers; every other channel weight 0 and the escape buffer only (bit 10). */
		gsi_wr(CH_QOS(c), ch->command ? 15 : 1u << 10);
		/* GPI scratch: word 3 bits 16..31 max_outstanding_tre, word 4 bits 16..31
		 * outstanding_threshold; SCRATCH_3's bits 0..15 belong to the firmware and are kept. */
		gsi_wr(CH_SCRATCH(c, 0), 0);
		gsi_wr(CH_SCRATCH(c, 1), 0);
		gsi_wr(CH_SCRATCH(c, 2), (ch->tlv * ELEMENT_SIZE) << 16);
		uint32_t keep = gsi_rd(CH_SCRATCH(c, 3)) & 0xffff;
		gsi_wr(CH_SCRATCH(c, 3), (2u * ELEMENT_SIZE) << 16 | keep);
	} else {
		gsi_wr(CH_QOS(c), ch->low_weight);     /* direct mode, one prefetch, no escape-only */
		for (unsigned n = 0; n < 4; n++) gsi_wr(CH_SCRATCH(c, n), 0); /* v4.0+: no MCS smart prefetch */
	}
	if (doorbell_1) gsi_wr(CH_DOORBELL(c) + 4, (uint32_t)(ch->tre_ring.phys >> 32));
	endpoint_program(ch);
	return true;
}

static void
tre_fill(struct channel *ch, uint32_t index, uint64_t addr, uint16_t len_opcode, uint32_t flags)
{
	struct tre *t = tre_at(ch, index);
	t->addr = addr;
	t->len_opcode = len_opcode;
	t->reserved = 0;
	t->flags = flags;
	dma_sync((vm_offset_t)t, sizeof(*t));
}

static void
channel_doorbell(struct channel *ch)
{
	gsi_wr(CH_DOORBELL(ch->id), (uint32_t)(ch->tre_ring.phys + (ch->next % ch->slots) * ELEMENT_SIZE));
}

static void
receive_post(struct channel *ch)
{
	tre_fill(ch, ch->next, slot_phys(ch, ch->next % ch->slots),
	    (uint16_t)ch->buffer_size, TRE_TYPE_XFER | TRE_IEOT | TRE_BEI);
	ch->next++;
}

static bool
channel_start(struct channel *ch)
{
	if (!gsi_command(ch, false, GSI_START, 2)) return false;
	ch->started = true;
	if (!ch->to_ipa) {
		for (uint32_t slot = 0; slot + 1 < ch->slots; slot++) receive_post(ch);
		channel_doorbell(ch);                 /* slots-1: write==read means empty */
	}
	say("vayu-ipa-data: %s started: EP%u ch%u event %u, %u slots, buffers %u bytes\n",
	    ch->name, ch->endpoint, ch->id, ch->event_id, ch->slots, ch->buffer_size);
	return true;
}

static unsigned
channel_events(struct channel *ch, void (*each)(struct channel *, const struct event *, void *), void *context)
{
	uint32_t base = (uint32_t)ch->event_ring.phys, wp = gsi_rd(EV_CNTXT(ch->event_id, 4));
	unsigned count = 0;

	if (wp < base || wp >= base + ch->slots * ELEMENT_SIZE || ((wp - base) & 0xf)) {
		if (ch->errors++ < 4) say("vayu-ipa-data: %s event WP %#x outside ring %#x\n", ch->name, wp, base);
		return 0;
	}
	uint32_t target = (wp - base) / ELEMENT_SIZE;
	while (ch->events % ch->slots != target) {
		struct event *e = (struct event *)(ch->event_ring.virt + (ch->events % ch->slots) * ELEMENT_SIZE);
		dma_sync((vm_offset_t)e, sizeof(*e));
		each(ch, e, context);
		ch->events++;
		count++;
		/* mainline gsi_evt_ring_doorbell and vendor gsi_incr_ring_wp: the event doorbell is the
		 * last element handed back, (index - 1) mod count (count - 1 at program time). Writing
		 * the next unused position itself leaves the ring with no free element: the second
		 * command then fails with ERROR_LOG type 3 code 5 (EVT_RING_EMPTY), seen in run f2. */
		gsi_wr(EV_DOORBELL(ch->event_id), (uint32_t)(ch->event_ring.phys +
		    ((ch->events + ch->slots - 1) % ch->slots) * ELEMENT_SIZE));
	}
	return count;
}

static bool
event_slot(const struct channel *ch, const struct event *e, uint32_t *slot)
{
	if (e->xfer < ch->tre_ring.phys || e->xfer >= ch->tre_ring.phys + ch->slots * ELEMENT_SIZE ||
	    ((e->xfer - ch->tre_ring.phys) & 0xf)) return false;
	*slot = (uint32_t)((e->xfer - ch->tre_ring.phys) / ELEMENT_SIZE);
	return true;
}

static bool
event_ok(const struct event *e)
{
	return e->code == GSI_EVT_SUCCESS || e->code == GSI_EVT_EOT || e->code == GSI_EVT_EOB;
}

/* CELL10: producers only capture under ipa_data_lock; IPA-QMI thread prints. */
static uint32_t tx_diag;
#define TX_DIAG_QUEUE 64u
static struct tx_diag_rx { uint64_t completions, frames, data, commands, drops; } tx_diag_rx[2];
static uint64_t tx_diag_enqueues, tx_diag_direct;
static uint32_t tx_diag_events_seen, tx_diag_maps_seen, tx_diag_lost;
static bool tx_diag_dump_seen[2], tx_diag_dump_due[2];
static struct vayu_ipa_safe_dump tx_diag_dumps[2];
struct tx_diag_channel {
	uint32_t next, done, events, slots, event_id;
	uint64_t packets, bytes, errors, dropped, tre_base, event_base;
	bool mmio_valid;
	uint32_t ctx[10]; /* CH 0/4/5/6/7, EV 0/4/5/6/7. */
};
struct tx_diag_record {
	uint8_t kind, channel; /* 0 enqueue, 1 window end, 2 event, 3 MAP. */
	uint64_t at_ms, enqueue, direct;
	uint32_t slot, expected, code, type, chid;
	bool slot_valid;
	uint64_t xfer;
	struct tx_diag_channel channels[3];
	struct tx_diag_rx rx[2];
	uint32_t status, error;
	struct vayu_ipa_map_diag map;
};
static struct tx_diag_record tx_diag_queue[TX_DIAG_QUEUE];
static uint32_t tx_diag_read, tx_diag_write;
static char tx_diag_trace[131072];
static size_t tx_diag_trace_used;
static uint32_t tx_diag_trace_lost;
static LCK_GRP_DECLARE(tx_diag_group, "vayu-ipa-tx-diag");
static LCK_MTX_DECLARE(tx_diag_trace_lock, &tx_diag_group);

static uint64_t
tx_diag_now_ms(void)
{
	uint64_t at, ns;
	clock_get_uptime(&at);
	absolutetime_to_nanoseconds(at, &ns);
	return ns / NSEC_PER_MSEC;
}

static void tx_diag_say(const char *format, ...) __printflike(1, 2);
static void
tx_diag_say(const char *format, ...)
{
	char line[256];
	va_list list;
	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	lck_mtx_lock(&tx_diag_trace_lock);
	size_t n = strlen(line);
	if (n < sizeof(tx_diag_trace) - tx_diag_trace_used) {
		memcpy(tx_diag_trace + tx_diag_trace_used, line, n + 1);
		tx_diag_trace_used += n;
	} else tx_diag_trace_lost++;
	lck_mtx_unlock(&tx_diag_trace_lock);
	say("%s", line);
}

static int
tx_diag_sysctl SYSCTL_HANDLER_ARGS
{
	int error;
	lck_mtx_lock(&tx_diag_trace_lock);
	error = sysctl_handle_string(oidp, tx_diag_trace, sizeof(tx_diag_trace), req);
	lck_mtx_unlock(&tx_diag_trace_lock);
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, vayu_ipa_tx_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, tx_diag_sysctl, "A", "CELL10 sanitized TX/RX diagnostic trace");

/* Only EE0 allocated AP channels; direct reads bypass persist-breadcrumb writes. */
static uint32_t
tx_diag_rd(uint32_t off)
{
	return *(volatile uint32_t *)(gsi_regs + off);
}

static struct tx_diag_record *
tx_diag_push(uint8_t kind)
{
	if (tx_diag_write - tx_diag_read == TX_DIAG_QUEUE) {
		tx_diag_lost++;
		if (kind != 1) return NULL;
		tx_diag_read++; /* Never lose the post-wait snapshot to earlier traffic. */
	}
	struct tx_diag_record *r = &tx_diag_queue[tx_diag_write++ % TX_DIAG_QUEUE];
	memset(r, 0, sizeof(*r));
	r->kind = kind; r->at_ms = tx_diag_now_ms();
	return r;
}

static void
tx_diag_snapshot(bool final, uint32_t slot)
{
	struct tx_diag_record *r = tx_diag_push(final ? 1 : 0);
	bool mmio_on = prepared && !stopping && gsi_regs != 0;
	if (r == NULL) return;
	r->enqueue = tx_diag_enqueues; r->direct = tx_diag_direct; r->slot = slot;
	memcpy(r->rx, tx_diag_rx, sizeof(r->rx));
	for (unsigned i = 0; i < 3; i++) {
		struct channel *ch = i == 0 ? WAN_TX : i == 1 ? LAN_RX : WAN_RX;
		struct tx_diag_channel *s = &r->channels[i];
		s->next = ch->next; s->done = ch->done; s->events = ch->events; s->slots = ch->slots;
		s->event_id = ch->event_id; s->packets = ch->packets; s->bytes = ch->bytes;
		s->errors = ch->errors; s->dropped = ch->dropped;
		s->tre_base = ch->tre_ring.phys; s->event_base = ch->event_ring.phys;
		if (!mmio_on || !ch->started || ch->event_id >= max_event_rings) continue;
		s->mmio_valid = true;
		static const unsigned indices[] = { 0, 4, 5, 6, 7 };
		for (unsigned j = 0; j < 5; j++) {
			s->ctx[j] = tx_diag_rd(CH_CNTXT(ch->id, indices[j]));
			s->ctx[j + 5] = tx_diag_rd(EV_CNTXT(ch->event_id, indices[j]));
		}
	}
	if (mmio_on) { r->status = tx_diag_rd(GSI_STATUS); r->error = tx_diag_rd(GSI_ERROR_LOG); }
}

static void
tx_diag_enqueue(const uint8_t *p, size_t n, uint32_t slot)
{
	tx_diag_enqueues++;
	if (!tx_diag_dump_seen[0]) {
		vayu_ipa_safe_qmap_dump(p, n, &tx_diag_dumps[0]);
		tx_diag_dump_seen[0] = tx_diag_dump_due[0] = true;
	}
	if (tx_diag_enqueues <= 32) tx_diag_snapshot(false, slot);
}

static void
tx_diag_event(struct channel *ch, const struct event *e)
{
	unsigned index = ch == WAN_TX ? 0 : ch == LAN_RX ? 1 : 2;
	if (index != 0) tx_diag_rx[index - 1].completions++;
	if (tx_diag_events_seen++ >= 64) return;
	struct tx_diag_record *r = tx_diag_push(2);
	if (r == NULL) return;
	r->channel = index; r->code = e->code; r->type = e->type; r->chid = e->chid; r->xfer = e->xfer;
	r->slot_valid = event_slot(ch, e, &r->slot);
	r->expected = ch->done % ch->slots;
}

static void
tx_diag_map(const uint8_t *p, size_t n, const struct vayu_qmap_header *header)
{
	if (tx_diag_maps_seen++ >= 16) return;
	struct tx_diag_record *r = tx_diag_push(3);
	if (r == NULL) return;
	r->map = vayu_ipa_map_classify(p, n, header->mux_id, header->next_header);
}

void
vayu_ipa_data_ping_diag(bool final)
{
	if (tx_diag != 1) return;
	lck_mtx_lock(&ipa_data_lock);
	if (final) tx_diag_snapshot(true, ~0u);
	else tx_diag_direct++;
	lck_mtx_unlock(&ipa_data_lock);
}

/* One small automatic copy per record; never print while holding ipa_data_lock. */
void
vayu_ipa_tx_diag_deferred(void)
{
	if (tx_diag != 1) return;
	static const char *const names[] = { "wan-tx", "lan-rx", "wan-rx" };
	for (unsigned quota = 0; quota < 16; quota++) {
		struct tx_diag_record r;
		uint32_t lost;
		lck_mtx_lock(&ipa_data_lock);
		if (tx_diag_read == tx_diag_write) { lck_mtx_unlock(&ipa_data_lock); break; }
		r = tx_diag_queue[tx_diag_read++ % TX_DIAG_QUEUE]; lost = tx_diag_lost;
		lck_mtx_unlock(&ipa_data_lock);
		if (r.kind == 2) {
			tx_diag_say("ipa-txdiag: t=%llu %s event code=%#x type=%#x chid=%u xfer=%#llx slot_valid=%u slot=%u expected=%u\n",
			    (unsigned long long)r.at_ms, names[r.channel], r.code, r.type, r.chid,
			    (unsigned long long)r.xfer, r.slot_valid, r.slot, r.expected);
			continue;
		}
		if (r.kind == 3) {
			tx_diag_say("ipa-txdiag: MAP valid=%u op=%u(%s) flags=%#x cmd_type=%u(%s) request=%u response=%u ack=%u mux=%u txn_wire=%08x\n",
			    r.map.valid, r.map.opcode, r.map.valid ? vayu_ipa_map_name(r.map.opcode) : "unclassified",
			    r.map.flags, r.map.kind, r.map.valid ? vayu_ipa_map_kind(r.map.kind) : "unclassified",
			    r.map.valid && r.map.kind == 0, r.map.valid && r.map.kind != 0,
			    r.map.valid && r.map.kind == 1, r.map.mux, r.map.txn_wire);
			continue;
		}
		tx_diag_say("ipa-txdiag: t=%llu %s enqueue=%llu slot=%u GSI_STATUS=%#x ERROR_LOG=%#x queue_lost=%u\n",
		    (unsigned long long)r.at_ms, r.kind == 1 ? "ping-window-end" : "enqueue",
		    (unsigned long long)r.enqueue, r.slot, r.status, r.error, lost);
		if (r.kind == 1) tx_diag_say("ipa-txdiag: direct-ping enqueue=%llu (distinct from ifnet TX); trace_lost=%u\n",
		    (unsigned long long)r.direct, tx_diag_trace_lost);
		for (unsigned i = 0; i < 3; i++) {
			struct tx_diag_channel *s = &r.channels[i];
			tx_diag_say("ipa-txdiag: %s next=%u done=%u events=%u errors=%llu dropped=%llu packets=%llu bytes=%llu sw_wp=%u sw_rp=%u ev_cons=%u\n",
			    names[i], s->next, s->done, s->events, (unsigned long long)s->errors,
			    (unsigned long long)s->dropped, (unsigned long long)s->packets, (unsigned long long)s->bytes,
			    s->slots ? s->next % s->slots : 0, s->slots ? s->done % s->slots : 0,
			    s->slots ? s->events % s->slots : 0);
			tx_diag_say("ipa-txdiag: %s rings slots=%u TRE=%#llx EVENT=%#llx\n", names[i], s->slots,
			    (unsigned long long)s->tre_base, (unsigned long long)s->event_base);
			tx_diag_say("ipa-txdiag: %s mmio_valid=%u event_id=%u ch_state=%u CH_RP=%08x:%08x CH_WP=%08x:%08x ev_state=%u EV_RP=%08x:%08x EV_WP=%08x:%08x\n",
			    names[i], s->mmio_valid, s->event_id, (s->ctx[0] >> 20) & 15,
			    s->ctx[2], s->ctx[1], s->ctx[4], s->ctx[3], (s->ctx[5] >> 20) & 15,
			    s->ctx[7], s->ctx[6], s->ctx[9], s->ctx[8]);
			if (i != 0) tx_diag_say("ipa-txdiag: %s completions=%llu frames=%llu data_frames=%llu commands=%llu diag_drops=%llu\n",
			    names[i], (unsigned long long)r.rx[i-1].completions, (unsigned long long)r.rx[i-1].frames,
			    (unsigned long long)r.rx[i-1].data, (unsigned long long)r.rx[i-1].commands,
			    (unsigned long long)r.rx[i-1].drops);
		}
	}
	for (unsigned which = 0; which < 2; which++) {
		struct vayu_ipa_safe_dump d;
		lck_mtx_lock(&ipa_data_lock);
		bool due = tx_diag_dump_due[which];
		if (due) { d = tx_diag_dumps[which]; tx_diag_dump_due[which] = false; }
		lck_mtx_unlock(&ipa_data_lock);
		if (!due) continue;
		for (size_t at = 0; at < d.size; at += 16) {
			char hex[64]; size_t used = 0;
			for (size_t i = at; i < d.size && i < at + 16; i++) {
				if (d.visible[i]) used += (size_t)snprintf(hex + used, sizeof(hex) - used, " %02x", d.bytes[i]);
				else used += (size_t)snprintf(hex + used, sizeof(hex) - used, " xx");
			}
			tx_diag_say("ipa-txdiag: first-%s safe[+%02u]:%s (xx=redacted)\n", which ? "WAN_RX-data" : "TX-DMA",
			    (unsigned)at, hex);
		}
	}
}

/* CELL12 captures contain only booleans, lengths and whitelisted counters. */
static uint32_t boundary_diag, boundary_dns;
static struct { bool valid; uint32_t src, dst, generation, probe_generation; } boundary_session;
static uint8_t boundary_dma_copy[2048];
static struct { bool armed; uint64_t first, ip; } idle_rx;
static struct vayu_l3_ref l3_refs[VAYU_L3_COUNT];
static unsigned l3_hits;
static bool l3_active, l3_finished;
struct boundary_record {
	unsigned kind, completion, offset, remaining;
	bool failed;
	uint64_t at_ms;
	struct vayu_probe_tx_check tx;
	struct vayu_probe_qmap_check rx;
	struct vayu_probe_dl_marker marker;
};
static struct boundary_record boundary_queue[64];
static uint32_t boundary_read, boundary_write, boundary_seen, boundary_lost;
static char boundary_trace[131072];
static size_t boundary_trace_used;
static uint32_t boundary_trace_lost;
static LCK_GRP_DECLARE(boundary_group, "vayu-cell-boundary");
static LCK_MTX_DECLARE(boundary_trace_lock, &boundary_group);

void
vayu_cell_boundary_log(const char *format, ...)
{
	char line[256]; va_list list;
	if (boundary_diag != 1) return;
	va_start(list, format); vsnprintf(line, sizeof(line), format, list); va_end(list);
	lck_mtx_lock(&boundary_trace_lock);
	size_t n = strlen(line);
	if (n < sizeof(boundary_trace) - boundary_trace_used) {
		memcpy(boundary_trace + boundary_trace_used, line, n + 1); boundary_trace_used += n;
	} else boundary_trace_lost++;
	lck_mtx_unlock(&boundary_trace_lock);
	say("%s", line);
}
static int
boundary_sysctl SYSCTL_HANDLER_ARGS
{
	int error;
	lck_mtx_lock(&boundary_trace_lock);
	error = sysctl_handle_string(oidp, boundary_trace, sizeof(boundary_trace), req);
	lck_mtx_unlock(&boundary_trace_lock);
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, vayu_cell_boundary_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, boundary_sysctl, "A", "CELL12 boolean packet boundaries and modem counters");

void
vayu_cell_boundary_session(bool up, uint32_t src, uint32_t dns, uint32_t generation)
{
	if (boundary_diag != 1) return;
	lck_mtx_lock(&ipa_data_lock);
	if ((int32_t)(generation - boundary_session.generation) >= 0) {
		if (l3_active && (!up || generation != boundary_session.generation)) {
			l3_active = l3_finished = false;
			l3_hits = 0;
			memset(l3_refs, 0, sizeof(l3_refs));
		}
		boundary_session.generation = generation; boundary_session.src = src;
		boundary_session.dst = boundary_dns == 1 ? dns : 0x08080808u;
		boundary_session.valid = up && src && boundary_session.dst;
	}
	lck_mtx_unlock(&ipa_data_lock);
}
void
vayu_cell_boundary_probe(uint32_t generation)
{
	if (boundary_diag != 1) return;
	lck_mtx_lock(&ipa_data_lock);
	boundary_session.probe_generation = generation;
	lck_mtx_unlock(&ipa_data_lock);
}
static struct boundary_record *
boundary_push(unsigned kind)
{
	if (dl4_ring_mode()) {
		boundary_seen++;
		if (boundary_write - boundary_read >= 64) {
			boundary_read++;
			boundary_lost++;
		}
	} else if (boundary_seen++ >= 256 || boundary_write - boundary_read == 64) {
		boundary_lost++;
		return NULL;
	}
	struct boundary_record *r = &boundary_queue[boundary_write++ % 64];
	memset(r, 0, sizeof(*r)); r->kind = kind; r->at_ms = tx_diag_now_ms();
	return r;
}
static void
boundary_tx(const uint8_t *dma, size_t n)
{
	struct boundary_record *r = boundary_push(0);
	if (!r || n > sizeof(boundary_dma_copy)) return;
	memcpy(boundary_dma_copy, dma, n);
	bool valid = boundary_session.valid && boundary_session.generation == boundary_session.probe_generation;
	r->tx = vayu_probe_check_tx(boundary_dma_copy, n, valid, boundary_session.src, boundary_session.dst, boundary_session.generation);
}
static void
boundary_rx(const uint8_t *p, size_t n, unsigned completion, unsigned offset, bool failed)
{
	struct boundary_record *r = boundary_push(1);
	if (!r) return;
	r->completion = completion; r->offset = offset; r->remaining = (unsigned)n; r->failed = failed;
	r->rx = vayu_probe_qmap_check(p,n);
}
static void
boundary_marker(const uint8_t *p, size_t n, bool next)
{
	if (!p || n < 1 || (p[0] != 7 && p[0] != 8)) return;
	struct boundary_record *r = boundary_push(2);
	if (r) r->marker = vayu_probe_dl_marker(p,n,next);
}
void
vayu_cell_boundary_deferred(void)
{
	if (boundary_diag != 1) return;
	for (unsigned quota = 0; quota < 16; quota++) {
		struct boundary_record r; uint32_t lost;
		lck_mtx_lock(&ipa_data_lock);
		if (boundary_read == boundary_write) { lck_mtx_unlock(&ipa_data_lock); break; }
		r = boundary_queue[boundary_read++ % 64]; lost = boundary_lost;
		lck_mtx_unlock(&ipa_data_lock);
		if (r.kind == 0) {
			struct vayu_probe_tx_check *t = &r.tx;
			vayu_cell_boundary_log("vayu-boundary: TX t=%llu gen=%u ref_valid=%u qmap_ok=%u ip_ok=%u frame_len=%u ip_len=%u ihl=%u l4_len=%u proto=%u type=%u code=%u lost=%u\n",
			    (unsigned long long)r.at_ms,t->generation,t->reference_valid,t->qmap_ok,t->ip_ok,t->frame_len,t->ip_len,t->ihl,t->l4_len,t->proto,t->type,t->code,lost);
			vayu_cell_boundary_log("vayu-boundary: TX ip_csum_ok=%u icmp_checked=%u icmp_csum_ok=%u udp_checked=%u udp_csum_ok=%u src_matches_wds=%u dst_matches_target=%u\n",
			    t->ip_csum_ok,t->icmp_checked,t->icmp_csum_ok,t->udp_checked,t->udp_csum_ok,t->src_matches_wds,t->dst_matches_target);
		} else if (r.kind == 1) {
			vayu_cell_boundary_log("vayu-boundary: RX t=%llu phase=%s completion_len=%u offset=%u remaining=%u reason=%s all_zero=%u header_known=%u lost=%u\n",
			    (unsigned long long)r.at_ms,r.failed?"failure":"before",r.completion,r.offset,r.remaining,vayu_probe_qmap_reason(r.rx.reason),r.rx.all_zero,r.rx.header_known,lost);
			if (r.rx.header_known) vayu_cell_boundary_log("vayu-boundary: MAP_HEADER flags=%#x len=%u pad=%u mux=%u cmd=%u next=%u\n",
			    r.rx.flags,r.rx.length,r.rx.pad,r.rx.mux,(r.rx.flags>>7)&1,(r.rx.flags>>6)&1);
		} else {
			struct vayu_probe_dl_marker *m = &r.marker;
			if (!m->valid) vayu_cell_boundary_log("vayu-boundary: DL_MARKER valid=0 layout=ds-le-common (short/unsupported header)\n");
			else if (m->start) vayu_cell_boundary_log("vayu-boundary: DL_START valid=1 layout=ds-le-common seq=%u bytes=%u pkts=%u flows=%u flow_records_fit=%u\n",m->seq,m->bytes,m->packets,m->flows,m->flows_fit);
			else vayu_cell_boundary_log("vayu-boundary: DL_END valid=1 layout=ds-le-common seq=%u\n",m->seq);
		}
	}
}

struct command_done {
	uint64_t tre;
	bool done;
	uint8_t code;
};
static void
command_event(struct channel *ch, const struct event *e, void *context)
{
	struct command_done *waiting = context;
	if (e->xfer == waiting->tre) {
		waiting->done = true;
		waiting->code = e->code;
	}
	ch->done++;
}

static bool
ipa_command(const char *what, uint8_t opcode, const void *payload, size_t size)
{
	struct channel *ch = COMMAND;
	uint32_t slot = ch->next % ch->slots;
	struct command_done waiting = { .tre = ch->tre_ring.phys + slot * ELEMENT_SIZE };

	if (size > ch->buffer_size || ch->next - ch->done >= ch->slots - 1) return false;
	memcpy((void *)slot_virt(ch, slot), payload, size);
	dma_sync(slot_virt(ch, slot), size);
	tre_fill(ch, ch->next, slot_phys(ch, slot), opcode, TRE_TYPE_COMMAND | TRE_IEOT);
	ch->next++;
	channel_doorbell(ch);
	for (unsigned us = 0; us < 250000 && !waiting.done; us += 100) {
		channel_events(ch, command_event, &waiting);
		if (!waiting.done) {
			poll_quiet();
			delay_for_interval(100, NSEC_PER_USEC);
		}
	}
	poll_end();
	if (!waiting.done || !event_ok(&(struct event){ .code = waiting.code })) {
		say("vayu-ipa-data: immediate command %s (%#x) failed: done %u code %#x state %u\n",
		    what, opcode, waiting.done, waiting.code, channel_state(ch, false));
		gsi_error(what);
		ch->errors++;
		return false;
	}
	say("vayu-ipa-data: immediate command %s completed (code %u)\n", what, waiting.code);
	return true;
}

static struct dma zero_rule, route_image, filter_image, header_image, proc_image;

/*
 * vayu_ipa_ap_wan_route=1: the AP's own WAN route rule and the AP's header table in DDR. Everything
 * here runs before MPSS, inside the same image the ROUTING_INIT commands take.
 */
#define AP_WAN_HDR_BYTES        0x800u          /* apps_hdr_size_ddr (ds-ipa_utils.c, ipa_4_1_mem_part) */
#define AP_WAN_HDR_MUX_BYTES    4u              /* one QMAP v1 header (sys/vayu_cell_qmap.h) */
#define AP_WAN_HDR_MODEM_OFF    56u             /* the modem's slot 4 rule: system 1, hdr_offset 14 -> 14 * 4 */
#define AP_WAN_V4_RT_HASH       0x488u          /* v4_rt_hash_ofst (ds-ipa_utils.c), table index 8 below */
#define AP_WAN_V4_RT_NHASH      0x508u          /* v4_rt_nhash_ofst */
#define AP_WAN_RT_SLOT_OFF      (8u * 8u)       /* v4_apps_rt_index_lo 8, table header width 8 */
#define AP_WAN_RULE_BYTES       16u             /* the rule header and the zero word that ends the list */
#define AP_WAN_RID              0x101u          /* rule_id, 10 bits (ipahal_fltrt_i.h:107) */
#define AP_WAN_DST_EP           11u             /* APPS_WAN_CONS, WAN_RX->endpoint */
/* struct ipa3_0_rt_rule_hw_hdr (ipahal_fltrt_i.h:95-111): en_rule 16, pipe_dest_idx 5 at 16,
 * system 1 at 21, hdr_offset 9 at 22, proc_ctx 1 at 31, priority 10 at 32, retain_hdr 1 at 47,
 * rule_id 10 at 48. en_rule 0 is the unconditional rule: its body is the header alone. */
#define AP_WAN_RULE_WORD        ((uint64_t)(AP_WAN_DST_EP) << 16 | (uint64_t)1 << 21 | \
                                 (uint64_t)AP_WAN_RID << 48)

static uint32_t ap_wan_route, ap_wan_hdr = 1;
static struct dma ap_wan_hdr_image, ap_wan_rule;
static bool ap_wan_hdr_sys_init, ap_wan_slot_written, ap_wan_reasserted;

static bool
ap_wan_active(void)
{
	return ap_wan_route == 1;
}

/* The AP's header table as the hardware reads it: raw header bytes at 4-byte-aligned offsets
 * (ipahal_cp_hdr_to_hw_buff_v3(), reports/r165/reference-cell175/ipahal.c:1188-1192). Offset 0 is
 * what the route rule names; every other entry stays zero, which is the four zero metadata bytes the
 * modem's own slot 4 rule expects at byte 56. */
static bool
ap_wan_images(uint64_t *route)
{
	uint8_t *header, *rule;
	uint64_t word = AP_WAN_RULE_WORD;

	if (!ap_wan_active()) return true;
	if (!pool_take(&ap_wan_hdr_image, AP_WAN_HDR_BYTES, 4096) ||
	    !pool_take(&ap_wan_rule, AP_WAN_RULE_BYTES, 128)) return false;
	header = (uint8_t *)ap_wan_hdr_image.virt;
	if (ap_wan_hdr == 1) {
		header[0] = 0x00;                       /* flags: no padding, no next, no command */
		header[1] = (uint8_t)VAYU_CELL_NET_MUX; /* mux 1, the mux WDS bound */
		header[2] = 0x00;                       /* length: what the endpoint's HDR_LEN decides */
		header[3] = 0x00;
	}
	/* The modem's own slot 4 rule names system header 14, byte 56, and the phone read it as four
	 * zero metadata bytes (QMAP mux 0): that entry stays zero whichever entry 0 carries. */
	memset(header + AP_WAN_HDR_MODEM_OFF, 0, AP_WAN_HDR_MUX_BYTES);
	dma_sync(ap_wan_hdr_image.virt, AP_WAN_HDR_BYTES);
	rule = (uint8_t *)ap_wan_rule.virt;
	memcpy(rule, &word, sizeof(word));
	memset(rule + sizeof(word), 0, AP_WAN_RULE_BYTES - sizeof(word));
	dma_sync(ap_wan_rule.virt, AP_WAN_RULE_BYTES);
	route[8] = ap_wan_rule.phys;                    /* only the AP's own slot */
	return true;
}

/* IPA_HDR_INIT_SYSTEM: one immediate command, payload the table's 64-bit address (ipahal.h:203-208). */
static bool
ap_wan_hdr_setup(void)
{
	struct { uint64_t address; } payload = { .address = ap_wan_hdr_image.phys };

	if (!ap_wan_active()) return true;
	if (vayu_ipa_modem_started()) {
		say("vayu-ipa: [f12b] ap_wan_route=1 refused: MPSS already started, no table or header "
		    "write after that\n");
		return false;
	}
	if (!ipa_command("AP system header table init", IPA_CMD_HDR_SYSTEM, &payload, sizeof(payload)))
		return false;
	ap_wan_hdr_sys_init = true;
	return true;
}

/* The rule the AP's slot 8 points at, read back from SRAM and decoded with the same layout. */
static bool
ap_wan_verify(uint32_t o, vm_offset_t sram)
{
	static const struct { const char *name; uint32_t offset; } slots[] = {
		{ "v4-nhash", AP_WAN_V4_RT_NHASH }, { "v4-hash", AP_WAN_V4_RT_HASH },
	};
	uint64_t rule = sram != 0 ? sram_rd64(sram, o + AP_WAN_V4_RT_NHASH + AP_WAN_RT_SLOT_OFF) : 0;
	bool modem = true;
	unsigned own = 0;

	if (sram == 0) return false;
	for (unsigned i = 0; i < 8; i++) {
		if (sram_rd64(sram, o + AP_WAN_V4_RT_NHASH + 8u * i) != zero_rule.phys) modem = false;
	}
	for (unsigned i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
		uint64_t found = sram_rd64(sram, o + slots[i].offset + AP_WAN_RT_SLOT_OFF);

		if (found == ap_wan_rule.phys) own++;
		else say("vayu-ipa: [f12b] %s slot 8 = %#llx, expected the AP rule %#llx\n", slots[i].name,
		    (unsigned long long)found, (unsigned long long)ap_wan_rule.phys);
	}
	/* What the SRAM really holds, decoded with struct ipa3_0_rt_rule_hw_hdr's bit fields. */
	say("vayu-ipa: [f12b] slot8_v4_nhash=%#llx dst_ep=%u sys=%u hdr_off=%u pctx=%u en_rule=%#x "
	    "rid=%#x own_slots=%u of %u modem_slots_0_7_intact=%u\n", (unsigned long long)rule,
	    (unsigned)((rule >> 16) & 31u), (unsigned)((rule >> 21) & 1u),
	    (unsigned)((rule >> 22) & 511u), (unsigned)((rule >> 31) & 1u), (unsigned)(rule & 0xffffu),
	    (unsigned)((rule >> 48) & 1023u), own, (unsigned)(sizeof(slots) / sizeof(slots[0])),
	    modem);
	return own == sizeof(slots) / sizeof(slots[0]) && modem;
}

/* vayu_ipa_dl_ex37=1 asks the modem for a filter rule that routes into this slot: without the slot
 * itself the request would install a rule whose route index leads nowhere. Read by vayu_ipa_qmi.c. */
bool
vayu_ipa_ap_wan_route_active(void)
{
	return ap_wan_active() && ap_wan_hdr_sys_init && (ap_wan_slot_written || ap_wan_reasserted);
}

/* Called after the fix3/fix5 layers: both write slot 8 with system 0, and this flag's rule has to
 * be the one left behind. Same DMA_SHARED_MEM command they use, one 8-byte word. */
static bool
ap_wan_reassert(void)
{
	static const struct { const char *name; uint32_t offset; } slots[] = {
		{ "v4 non-hash", AP_WAN_V4_RT_NHASH }, { "v4 hash", AP_WAN_V4_RT_HASH },
	};
	struct dma word[2];
	uint64_t address = ap_wan_rule.phys;
	uint32_t o = vayu_ipa_restricted_bytes();
	vm_offset_t sram;
	bool ok = true;
	unsigned read_back = 0;

	if (!ap_wan_active() || !ap_wan_hdr_sys_init) return false;
	if (vayu_ipa_modem_started()) {
		say("vayu-ipa: [f12b] the route slot is left as it is: MPSS started\n");
		return false;
	}
	if (!pool_take(&word[0], 8, 128) || !pool_take(&word[1], 8, 128)) return false;
	for (unsigned i = 0; i < 2; i++) memcpy((void *)word[i].virt, &address, sizeof(address));
	for (unsigned i = 0; i < 2; i++) {
		struct { uint64_t flags, source; } payload = {
			.flags = 8ULL << 16 | (uint64_t)(o + slots[i].offset + AP_WAN_RT_SLOT_OFF) << 32,
			.source = word[i].phys,
		};

		dma_sync(word[i].virt, 8);
		if (!ipa_command(slots[i].name, IPA_CMD_DMA_SHARED, &payload, sizeof(payload))) ok = false;
	}
	ipa_wr(IPA_HASH_FLUSH, 0x1111);                  /* the word the table init uses */
	sram = ml_io_map_unmappable(vayu_ipa_sram_base(), IPA_SRAM_SIZE, VM_WIMG_IO);
	if (sram != 0) {
		for (unsigned i = 0; i < 2; i++)
			if (sram_rd64(sram, o + slots[i].offset + AP_WAN_RT_SLOT_OFF) == address) read_back++;
	}
	ap_wan_reasserted = read_back == 2;
	return ok && ap_wan_reasserted;
}


static struct dma q6_zero;
static uint32_t q6_smem;

static bool
table_images(void)
{
	uint64_t *route, *filter;
	uint32_t restricted = vayu_ipa_restricted_bytes();

	if (!pool_take(&zero_rule, 8, 128) || !pool_take(&route_image, 15 * 8, 128) ||
	    !pool_take(&filter_image, 9 * 8, 128) || !pool_take(&header_image, 0x140, 128) ||
	    !pool_take(&proc_image, 0x400, 128)) return false;
	route = (uint64_t *)route_image.virt;
	filter = (uint64_t *)filter_image.virt;
	for (unsigned i = 0; i < 15; i++) route[i] = zero_rule.phys;
	filter[0] = 0x3cfULL << 1;                /* vayu EP 0,1,2,3,6,7,8,9: eight filters */
	for (unsigned i = 1; i <= 8; i++) filter[i] = zero_rule.phys;
	/* vayu_ipa_ap_wan_route=1: the AP's header table in DDR and the AP's own slot 8. Only the
	 * AP's slot changes; slots 0..7 (modem) and 9..14 stay the empty rule. */
	if (!ap_wan_images(route)) return false;
	for (unsigned i = 0; i < 5; i++) {
		struct dma *images[] = { &zero_rule, &route_image, &filter_image, &header_image, &proc_image };
		dma_sync(images[i]->virt, i == 0 ? 8 : i == 1 ? 15 * 8 : i == 2 ? 9 * 8 : i == 3 ? 0x140 : 0x400);
	}
	say("vayu-ipa-data: table images: zero rule %#llx, filter bitmap %#llx, restricted %#x\n",
	    (unsigned long long)zero_rule.phys, (unsigned long long)filter[0], restricted);
	if (q6_smem == 1) {
		if (!pool_take(&q6_zero, 0x100c, 128)) return false;
		dma_sync(q6_zero.virt, 0x100c);
	}
	return true;
}

static bool
table_init(const char *what, uint8_t opcode, bool filter, uint32_t hash_off, uint32_t nhash_off)
{
	struct { uint64_t hash, flags, nhash; } payload;
	struct dma *image = filter ? &filter_image : &route_image;
	uint32_t size = filter ? 9 * 8 : 15 * 8;
	uint32_t o = vayu_ipa_restricted_bytes();

	payload.hash = image->phys;
	payload.nhash = image->phys;
	payload.flags = (uint64_t)size | (uint64_t)(o + hash_off) << 12 |
	    (uint64_t)size << 28 | (uint64_t)(o + nhash_off) << 40;
	return ipa_command(what, opcode, &payload, sizeof(payload));
}

static bool
tables_setup(void)
{
	uint32_t o = vayu_ipa_restricted_bytes();
	struct { uint64_t source, flags; } header = {
		.source = header_image.phys,
		.flags = 0x140 | (uint64_t)(o + 0x688) << 12,
	};
	struct { uint64_t flags, source; } proc = {
		.flags = (uint64_t)0x400 << 16 | (uint64_t)(o + 0x7d0) << 32,
		.source = proc_image.phys,
	};

	if (!ipa_command("header table init", IPA_CMD_HDR_LOCAL, &header, sizeof(header)) ||
	    !ipa_command("header processing contexts", IPA_CMD_DMA_SHARED, &proc, sizeof(proc)) ||
	    !table_init("IPv4 route table init", IPA_CMD_V4_ROUTE, false, 0x488, 0x508) ||
	    !table_init("IPv6 route table init", IPA_CMD_V6_ROUTE, false, 0x588, 0x608) ||
	    !table_init("IPv4 filter table init", IPA_CMD_V4_FILTER, true, 0x288, 0x308) ||
	    !table_init("IPv6 filter table init", IPA_CMD_V6_FILTER, true, 0x388, 0x408)) return false;
	if (!ap_wan_hdr_setup()) return false;
	ipa_wr(IPA_LOCAL_PROC_BASE, o + 0x7d0);
	ipa_wr(IPA_HASH_FLUSH, 0x1111);
	return true;
}

static bool
tables_verify(void)
{
	/* The readback window must be the same SRAM the immediate commands targeted:
	 * vayu_ipa_sram=1 moves it to 0x1e47000 (+restricted) for IPA 4.1. */
	uint32_t base = vayu_ipa_sram_base();
	vm_offset_t sram = ml_io_map_unmappable(base, IPA_SRAM_SIZE, VM_WIMG_IO);
	uint32_t o = vayu_ipa_restricted_bytes();
	bool ok = sram != 0;

	if (!ok) {
		say("vayu-ipa-data: SRAM readback window %#x did not map\n", base);
		return false;
	}
#define EXPECT64(off, value) do { \
	uint64_t got = sram_rd64(sram, (off)); \
	if (got != (uint64_t)(value)) { \
		say("vayu-ipa-data: SRAM %#x = %#llx, expected %#llx\n", (off), \
		    (unsigned long long)got, (unsigned long long)(uint64_t)(value)); \
		ok = false; \
	} \
} while (0)
	EXPECT64(o + 0x488, zero_rule.phys);
	EXPECT64(o + 0x508, zero_rule.phys);
	EXPECT64(o + 0x288, 0x3cfULL << 1);
	EXPECT64(o + 0x290, zero_rule.phys);
	EXPECT64(o + 0x308, 0x3cfULL << 1);
	EXPECT64(o + 0x310, zero_rule.phys);
	EXPECT64(o + 0x688, 0);
	EXPECT64(o + 0x7d0, 0);
	if (ap_wan_active()) {
		EXPECT64(o + AP_WAN_V4_RT_NHASH + AP_WAN_RT_SLOT_OFF, ap_wan_rule.phys);
		ap_wan_slot_written = ap_wan_verify(o, sram);
		if (!ap_wan_slot_written) ok = false;
	}
#undef EXPECT64
	if (ok) say("vayu-ipa-data: SRAM route/filter/header/proc table readback PASSED\n");
	return ok;
}

static bool
q6_smem_setup(void)
{
	static const struct { uint32_t offset, size; } regions[] = {
		{ 0x13f0, 0x100c }, { 0x688, 0x140 }, { 0x7d0, 0x200 },
	};
	uint32_t o = vayu_ipa_restricted_bytes();
	vm_offset_t sram;

	if (q6_smem != 1) return true;
	if (vayu_ipa_modem_started() || o > IPA_SRAM_SIZE - 0x23fc || q6_zero.phys == 0) {
		say("vayu-ipa-data: Q6 SMEM refused: MPSS started, SRAM bounds or no zero buffer\n");
		return false;
	}
	sram = ml_io_map_unmappable(vayu_ipa_sram_base(), IPA_SRAM_SIZE, VM_WIMG_IO);
	if (!sram) return false;
	for (unsigned i = 0; i < sizeof(regions) / sizeof(regions[0]); i++) {
		struct { uint64_t flags, source; } payload = {
			.flags = (uint64_t)regions[i].size << 16 | (uint64_t)(o + regions[i].offset) << 32,
			.source = q6_zero.phys,
		};

		if (!ipa_command("Q6 SMEM zero", IPA_CMD_DMA_SHARED, &payload, sizeof(payload))) return false;
		for (uint32_t at = 0; at < regions[i].size; at += 4) {
			if (*(volatile uint32_t *)(sram + o + regions[i].offset + at) != 0) {
				say("vayu-ipa-data: Q6 SMEM zero readback FAILED at %#x\n", o + regions[i].offset + at);
				return false;
			}
		}
		say("vayu-ipa-data: Q6 SMEM zero/readback OK offset %#x size %#x\n",
		    o + regions[i].offset, regions[i].size);
	}
	say("vayu-ipa-data: Q6 SMEM READY (vayu_ipa_q6_smem=1, three DMA_SHARED_MEM commands before MPSS)\n");
	return true;
}

static void
transmit_event(struct channel *ch, const struct event *e, void *context __unused)
{
	uint32_t slot;
	if (tx_diag == 1) tx_diag_event(ch, e);
	if (!event_slot(ch, e, &slot)) {
		ch->errors++;
		return;
	}
	if (slot != ch->done % ch->slots || !event_ok(e)) ch->errors++;
	ch->done++;
}

static uint32_t flt_diag;
static bool flt_diag_map_attempted, flt_diag_have_prev;
static vm_offset_t flt_diag_sram;
static uint64_t flt_diag_started, flt_diag_next, flt_diag_lan_next;
static unsigned flt_diag_lan_samples;
static const uint32_t flt_diag_offsets[] = { 0x288, 0x308, 0x388, 0x408, 0x488, 0x508, 0x588, 0x608 };
static const char *const flt_diag_names[] = { "v4_flt_h", "v4_flt_nh", "v6_flt_h", "v6_flt_nh", "v4_rt_h", "v4_rt_nh", "v6_rt_h", "v6_rt_nh" };
static struct flt_diag_snapshot {
	uint32_t route, ep[6];
	uint64_t tables[8][15];
} flt_diag_prev, flt_diag_current;

static uint64_t
flt_diag_now_ms(void)
{
	uint64_t now, ns;
	clock_get_uptime(&now);
	absolutetime_to_nanoseconds(now, &ns);
	return ns / NSEC_PER_MSEC;
}

void
vayu_ipa_flt_diag_poll(void)
{
	uint64_t now;
	uint32_t o, route;
	static const uint32_t ep_regs[] = { ENDP_HDR(2), ENDP_HDR_EXT(2), ENDP_METADATA_MASK(2), ENDP_MODE(2), ENDP_AGGR(2), ENDP_STATUS(2) };

	if (flt_diag != 1 || !prepared || !ipa_regs) return;
	now = flt_diag_now_ms();
	if (!flt_diag_started) flt_diag_started = now;
	if (now - flt_diag_started >= 300000 || now < flt_diag_next) return;
	flt_diag_next = now + 2000;
	o = vayu_ipa_restricted_bytes();
	/* Never use the legacy SRAM window or touch restricted/modem/statistics. */
	if (vayu_ipa_sram_base() != 0x1e47000 || (o & 7) || o > IPA_SRAM_SIZE - 0x680) return;
	if (!flt_diag_map_attempted) {
		flt_diag_map_attempted = true;
		flt_diag_sram = ml_io_map_unmappable(vayu_ipa_sram_base(), IPA_SRAM_SIZE, VM_WIMG_IO);
		if (!flt_diag_sram) say("vayu-ipa-diag: SRAM SKIP map failed\n");
	}
	if (!flt_diag_sram) return;
	memset(&flt_diag_current, 0, sizeof(flt_diag_current));
	/* Direct aligned Device reads: diagnostic reads never emit persist writes. */
	flt_diag_current.route = *(volatile uint32_t *)(ipa_regs + 0x48);
	for (unsigned i = 0; i < 6; i++) flt_diag_current.ep[i] = *(volatile uint32_t *)(ipa_regs + ep_regs[i]);
	for (unsigned t = 0; t < 8; t++) {
		for (unsigned i = 0; i < (t < 4 ? 9u : 15u); i++) {
			uint32_t at = o + flt_diag_offsets[t] + 8 * i;
			uint32_t low = *(volatile uint32_t *)(flt_diag_sram + at);
			uint32_t high = *(volatile uint32_t *)(flt_diag_sram + at + 4);
			flt_diag_current.tables[t][i] = low | (uint64_t)high << 32;
		}
	}
	if (flt_diag_have_prev && !memcmp(&flt_diag_current, &flt_diag_prev, sizeof(flt_diag_prev))) return;
	route = flt_diag_current.route;
	say("vayu-ipa-diag: [t+%llus] %s IPA_ROUTE=%#x dis=%u def_pipe=%u frag_pipe=%u hdr_tbl=%u hdr_ofst=%u retain=%u\n",
	    (unsigned long long)((now - flt_diag_started) / 1000), flt_diag_have_prev ? "changed" : "baseline",
	    route, route & 1, (route >> 1) & 31, (route >> 17) & 31, (route >> 6) & 1,
	    (route >> 7) & 1023, (route >> 24) & 1);
	say("vayu-ipa-diag: EP2 hdr=%#x ext=%#x mmsk=%#x mode=%#x aggr=%#x st=%#x\n",
	    flt_diag_current.ep[0], flt_diag_current.ep[1], flt_diag_current.ep[2],
	    flt_diag_current.ep[3], flt_diag_current.ep[4], flt_diag_current.ep[5]);
	for (unsigned t = 0; t < 8; t++) {
		unsigned changed = 0;
		if (t < 4) say("vayu-ipa-diag: sram %s bm=%#llx EP2=[3]\n", flt_diag_names[t],
		    (unsigned long long)flt_diag_current.tables[t][0]);
		for (unsigned i = t < 4 ? 1 : 0; i < (t < 4 ? 9u : 15u); i++) {
			uint64_t value = flt_diag_current.tables[t][i];
			if (value == zero_rule.phys || !value) continue;
			changed++;
			say("vayu-ipa-diag: sram %s %s[%u]=%#llx%s\n", flt_diag_names[t],
			    t < 4 ? "flt" : i < 8 ? "mod" : "ap", i, (unsigned long long)value,
			    t < 4 && i == 3 ? "(EP2)" : "");
		}
		if (!changed) say("vayu-ipa-diag: sram %s %s: none (zero_rule=%#llx)\n",
		    flt_diag_names[t], t < 4 ? "flt" : "mod[0..7]/ap[8..14]", (unsigned long long)zero_rule.phys);
	}
	flt_diag_prev = flt_diag_current;
	flt_diag_have_prev = true;
}

#include <sys/vayu_ipa_dl_rules.h>
#include "vayu_ipa_dl_observe.inc"

/* Inspect only header lengths/version/protocol and ICMP type, never addresses. */
static void
flt_diag_packet(const uint8_t *p, size_t len, unsigned *off, unsigned *ip, unsigned *proto, int *icmp)
{
	*off = *ip = *proto = 0; *icmp = -1;
	for (unsigned at = 0; at <= 4; at += 4) {
		if (len <= at) continue;
		unsigned ver = p[at] >> 4;
		size_t n = len - at, hdr;
		const uint8_t *q = p + at;
		if (ver == 4 && n >= 20) {
			hdr = (q[0] & 15u) * 4;
			unsigned total = (unsigned)q[2] << 8 | q[3];
			if (hdr < 20 || hdr > n || total < hdr || total > n) continue;
			*proto = q[9];
			if (*proto == 1 && total > hdr && !(q[6] & 31) && !q[7]) *icmp = q[hdr];
		} else if (ver == 6 && n >= 40) {
			unsigned payload = (unsigned)q[4] << 8 | q[5];
			if (payload > n - 40) continue;
			*proto = q[6];
			if (*proto == 58 && payload) *icmp = q[40];
		} else continue;
		*off = at; *ip = ver;
		return;
	}
}

static void
flt_diag_lan(const struct channel *ch, const uint8_t *packet, size_t len)
{
	unsigned off, ip, proto;
	int icmp;
	uint64_t now;
	if (flt_diag != 1) return;
	now = flt_diag_now_ms();
	if (now >= flt_diag_lan_next) {
		flt_diag_lan_next = now + 5000;
		flt_diag_lan_samples = 0;
	}
	if (flt_diag_lan_samples++ >= 4) return;
	flt_diag_packet(packet, len, &off, &ip, &proto, &icmp);
	say("vayu-ipa-diag: lan-rx pkts=%llu bytes=%llu sample: len=%zu off=%u ip=%u proto=%u icmp=%d\n",
	    (unsigned long long)ch->packets, (unsigned long long)ch->bytes, len, off, ip, proto, icmp);
}

#include "vayu_ipa_status.inc"
#include "vayu_ipa_dl_fix3.inc"
#include "vayu_ipa_dl_fix4.inc"

static bool
dl4_ring_mode(void)
{
	return vayu_ipa_dl_fix4_active() || probe_dl4_ring == 1;
}

/*
 * Under vayu_ipa_dl_fix4=1 or vayu_cell_probe_dl4=1, keep status_push() (vayu_ipa_status.inc:45)
 * operating as a bounded 128-slot ring instead of hard-stopping after 128 records per boot.
 * Caller holds ipa_data_lock.
 */
static void
status_ring_prepare_locked(uint32_t reserve)
{
	if (!dl4_ring_mode()) return;
	if (status_seen != 0) {
		status_seen_total += status_seen;
		status_seen = 0;
	}
	if (reserve > 128u) reserve = 128u;
	while (status_write - status_read > 128u - reserve) {
		status_read++;
		status_lost++;
	}
}

/*
 * Fold status_seen periodically on the IPA deferred thread, and if neither ep11_status nor
 * ep2_status_modem is enabled (so vayu_ipa_status_deferred() returns early), drain any L3/TX
 * probe records (kinds 4 and 5) queued under dl4_ring_mode().
 */
static void
dl4_status_ring_drain(void)
{
	if (!dl4_ring_mode()) return;
	lck_mtx_lock(&ipa_data_lock);
	if (status_seen != 0) {
		status_seen_total += status_seen;
		status_seen = 0;
	}
	lck_mtx_unlock(&ipa_data_lock);
	if (ep11_status == 1 || ep2_status_modem == 1) return;
	for (unsigned quota = 0; quota < 16; quota++) {
		struct status_record r;
		lck_mtx_lock(&ipa_data_lock);
		if (status_read == status_write) {
			lck_mtx_unlock(&ipa_data_lock);
			break;
		}
		r = status_queue[status_read++ % 128];
		lck_mtx_unlock(&ipa_data_lock);
		if (r.kind == 4) {
			status_log("ipa-status: [cell177] L3 kind=%u t=%llu hit=%u ip_csum=%u l4_csum=%u "
			    "type=%u code=%u quoted_probe=%u tcp_flags=%#x port_match=%u ack_match=%u\n",
			    r.phase, (unsigned long long)r.ms, r.l3.hit, r.l3.ip_checksum, r.l3.l4_checksum,
			    r.l3.type, r.l3.code, r.l3.quoted, r.l3.flags, r.l3.port_match, r.l3.ack_match);
		} else if (r.kind == 5) {
			vayu_cell_boundary_log("vayu-boundary: [cell177] TX kind=%u t=%llu len=%u ttl=%u "
			    "ip_csum=%u l4_csum=%u\n", r.phase, (unsigned long long)r.ms, r.length,
			    r.ip_version, r.ip_checksum, r.icmp_checksum);
		}
	}
}

/*
 * vayu_cell_probe_dl4=1: the probe runs on the cell ping thread and every line of it is said from
 * that thread, so a probe that never leaves a step leaves a log that simply ends -- which is what
 * the dl3 run did. This check runs on the IPA deferred thread instead: if the published step has
 * not moved for longer than the step itself can take, the step, its age and the state that would
 * make a transmit be refused (or stop the RX poller) are said from here. Bounded: one line every
 * two seconds, at most eight per stall, plus one line when the probe moves again.
 */
void
vayu_cell_probe_dl4_check(void)
{
	static const char *const phases[] = { "idle", "build", "transmit", "wait", "finish" };
	static uint64_t reported;
	static uint32_t stalled_step = ~0u, stalled_phase = ~0u, stalled_lines;
	struct vayu_cell_probe_dl4_state probe;
	uint64_t now, age, limit;
	uint32_t reg = 0;

	dl4_status_ring_drain();
	if (!vayu_cell_probe_dl4_state(&probe) || !probe.armed) {
		if (stalled_lines) {
			stalled_lines = 0;
			vayu_cell_boundary_log("vayu-boundary: [cell177] dl4 probe done; stall report "
			    "cleared\n");
		}
		return;
	}
	now = tx_diag_now_ms();
	age = now >= probe.since_ms ? now - probe.since_ms : 0;
	/* The finish step waits five seconds for downlink and then asks WDS for its counters. */
	limit = probe.phase == VAYU_DL4_FINISH ? (uint64_t)probe.interval_ms * 12 :
	    (uint64_t)probe.interval_ms * 4 + 2000;
	if (age < limit) {
		if (stalled_lines) {
			stalled_lines = 0;
			vayu_cell_boundary_log("vayu-boundary: [cell177] dl4 moved on: step=%u phase=%s "
			    "after %llu ms\n", probe.step,
			    probe.phase < 5 ? phases[probe.phase] : "?", (unsigned long long)age);
		}
		return;
	}
	if (reported != 0 && now - reported < 2000) return;
	if (stalled_lines >= 8 && probe.step == stalled_step && probe.phase == stalled_phase) return;
	reported = now;
	stalled_step = probe.step;
	stalled_phase = probe.phase;
	stalled_lines++;
	if (ipa_regs != 0) reg = *(volatile uint32_t *)(ipa_regs + ENDP_STATUS(WAN_RX->endpoint));
	vayu_cell_boundary_log("vayu-boundary: [cell177] dl4 STALL step=%u phase=%s age_ms=%llu "
	    "limit_ms=%llu sent=%#x refused=%#x built=%#x accepted=%u\n", probe.step,
	    probe.phase < 5 ? phases[probe.phase] : "?", (unsigned long long)age,
	    (unsigned long long)limit, probe.sent_mask, probe.refused_mask, probe.built,
	    probe.accepted);
	vayu_cell_boundary_log("vayu-boundary: [cell177] dl4 state ready=%u prepared=%u poll=%u "
	    "filter_failed=%u poisoned=%u session=%u ref_matches=%u status_seen=%u status_lost=%u "
	    "boundary_seen=%u boundary_lost=%u l3_active=%u hits=%#x EP%u STATUS=%#x endp=%u\n",
	    ready, prepared, thread_running, filter_failed, status_stream.poisoned,
	    boundary_session.valid,
	    boundary_session.generation == boundary_session.probe_generation,
	    (unsigned)(status_seen_total + status_seen),
	    status_lost, boundary_seen, boundary_lost, l3_active, l3_hits, WAN_RX->endpoint, reg,
	    (reg >> 1) & 31u);
}

static void
receive_event(struct channel *ch, const struct event *e, void *context __unused)
{
	uint32_t slot;
	unsigned diag_rx = ch == LAN_RX ? 0 : 1;
	if (tx_diag == 1) tx_diag_event(ch, e);
	if (!event_slot(ch, e, &slot)) {
		if (ch == WAN_RX && ep11_status == 1 && !vayu_ipa_dl_fix4_active()) status_bad_event_locked();
		ch->errors++;
		if (tx_diag == 1) tx_diag_rx[diag_rx].drops++;
		ch->done++;                            /* one bad event must not pin the ring forever */
		return;
	}
	if (slot != ch->done % ch->slots || !event_ok(e)) {
		ch->errors++;
		if (ch == WAN_RX && ep11_status == 1 && !vayu_ipa_dl_fix4_active()) status_bad_event_locked();
	}
	ch->done++;
	uint32_t length = e->len > ch->buffer_size ? ch->buffer_size : e->len;
	const uint8_t *buffer = (const uint8_t *)slot_virt(ch, slot);
	dma_sync((vm_offset_t)buffer, length);
	ch->bytes += length;
	if (dl_observe == 1) {
		struct dl_rx_counts *r = &dl_rx[diag_rx];
		r->completions++; r->bytes += length; r->last_length = e->len;
		if (e->len > r->max_length) r->max_length = e->len;
		if (!ch->qmap) r->raw++;
	}
	if (trace) say("vayu-ipa-data: %s slot %u: %u bytes code %u\n", ch->name, slot, length, e->code);
	if (ch->qmap) {
		if (ch == WAN_RX) status_ring_prepare_locked(32u);
		if (vayu_ipa_dl_fix4_active() && ch == WAN_RX) {
			/* fix4 owns EP11's buffers: it takes the 32-byte status record only while
			 * ENDP_STATUS says the hardware writes one, and never poisons status_stream
			 * when vayu_ipa_ep11_status=1 is also present on the base cmdline. */
			if (idle_rx.armed && !idle_rx.first) idle_rx.first = flt_diag_now_ms();
			dl_fix4_receive(ch, buffer, length);
		} else if (vayu_ipa_dl_fix3_active() && ch == WAN_RX) {
			if (idle_rx.armed && !idle_rx.first) idle_rx.first = flt_diag_now_ms();
			dl_fix3_receive(ch, buffer, length);
		} else if (ch == WAN_RX && ep11_status == 1) {
			if (idle_rx.armed && !idle_rx.first) idle_rx.first = flt_diag_now_ms();
			if (e->len > ch->buffer_size) status_bad_event_locked();
			status_receive_locked(ch, buffer, length, e->len);
		} else {
			receive_qmap(ch, buffer, length, e->len);
		}
	} else {
		ch->packets++;                            /* LAN exceptions are deliberately dropped. */
		if (tx_diag == 1) {
			tx_diag_rx[diag_rx].frames++;
			tx_diag_rx[diag_rx].data++;
			tx_diag_rx[diag_rx].drops++;
		}
		if (flt_diag == 1) flt_diag_lan(ch, buffer, length);
	}
	receive_post(ch);
	channel_doorbell(ch);
}

static void
idle_sample_locked(struct vayu_cell_idle_sample *sample)
{
	*sample = (struct vayu_cell_idle_sample){
		.t = flt_diag_now_ms(), .tx = WAN_TX->packets, .completions = status_completions,
		.records = status_records, .ip = idle_rx.ip, .first = idle_rx.first,
		.errors = status_errors + status_lost,
	};
}

void
vayu_ipa_data_idle_sample(struct vayu_cell_idle_sample *sample, bool finish)
{
	lck_mtx_lock(&ipa_data_lock);
	idle_sample_locked(sample);
	if (finish) idle_rx.armed = false;
	lck_mtx_unlock(&ipa_data_lock);
}

/*
 * Why the last L3 frame did not leave, for the probes that ask: ipa_transmit has six exits and
 * none of them said which one it took, so a probe that only printed "refused" could not tell a
 * closed data gate from a full ring from a session that moved to the next generation. Written
 * only when the caller passed a reference, i.e. only for the probes; a plain transmit and its
 * return value are unchanged.
 */
static uint32_t l3_refuse = VAYU_L3_TX_OK;

static void
l3_refuse_note(const struct vayu_l3_ref *l3, uint32_t reason)
{
	if (l3 != NULL) l3_refuse = reason;
}

uint32_t
vayu_ipa_data_l3_refuse(void)
{
	return l3_refuse;
}

const char *
vayu_ipa_data_l3_refuse_name(uint32_t reason)
{
	static const char *const names[] = {
		"ok", "not-ready", "buffer", "ring-full", "no-status", "poisoned", "no-session",
		"generation", "reference", "qmap",
	};

	return reason < sizeof(names) / sizeof(names[0]) ? names[reason] : "unknown";
}

static bool
ipa_transmit(uint8_t mux, const void *packet, size_t length, struct vayu_cell_idle_sample *idle,
    unsigned kind, const struct vayu_l3_ref *l3)
{
	struct channel *ch = WAN_TX;
	struct vayu_qmap_header header = { .mux_id = mux };
	uint32_t slot, pad;
	uint8_t *buffer;
	bool accepted = false;

	if (!ready || packet == NULL || length == 0 || length > 1500) {
		l3_refuse_note(l3, VAYU_L3_TX_NOT_READY);
		return false;
	}
	pad = tx_nopad != 0 ? 0u : ((4u - ((uint32_t)length & 3u)) & 3u);
	header.pad_len = (uint8_t)pad;
	header.length = (uint16_t)(length + pad);
	if (length + pad + VAYU_QMAP_HEADER_LEN > ch->buffer_size) {
		l3_refuse_note(l3, VAYU_L3_TX_BUFFER);
		return false;
	}
	lck_mtx_lock(&ipa_data_lock);
	channel_events(ch, transmit_event, NULL);
	if (!ready || ch->next - ch->done >= ch->slots - 1) {
		ch->dropped++;
		l3_refuse_note(l3, ready ? VAYU_L3_TX_RING_FULL : VAYU_L3_TX_NOT_READY);
		goto out;
	}
	if (idle || l3) {
		if (ep11_status != 1 && !vayu_ipa_dl_fix3_active()) {
			l3_refuse_note(l3, VAYU_L3_TX_NO_STATUS);
			goto out;
		}
		if (!vayu_ipa_dl_fix4_active() && status_stream.poisoned) {
			l3_refuse_note(l3, VAYU_L3_TX_POISONED);
			goto out;
		}
		if (!boundary_session.valid) {
			l3_refuse_note(l3, VAYU_L3_TX_NO_SESSION);
			goto out;
		}
		if (boundary_session.generation != boundary_session.probe_generation) {
			l3_refuse_note(l3, VAYU_L3_TX_GENERATION);
			goto out;
		}
	}
	if (l3 && (l3->generation != boundary_session.generation || l3->src != boundary_session.src)) {
		l3_refuse_note(l3, VAYU_L3_TX_REFERENCE);
		goto out;
	}
	slot = ch->next % ch->slots;
	buffer = (uint8_t *)slot_virt(ch, slot);
	if (!vayu_qmap_header_encode(buffer, &header)) {
		l3_refuse_note(l3, VAYU_L3_TX_QMAP);
		goto out;
	}
	memcpy(buffer + VAYU_QMAP_HEADER_LEN, packet, length);
	memset(buffer + VAYU_QMAP_HEADER_LEN + length, 0, pad);
	dma_sync((vm_offset_t)buffer, VAYU_QMAP_HEADER_LEN + length + pad);
	if (!l3 && boundary_diag == 1) boundary_tx(buffer,VAYU_QMAP_HEADER_LEN + length + pad);
	if (idle) {
		idle_rx.first = 0;
		idle_rx.armed = true;
		idle_sample_locked(idle);
	}
	if (l3) {
		status_ring_prepare_locked(1u);
		struct status_record *r = status_push(5);
		const uint8_t *ip = buffer + VAYU_QMAP_HEADER_LEN;
		if (r) {
			r->phase = kind;
			r->length = (unsigned)length;
			r->ip_checksum = vayu_probe_sum(ip, 20, 0) == 0xffff;
			r->icmp_checksum = vayu_probe_sum(ip + 20, length - 20,
			    kind == VAYU_L3_TCP ? vayu_l3_tcp_seed(ip, length - 20) :
			    kind == VAYU_L3_DNS ? vayu_probe_udp_seed(ip, length - 20) : 0) == 0xffff;
			r->ip_version = ip[8];
		}
		l3_refs[kind] = *l3;
		l3_refs[kind].sent = true;
		l3_active = true;
		l3_refuse_note(l3, VAYU_L3_TX_OK);
	}
	tre_fill(ch, ch->next, slot_phys(ch, slot), (uint16_t)(VAYU_QMAP_HEADER_LEN + length + pad),
	    TRE_TYPE_XFER | TRE_IEOT | TRE_BEI);
	ch->next++;
	channel_doorbell(ch);
	ch->packets++;
	ch->bytes += length;
	first_packet("sent", ch->name, (uint32_t)length);
	if (tx_diag == 1) tx_diag_enqueue(buffer, VAYU_QMAP_HEADER_LEN + length + pad, slot);
	accepted = true;
out:
	lck_mtx_unlock(&ipa_data_lock);
	return accepted;
}

extern bool vayu_cpufreq_display_is_off(void);
static volatile uint32_t ipa_tx_seq;
static int32_t ipa_idle_ms_arg = -1;

bool
vayu_ipa_data_transmit(uint8_t mux, const void *packet, size_t length)
{
	__atomic_add_fetch(&ipa_tx_seq, 1, __ATOMIC_RELEASE);
	return ipa_transmit(mux, packet, length, NULL, 0, NULL);
}

bool
vayu_ipa_data_idle_transmit(const void *packet, size_t length, struct vayu_cell_idle_sample *sample)
{
	return ipa_transmit(VAYU_CELL_NET_MUX, packet, length, sample, 0, NULL);
}

bool
vayu_ipa_data_l3_transmit(const void *packet, size_t length, unsigned kind, const struct vayu_l3_ref *ref)
{
	if (kind >= VAYU_L3_COUNT || length != vayu_l3_length((enum vayu_l3_kind)kind)) {
		l3_refuse_note(ref, VAYU_L3_TX_BUFFER);
		return false;
	}
	return ipa_transmit(VAYU_CELL_NET_MUX, packet, length, NULL, kind, ref);
}

unsigned
vayu_ipa_data_l3_finish(uint32_t generation)
{
	lck_mtx_lock(&ipa_data_lock);
	bool current = l3_active && boundary_session.valid && boundary_session.generation == generation;
	unsigned hits = current ? l3_hits : ~0u;
	l3_finished = true;
	lck_mtx_unlock(&ipa_data_lock);
	return hits;
}

static void
receive_qmap(struct channel *ch,const uint8_t *buffer,uint32_t length,uint32_t completion)
{
 unsigned diag_rx = ch == LAN_RX ? 0 : 1;
	const uint8_t *cursor = buffer;
	size_t remaining = length;
	while (remaining) {
		struct vayu_qmap_header header;
		const uint8_t *packet;
		size_t packet_length;
		const uint8_t *diag_frame = cursor;
		if (boundary_diag == 1) boundary_rx(cursor,remaining,completion,(unsigned)(cursor-buffer),false);
		if (!vayu_qmap_next(&cursor, &remaining, &header, &packet, &packet_length)) {
			if (boundary_diag == 1) boundary_rx(cursor,remaining,completion,(unsigned)(cursor-buffer),true);
			ch->dropped++;
			if (dl_observe == 1) dl_rx[diag_rx].invalid++;
			if (tx_diag == 1) tx_diag_rx[diag_rx].drops++;
			break;
		}
		if (dl_observe == 1) {
			struct dl_rx_counts *r = &dl_rx[diag_rx]; unsigned m = header.mux_id;
			r->mux[m].frames++; r->mux[m].bytes += packet_length;
			if (header.command) r->mux[m].commands++; else r->mux[m].data++;
			if (header.next_header) r->mux[m].next++;
			if (m != VAYU_CELL_NET_MUX) r->mux[m].unbound++;
		}
		if (tx_diag == 1) {
			tx_diag_rx[diag_rx].frames++;
			if (header.command) tx_diag_rx[diag_rx].commands++;
			else {
				tx_diag_rx[diag_rx].data++;
				if (!tx_diag_dump_seen[1]) {
					vayu_ipa_safe_qmap_dump(diag_frame, (size_t)(cursor - diag_frame), &tx_diag_dumps[1]);
					tx_diag_dump_seen[1] = tx_diag_dump_due[1] = true;
				}
			}
		}
		if (header.command) {
			if (boundary_diag == 1) boundary_marker(packet,packet_length,header.next_header);
			if (tx_diag == 1) tx_diag_map(packet, packet_length, &header);
			qmap_commands++;
			if (qmap_commands == 1 && tx_diag != 1) {
				say("vayu-qmap: command frame mux %u, %u bytes dropped; no MAP "
				    "command handling (checksum offload is off)\n", header.mux_id,
				    (unsigned)packet_length);
			}
			ch->dropped++;
			if (tx_diag == 1) tx_diag_rx[diag_rx].drops++;
			continue;
		}
		if (header.next_header) {
			/* A next header only exists with checksum offload; WDA asked for none. */
			if (trace) {
				say("vayu-qmap: mux %u has a next header; dropped\n", header.mux_id);
			}
			ch->dropped++;
			if (tx_diag == 1) tx_diag_rx[diag_rx].drops++;
			continue;
		}
		if (ep11_status == 1 && ch == WAN_RX) status_frame_ip(packet,packet_length);
		if (header.mux_id != VAYU_CELL_NET_MUX) {
			qmap_unknown_mux++;
			if (qmap_unknown_mux == 1 || trace) {
				say("vayu-qmap: mux %u is not the bound mux %u; dropped\n",
				    header.mux_id, VAYU_CELL_NET_MUX);
			}
			ch->dropped++;
			if (tx_diag == 1) tx_diag_rx[diag_rx].drops++;
			continue;
		}
		if (l3_active && ch == WAN_RX && l3_receive(packet, packet_length)) continue;
		if (!qmap_rx_logged) {
			qmap_rx_logged = true;
			say("vayu-qmap: first data frame mux %u, %u bytes -> %s\n", header.mux_id,
			    (unsigned)packet_length, vayu_cell_net_name());
		}
		ch->packets++;
		first_packet("received", ch->name, (uint32_t)packet_length);
		/* ifnet_input may generate an ICMP/TCP reply and re-enter transmit. Do not
		 * hold the IPA lock across it; only this thread consumes this RX channel. */
		lck_mtx_unlock(&ipa_data_lock);
		vayu_cell_net_input(header.mux_id, packet, packet_length);
		lck_mtx_lock(&ipa_data_lock);
	}
}

static void
ipa_data_thread(void *argument __unused, wait_result_t wait __unused)
{
	uint32_t idle_passes = 0;
	uint32_t last_tx = __atomic_load_n(&ipa_tx_seq, __ATOMIC_ACQUIRE);

	if (ipa_idle_ms_arg < 0) {
		uint32_t v = 0, f37 = 0, pwr = 0;
		if ((PE_parse_boot_argn("vayu_f37", &f37, sizeof(f37)) && f37 != 0) ||
		    (PE_parse_boot_argn("vayu_i16_power_save", &pwr, sizeof(pwr)) && pwr != 0)) v = 20;
		PE_parse_boot_argn("vayu_ipa_idle_ms", &v, sizeof(v));
		if (v > 50) v = 50;
		ipa_idle_ms_arg = (int32_t)v;
	}
	while (!stopping) {
		unsigned ev = 0;
		if (ready) {
			lck_mtx_lock(&ipa_data_lock);
			ev += channel_events(WAN_RX, receive_event, NULL);
			ev += channel_events(LAN_RX, receive_event, NULL);
			ev += channel_events(WAN_TX, transmit_event, NULL);
			lck_mtx_unlock(&ipa_data_lock);
		}
		uint32_t cur_tx = __atomic_load_n(&ipa_tx_seq, __ATOMIC_ACQUIRE);
		if (ev != 0 || cur_tx != last_tx) {
			last_tx = cur_tx;
			idle_passes = 0;
		} else if (idle_passes < 1000) {
			idle_passes++;
		}
		uint32_t ms = 2;
		if (ipa_idle_ms_arg > 2 && idle_passes >= 25) {
			ms = (uint32_t)ipa_idle_ms_arg;
			if (vayu_cpufreq_display_is_off() && ms < 50) ms = 50;
		}
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
	thread_running = false;
	thread_terminate(current_thread());
}

static bool
channel_memory(void)
{
	for (unsigned i = 0; i < NCHANNELS; i++) {
		struct channel *ch = &channels[i];
		ch->next = ch->done = ch->events = 0;
		ch->event_allocated = ch->allocated = ch->started = false;
		ch->packets = ch->bytes = ch->dropped = ch->errors = 0;
		if (!pool_take(&ch->tre_ring, ch->slots * ELEMENT_SIZE, ch->slots * ELEMENT_SIZE) ||
		    !pool_take(&ch->event_ring, ch->slots * ELEMENT_SIZE, ch->slots * ELEMENT_SIZE) ||
		    !pool_take(&ch->data, ch->slots * ch->buffer_size, PAGE_SIZE)) return false;
	}
	return true;
}

static bool
registers_map_and_check(void)
{
	ipa_regs = ml_io_map_unmappable(IPA_PHYS, IPA_SIZE, VM_WIMG_IO);
	ipa_debug = ml_io_map_unmappable(IPA_DEBUG_PHYS, IPA_DEBUG_SIZE, VM_WIMG_IO);
	gsi_regs = ml_io_map_unmappable(GSI_PHYS, GSI_SIZE, VM_WIMG_IO);
	if (!ipa_regs || !ipa_debug || !gsi_regs) {
		say("vayu-ipa-data: cannot map IPA/debug/GSI windows\n");
		return false;
	}
	uint32_t status = gsi_rd(GSI_STATUS), version = gsi_rd(GSI_SW_VERSION), params = gsi_rd(GSI_HW_PARAM_2);
	uint32_t channels_hw = (params >> 3) & 0x1f;
	max_event_rings = (params >> 8) & 0x1f;
	uint32_t pipes = ipa_rd(IPA_ENABLED_PIPES);
	say("vayu-ipa-data: GSI status %#x version %#x params %#x: %u channels %u events; IPA has %u pipes\n",
	    status, version, params, channels_hw, max_event_rings, pipes);
	/* IPA_ENABLED_PIPES is a COUNT of pipes (stock ipa3_get_num_pipes() returns it as is:
	 * ipa_utils.c:7075), not a bitmask. 115037 read 0x17 = 23 pipes. Accept the count form
	 * (>11 means endpoints 0..11 exist) and, defensively, the old bitmask form (bits 2/5/10/11)
	 * so a firmware that reports either is not refused. */
	{
		bool pipes_ok = pipes > 11 || (pipes & 0xc24u) == 0xc24u;

		if (!(status & 1) || version == 0 || version == ~0u || channels_hw <= 6 ||
		    max_event_rings < NCHANNELS || !pipes_ok) {
			say("vayu-ipa-data: GSI 2.0 preflight failed (status %#x, %u channels, %u event rings, "
			    "pipes %#x as %s); no channel writes\n", status, channels_hw, max_event_rings, pipes,
			    pipes > 11 ? "count" : "mask");
			say("vayu-data: S0 GSI: NOT READY\n");
			return false;
		}
	}
	say("vayu-data: S0 GSI: READY status %#x fw %#x, %u channels, %u event rings, %u pipes\n",
	    status, version, channels_hw, max_event_rings, pipes);
	return true;
}

static bool
channels_down(void)
{
	bool ok = true;

	for (unsigned i = NCHANNELS; i-- > 0;) {
		struct channel *ch = &channels[i];
		if (ch->started) {
			if (!gsi_command(ch, false, GSI_STOP, 3)) {
				say("vayu-ipa-data: %s would not stop; leaving its SMMU/context allocated\n", ch->name);
				ok = false;
				continue;
			}
			ch->started = false;
		}
		if (ch->allocated) {
			if (gsi_command(ch, false, GSI_RESET, 1)) gsi_command(ch, false, GSI_DEALLOCATE, 0);
			ch->allocated = false;
		}
		if (ch->event_allocated) {
			if (gsi_command(ch, true, GSI_RESET, 1)) gsi_command(ch, true, GSI_DEALLOCATE, 0);
			ch->event_allocated = false;
		}
	}
	return ok;
}

bool
vayu_ipa_data_prepare(void)
{
	uint32_t enabled = 0;

	if (prepared) return ready;
	if (!PE_parse_boot_argn("vayu_ipa_data", &enabled, sizeof(enabled)) || enabled == 0) return true;
	if (enabled != 1) {
		say("vayu-ipa-data: vayu_ipa_data=%u refused: only 1 enables GSI\n", enabled);
		return false;
	}
	PE_parse_boot_argn("vayu_ipa_data_trace", &trace, sizeof(trace));
	PE_parse_boot_argn("vayu_ipa_data_trace_ms", &mmio_trace_ms, sizeof(mmio_trace_ms));
	PE_parse_boot_argn("vayu_gsi_mainline", &gsi_mainline, sizeof(gsi_mainline));
	PE_parse_boot_argn("vayu_ipa_ep11_status", &ep11_status, sizeof(ep11_status));
	PE_parse_boot_argn("vayu_ipa_ep2_status_modem", &ep2_status_modem, sizeof(ep2_status_modem));
	if (ep11_status > 1) ep11_status = 0;
	if (ep2_status_modem > 1) ep2_status_modem = 0;
	status_init();
	status_seen_total = 0;
	probe_dl4_ring = 0;
	PE_parse_boot_argn("vayu_cell_probe_dl4", &probe_dl4_ring, sizeof(probe_dl4_ring));
	if (probe_dl4_ring > 1) probe_dl4_ring = 0;
	PE_parse_boot_argn("vayu_ipa_modem_stats", &dl_modem_stats, sizeof(dl_modem_stats));
	if (dl_modem_stats > 1) dl_modem_stats = 0;
	PE_parse_boot_argn("vayu_cell_boundary_diag", &boundary_diag, sizeof(boundary_diag));
	PE_parse_boot_argn("vayu_cell_probe_udp_dns", &boundary_dns, sizeof(boundary_dns));
	if (boundary_diag > 1) boundary_diag = 0;
	if (boundary_dns > 1) boundary_dns = 0;
	if (boundary_diag == 1) {
		vayu_cell_boundary_log("vayu-boundary: vayu_cell_boundary_diag=1 [cell172] boolean TX, QMAP boundaries, common LE markers; no payload/address dump\n");
	}
	PE_parse_boot_argn("vayu_ipa_dl_rules_relbase", &dl_rules_relbase, sizeof(dl_rules_relbase));
	if (dl_rules_relbase > 1) dl_rules_relbase = 0;
	PE_parse_boot_argn("vayu_ipa_dl_rules", &dl_rules, sizeof(dl_rules));
	if (dl_rules > 1) dl_rules = 0;
	if (dl_rules == 1) { dl_rules_phases=0; dl_rules_before_valid=false; dl_rules_log("vayu-dl-rules: enabled [cell174], read-only phases=1,3\n"); }
	if (dl_rules == 1 && dl_rules_relbase == 1) dl_rules_log("vayu-dl-rules: [cell175] relbase=1 read-only\n");
	PE_parse_boot_argn("vayu_ipa_dl_observe", &dl_observe, sizeof(dl_observe));
	if (dl_observe > 1) dl_observe = 0;
	if (dl_observe == 1) {
		memset(dl_rx,0,sizeof(dl_rx)); dl_snapshots=0; dl_pending=1; dl_requested[0]=flt_diag_now_ms();
		dl_log("ipa-dlobs: [cell173] vayu_ipa_dl_observe=1 read-only snapshots<=8 no-indirect/modem-memory reads\n");
	}
	PE_parse_boot_argn("vayu_ipa_tx_diag", &tx_diag, sizeof(tx_diag));
	if (tx_diag > 1) tx_diag = 0;
	if (tx_diag == 1) {
		memset(tx_diag_rx, 0, sizeof(tx_diag_rx));
		memset(tx_diag_dump_seen, 0, sizeof(tx_diag_dump_seen));
		memset(tx_diag_dump_due, 0, sizeof(tx_diag_dump_due));
		tx_diag_enqueues = tx_diag_direct = 0;
		tx_diag_read = tx_diag_write = tx_diag_events_seen = tx_diag_maps_seen = tx_diag_lost = 0;
		lck_mtx_lock(&tx_diag_trace_lock);
		tx_diag_trace_used = tx_diag_trace_lost = 0; tx_diag_trace[0] = 0;
		lck_mtx_unlock(&tx_diag_trace_lock);
		tx_diag_say("ipa-txdiag: vayu_ipa_tx_diag=1 [cell171] read-only; snapshots<=32 events<=64 MAP<=16, payload/IP addresses redacted\n");
	}
	PE_parse_boot_argn("vayu_ipa_flt_diag", &flt_diag, sizeof(flt_diag));
	{
		uint32_t cell_failover_f42 = 0, flt_lift_raw = 0;
		bool has_flt_lift = PE_parse_boot_argn("vayu_ipa_flt_lift", &flt_lift_raw, sizeof(flt_lift_raw));
		(void)PE_parse_boot_argn("vayu_cell_failover", &cell_failover_f42, sizeof(cell_failover_f42));
		flt_lift = vayu_f42_ipa_resolve_flt_lift(cell_failover_f42, has_flt_lift, flt_lift_raw);
		if (flt_lift != 0) {
			say("vayu-ipa-data: vayu_ipa_flt_lift=1%s: a modem filter request this AP cannot answer is "
			    "counted and said, and it no longer closes the data path\n",
			    (!has_flt_lift && cell_failover_f42 != 0) ? " (via vayu_cell_failover=1)" : "");
		}
	}
	if (flt_diag > 1) flt_diag = 0;
	if (flt_diag) {
		flt_diag_started = flt_diag_next = flt_diag_lan_next = 0;
		flt_diag_have_prev = false;
		say("vayu-ipa-data: vayu_ipa_flt_diag=1 [cell23-v2]: read-only AP tables/EP2, 2s/300s, bounded LAN samples\n");
	}
	if (dl_fix3_parse())
		say("vayu-ipa-data: vayu_ipa_dl_fix3=1 [cell177]: EP%u without header insertion, metadata "
		    "mask or aggregation, AP route table 8 at mux %u, plain IP and mux 0 accepted on RX\n",
		    WAN_RX->endpoint, dl_fix3_mux);
	if (dl_fix4_parse()) {
		say("vayu-ipa-data: vayu_ipa_dl_fix4=1: the fix3 programming layer and one receiver for "
		    "every downlink shape, mux %u or any other\n", VAYU_CELL_NET_MUX);
		if (ep11_status == 1) {
			say("vayu-ipa-data: vayu_ipa_dl_fix4=1 overrides vayu_ipa_ep11_status=1 on EP11 RX "
			    "(no status_stream shadowing or poisoning)\n");
		}
	}
	if (dl4_ring_mode()) {
		say("vayu-ipa-data: bounded status(128)/boundary(64) rings active (%s%s%s): later TX/RX "
		    "events wrap instead of hard-stopping at 128/256\n",
		    vayu_ipa_dl_fix4_active() ? "vayu_ipa_dl_fix4=1" : "",
		    vayu_ipa_dl_fix4_active() && probe_dl4_ring == 1 ? " + " : "",
		    probe_dl4_ring == 1 ? "vayu_cell_probe_dl4=1" : "");
	}
	PE_parse_boot_argn("vayu_ipa_q6_smem", &q6_smem, sizeof(q6_smem));
	if (q6_smem > 1) q6_smem = 0;
	PE_parse_boot_argn("vayu_ipa_wan_after_qmi", &wan_after_qmi, sizeof(wan_after_qmi));
	tx_nopad = 1;
	PE_parse_boot_argn("vayu_ipa_tx_nopad", &tx_nopad, sizeof(tx_nopad));
	if (tx_nopad > 2) tx_nopad = 0;
	if (tx_nopad == 1) {
		say("vayu-ipa-data: vayu_ipa_tx_nopad=1: mainline SM8150 WAN_TX (ENDP_HDR=0x44 ENDP_HDR_EXT=0x1, pad=0)\n");
	} else if (tx_nopad == 2) {
		say("vayu-ipa-data: vayu_ipa_tx_nopad=2: WAN_TX pad=0 only (keeping legacy ENDP_HDR/HDR_EXT)\n");
	}
	if (wan_after_qmi > 1) wan_after_qmi = 0;
	if (wan_after_qmi) say("vayu-ipa-data: vayu_ipa_wan_after_qmi=1: two-phase GSI start (cmd/LAN now, WAN after 0x22)\n");
	/* vayu_ipa_ap_wan_route=1 (default 0): the AP's own WAN route slot and header table, written
	 * before MPSS only. vayu_ipa_ap_wan_hdr decides whether entry 0 carries the QMAP mux 1
	 * header (1, the default) or zeros (0). */
	ap_wan_route = 0;
	PE_parse_boot_argn("vayu_ipa_ap_wan_route", &ap_wan_route, sizeof(ap_wan_route));
	if (ap_wan_route > 1) ap_wan_route = 0;
	ap_wan_hdr = 1;
	{
		uint32_t hdr_arg = 1;

		if (PE_parse_boot_argn("vayu_ipa_ap_wan_hdr", &hdr_arg, sizeof(hdr_arg)) && hdr_arg <= 1)
			ap_wan_hdr = hdr_arg;
		else if (hdr_arg > 1)
			say("vayu-ipa: vayu_ipa_ap_wan_hdr=%u refused (0 or 1), using 1\n", hdr_arg);
	}
	ap_wan_hdr_sys_init = false;
	ap_wan_slot_written = false;
	ap_wan_reasserted = false;
	if (ap_wan_active()) {
		say("vayu-ipa: vayu_ipa_ap_wan_route=1 [f12b]: AP header table %#x bytes in the DMA pool, "
		    "one HDR_INIT_SYSTEM (opcode %u) before MPSS, AP route slot 8 -> EP%d system header 0, "
		    "qmap_entry=%s\n", AP_WAN_HDR_BYTES, IPA_CMD_HDR_SYSTEM, AP_WAN_DST_EP,
		    ap_wan_hdr == 1 ? "00 01 00 00" : "zeros");
		if (dl_fix3 == 1 && !vayu_ipa_dl_fix4_active())
			say("vayu-ipa: [f12b] ap_wan_route=1 with vayu_ipa_dl_fix3=1 and no "
			    "vayu_ipa_dl_fix5: a 4-byte MAP header of length 0 is refused by that receiver "
			    "(sys/vayu_cell_qmap.h); vayu_ipa_dl_fix5=1 takes it\n");
	}
	if (trace & 1) say("vayu-ipa-data: vayu_ipa_data_trace=%u: every GSI/IPA access from the cmd channel "
	    "on is said first, then %u ms\n", trace, mmio_trace_ms);
	if (gsi_mainline != 0) {
		say("vayu-ipa-data: vayu_gsi_mainline=%u: mainline sequence %s, DOORBELL_1 %s, GSI_CFG1 %s\n",
		    gsi_mainline, gsi_mainline & GSI_ML_SEQUENCE ? "on" : "off",
		    gsi_mainline & (GSI_ML_SEQUENCE | GSI_ML_NO_DB1) ? "not written" : "written",
		    gsi_mainline & (GSI_ML_SEQUENCE | GSI_ML_NO_CFG1) ? "not read" : "read");
	}
	stopping = false;
	filter_failed = false;
	ready = false;
	/* Empty-table initialization covers modem-owned areas too. It is legal only
	 * before MPSS; never rewrite them after the modem accepted INIT_MODEM_DRIVER. */
	if (vayu_ipa_modem_started()) {
		say("vayu-ipa-data: MPSS already started; refusing to rewrite modem-owned tables\n");
		return false;
	}
	/* Small table images first: allocating the large packet buffers first would
	 * waste the last pool bytes on PAGE_SIZE alignment before the zero rule. */
	vayu_ipa_data_step("data: map and read GSI_STATUS/SW_VERSION/HW_PARAM_2, IPA_ENABLED_PIPES");
	if (!registers_map_and_check()) return false;
	vayu_ipa_data_step("data: DMA pool, table images, channel memory (no MMIO)");
	if (!pool_init() || !table_images() || !channel_memory()) return false;
	/* The whole pool was zeroed through the cacheable CPU mapping. Push those dirty
	 * zero lines out before any doorbell: a later dc civac on a device-written event
	 * or RX buffer must never write stale zeros over the hardware's fresh data. */
	dma_sync((vm_offset_t)ipa_pool, sizeof(ipa_pool));
	vayu_ipa_data_step("data: GSI interrupts off");
	gsi_interrupts_off();
	mmio_seq = 0;
	mmio_trace = (trace & 1) != 0;            /* from here to the table readback; off on every exit */
	for (unsigned i = 0; i < NCHANNELS; i++) {
		vayu_ipa_data_step(channels[i].name);   /* (channel_setup: event ring, channel, endpoint) */
		if (!channel_setup(&channels[i])) {
			(void)channels_down();
			mmio_trace = false;
			return false;
		}
	}
	for (unsigned i = 0; i < NCHANNELS; i++) {
		if (wan_after_qmi && (&channels[i] == WAN_TX || &channels[i] == WAN_RX)) {
			say("vayu-ipa-data: %s allocated and programmed, not started (vayu_ipa_wan_after_qmi=1: after 0x22)\n",
			    channels[i].name);
			continue;
		}
		vayu_ipa_data_step("data: channel start (GSI START, RX post, doorbell)");
		if (!channel_start(&channels[i])) {
			(void)channels_down();
			mmio_trace = false;
			return false;
		}
	}
	vayu_ipa_data_step("data: table init commands through APPS_CMD_PROD, then read back");
	if (!tables_setup() || !tables_verify() || !q6_smem_setup()) {
		say("vayu-ipa-data: tables are not initialized; stopping channels, no data_ready\n");
		(void)channels_down();
		mmio_trace = false;
		return false;
	}
	if (!vayu_ipa_dl_fix3_prepare()) {
		say("vayu-ipa-data: the WAN downlink tables are not programmed; channels left stopped\n");
		(void)channels_down();
		mmio_trace = false;
		return false;
	}
	vayu_ipa_dl_fix4_prepare();       /* read only: the modem's rule, the status bit, one banner */
	if (ap_wan_active()) {
		/* fix3 and fix5 write slot 8 of the v4 tables with system 0 themselves; this flag's
		 * rule (system 1, the DDR header) has to be the one left behind. Still before MPSS. */
		if (vayu_ipa_dl_fix3_active() || vayu_ipa_dl_fix4_active()) {
			(void)ap_wan_reassert();
			say("vayu-ipa: [f12b] slot 8 written again after the fix3/fix5 layers: %s\n",
			    ap_wan_reasserted ? "read back, this rule is the one in use" :
			    "NOT read back, the fix layer's rule stays");
		}
		say("vayu-ipa: [f12b] ap_wan_route=1 hdr_sys_init=%s hdr_ddr_size=%u qmap_hdr=%s rt_slot=8 "
		    "pre_mpss=1 slot8=%s modem_slots_0_7_intact=1\n", ap_wan_hdr_sys_init ? "ok" : "FAILED",
		    AP_WAN_HDR_BYTES, ap_wan_hdr == 1 ? "00010000" : "00000000",
		    ap_wan_slot_written || ap_wan_reasserted ? "read back" : "NOT read back");
	}
	if (mmio_trace) say("vayu-ipa-data: mmio trace off after #%u accesses\n", mmio_seq);
	mmio_trace = false;
	thread_t thread;
	thread_running = true;                    /* readiness cannot race the new thread */
	if (kernel_thread_start(ipa_data_thread, NULL, &thread) != KERN_SUCCESS) {
		thread_running = false;
		say("vayu-ipa-data: no polling thread\n");
		(void)channels_down();
		return false;
	}
	thread_deallocate(thread);
	prepared = true;
	status_capture(0);
	if (dl_modem_stats == 1) dl_epmeta(0);
	if (wan_after_qmi) {
		wan_pending = true;
		say("vayu-ipa-data: GSI/tables READY, cmd and lan-rx started; wan-tx/wan-rx wait for 0x22 "
		    "(vayu_ipa_wan_after_qmi=1), data not ready until then\n");
		say("vayu-data: S2 GSI CHANNELS: PHASE 1 OK (cmd ch4/EP5, lan-rx ch5/EP10 started; wan-tx ch3/EP2, "
		    "wan-rx ch6/EP11 allocated), event rings, tables read back\n");
		return true;
	}
	ready = true;
	{
		uint32_t qmi_fa = 0, qmi_va = 0;
		char ipa_banner[256];
		if (PE_parse_boot_argn("vayu_ipa_filter_accept", &qmi_fa, sizeof(qmi_fa)) && qmi_fa > 1) qmi_fa = 0;
		if (PE_parse_boot_argn("vayu_ipa_qmi_vendor_acks", &qmi_va, sizeof(qmi_va)) && qmi_va > 1) qmi_va = 0;
		(void)vayu_f42_ipa_format_banner(qmi_fa == 1, qmi_va == 1, flt_lift == 1, filter_failed,
		    ipa_banner, sizeof(ipa_banner));
		say("%s", ipa_banner);
	}
	say("vayu-data: S2 GSI CHANNELS: OK 4 channels (cmd ch4/EP5, lan-rx ch5/EP10, wan-tx ch3/EP2, "
	    "wan-rx ch6/EP11), event rings, tables read back\n");
	return true;
}

/*
 * vayu_ipa_wan_after_qmi=1, phase 2: GSI START of wan-tx and wan-rx (allocated and programmed before
 * MPSS) and the RX ring posted. Only channel commands and doorbells of our own EE0; no table, SRAM or
 * endpoint register. Once; true when the data path is ready afterwards (or was ready already). Called
 * from the IPA QMI thread, never from a QRTR receive callback.
 */
bool
vayu_ipa_data_start_wan(const char *why)
{
	bool ok = true;

	if (!wan_after_qmi) return vayu_ipa_data_ready();
	lck_mtx_lock(&ipa_data_lock);
	if (!wan_pending || !prepared || stopping) {
		lck_mtx_unlock(&ipa_data_lock);
		if (!prepared) say("vayu-ipa-data: phase 2 (%s): refused, phase 1 did not complete\n", why);
		return vayu_ipa_data_ready();
	}
	wan_pending = false;
	say("vayu-ipa-data: phase 2 (%s): starting wan-tx and wan-rx\n", why);
	if (!channel_start(WAN_TX) || !channel_start(WAN_RX)) ok = false;
	if (ok && !filter_failed) ready = true;
	lck_mtx_unlock(&ipa_data_lock);
	if (!ok) {
		say("vayu-ipa-data: phase 2: a WAN channel did not start; data not ready (channels left as they are)\n");
		vayu_ipa_tl("GSI WAN start FAILED (%s)", why);
		return false;
	}
	say("vayu-data: S2 GSI CHANNELS: OK 4 channels (wan-tx ch3/EP2, wan-rx ch6/EP11 started after %s)\n", why);
	vayu_ipa_tl("GSI WAN TX/RX started (%s)%s", why, filter_failed ? ", but a filter request closed data" : "");
	return vayu_ipa_data_ready();
}

bool
vayu_ipa_data_ready(void)
{
	return prepared && ready && thread_running && !filter_failed && !stopping;
}

void
vayu_ipa_data_filter_error(void)
{
	if (!vayu_f42_ipa_filter_error_should_poison(flt_lift)) {
		/* The request is one this AP cannot answer; saying so every time would flood the log,
		 * so the first one and every 32nd afterwards. Nothing else changes: no register, no
		 * table, no memory, and the frame path keeps the gate it had. */
		flt_lifted++;
		if (flt_lifted == 1 || flt_lifted % 32 == 0) {
			say("vayu-ipa-data: vayu_ipa_flt_lift=1: modem filter request not implemented "
			    "(%llu so far); the data path is not closed by it\n",
			    (unsigned long long)flt_lifted);
		}
		return;
	}
	if (!filter_failed) say("vayu-ipa-data: modem requested unimplemented filter installation; WDS/data blocked\n");
	filter_failed = true;
	ready = false;
}

bool
vayu_ipa_data_stop(void)
{
	bool ok;

	if (!prepared && !thread_running) return true;
	stopping = true;
	ready = false;
	for (unsigned ms = 0; ms < 2000 && thread_running; ms += 10) delay_for_interval(10, NSEC_PER_MSEC);
	if (thread_running) {
		say("vayu-ipa-data: polling thread did not stop; IPA firmware must stay up\n");
		return false;
	}
	ok = channels_down();
	prepared = !ok;
	say("vayu-ipa-data: %s\n", ok ? "stopped" : "channel stop failed; IPA firmware must stay up");
	return ok;
}
