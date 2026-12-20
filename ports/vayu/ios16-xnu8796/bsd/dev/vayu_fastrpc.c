/*
 * FastRPC for the SLPI's sensors protection domain (vayu, SM8150-AC, XNU).
 *
 * The SLPI opens the GLINK channel "fastrpcglink-apps-dsp" (the DT's dsps edge; qcom,intents =
 * <0x64 0x40>: 64 intents of 100 bytes, recovery-live.dts:7961-7986) and nobody answers it.
 * This file is the answering side: the application processors act as the FastRPC "AP"
 * endpoint, attach the sensors PD, register the reverse listener, and serve the file calls the
 * DSP makes (apps_std) from fw/sensors.pak. Upstream Linux has no such endpoint (there a
 * userspace daemon serves the DSP); the reverse protocol comes from linux-msm/hexagonrpc, and
 * every structure and number below is taken from the wire format those sources document. No
 * code is copied from them or from Linux (both are GPL): this is a clean implementation of the
 * same bytes, with the source of each fact cited.
 *
 * WHERE EVERY FACT COMES FROM
 *
 *   - struct fastrpc_msg, 40 bytes: client_id i32 @0, tid i32 @4, ctx u64 @8, handle u32 @16,
 *     sc u32 @20, addr u64 @24 (dma_addr_t, 64-bit on arm64), size u64 @32.
 *     ref/fastrpc.c:198-206. The answer struct fastrpc_invoke_rsp, 16 bytes: ctx u64 @0,
 *     retval i32 @8. ref/fastrpc.c:208-211.
 *   - sc: attr bits 31:29, method 28:24, inbufs 23:16, outbufs 15:8, in-handles 7:4,
 *     out-handles 3:0. ref/fastrpc.c:86-110; hexagonrpc/include/libhexagonrpc/hexagonrpc.h:31-43
 *     is the same definition on the userspace side.
 *   - ctx: a 256-entry cyclic id in bits 15:8, a 48-bit sequence in bits 63:16
 *     (ref/fastrpc.c:50-53, 744-753), and the protection domain in the low nibble
 *     (msg->ctx = ctxid | fl->pd, ref/fastrpc.c:1270). ROOT 0, USER 1, SENSORS 2
 *     (ref/fastrpc.c:126-128). Answers are matched on bits 15:8 and the sequence, not on the
 *     PD nibble (ref/fastrpc.c:2728-2754). A ctx of 0xABCDABCD is a PD-exit notification, not
 *     an answer, and is dropped (ref/fastrpc.c:56-63, 2720-2726).
 *   - One invoke = one physically contiguous packet holding all metadata and all inline
 *     arguments. For n scalars (in + out buffers, no fds): rpra[n] (16 B each: pv, len),
 *     invoke_buf[n] (8 B each: num, pgidx), phy_page[n] (16 B each: addr, size), fdlist[16]
 *     (u64), crclist[64] (u32), poll (u32) = 40n + 388 bytes; the inline data begins at the
 *     next 128-byte boundary, and every buffer begins on one, in argument order.
 *     ref/fastrpc.c:1009-1021 (size), 1023-1042 (payload), 1110-1118 (pointers), 1121-1192
 *     (each buffer's pv, pages and the copy of input buffers), 1213-1252 (copy back of the
 *     output buffers after the answer). msg.size is the page-rounded packet size
 *     (ref/fastrpc.c:1274); msg.addr is the packet's DSP address (ref/fastrpc.c:1273).
 *   - The DSP address is the physical address: this tree puts an S1-bypass entry for the
 *     sensors SIDs 0x5a1-0x5a3 (SMR 0x5a0, mask 0x3) in the apps SMMU. The context-bank
 *     number goes in bits 32+ of every address, as on downstream: buf->phys += (u64)cb << 32
 *     with cb = SID & 0xf; upstream's default_soc_data has sid_pos = 32, i.e. (u64)sid << 32
 *     (ref/fastrpc.c:361-376, 509-525, 2507-2511). Boot-arg vayu_frpc_cb chooses the number
 *     (default 1, the first of 0x5a1/0x5a2/0x5a3); 0 sends plain physical addresses.
 *     Upstream also masks the SDSP's DMA to 32 bits (ref/fastrpc.c:2391, 2510), so the packet
 *     must live below 4 GiB; that is checked after each allocation. The DT marks these context
 *     banks dma-coherent (iommus = <&apps_smmu 0x5a1 0>, "dma-coherent"), so no cache
 *     maintenance is done around the packet: only the barriers before the send and after the
 *     answer.
 *   - INIT_ATTACH for the sensors PD: handle 1 (FASTRPC_INIT_HANDLE, ref/fastrpc.c:42),
 *     method 0 (FASTRPC_RMID_INIT_ATTACH, ref/fastrpc.c:115), sc = one in-buffer, no
 *     out-buffer (ref/fastrpc.c:1851), the one buffer an int client id (ref/fastrpc.c:1848-1850),
 *     and fl->pd is set to SENSORS_PD before the invoke (ref/fastrpc.c:1852-1855).
 *   - The reverse listener (hexagonrpc): the AP first opens "adsp_default_listener" through
 *     handle 0 / method 0 (libhexagonrpc/interface/remotectl.c:25-38;
 *     libhexagonrpc/handle.c:34 passes strlen + 1), then calls method 0 on the returned handle
 *     with no arguments to register (hexagonrpcd/interface/adsp_default_listener.c:25-31,
 *     hexagonrpcd/rpcd.c:47-68). It then calls handle 3 / method 3 init2 with no arguments and
 *     handle 3 / method 4 next2 in a loop (hexagonrpcd/interface/adsp_listener.c:25-50,
 *     hexagonrpcd/listener.c:563-605). Handle 3 is ADSP_LISTENER
 *     (hexagonrpcd/interface/adsp_listener.h:28).
 *   - next2's arguments (hexagonrpcd/interface/adsp_listener.c:33-50): in is {ret_rctx u32,
 *     ret_res u32, outbufs_len u32} plus one byte sequence of the previous answer's output
 *     buffers, and its scalar block also carries inbufs_size (the OUT_BLOB_SEQ's length, see
 *     hexagonrpc.c:235-243) -- 16 bytes in all; out is {rctx, handle, sc, inbufs_len} (16
 *     bytes) plus 256 bytes of input buffers. REMOTE_SCALARS: in 2, out 2, method 4, i.e.
 *     0x04020200. The first call has rctx 0 and result 0xffffffff
 *     (hexagonrpcd/listener.c:569-572); afterwards each call carries the previous request's
 *     answer (hexagonrpcd/listener.c:419-490).
 *   - The byte sequence carrying buffers (in either direction): for each buffer a u32 length,
 *     then padding to the next 8-byte boundary, then the bytes. Encoding:
 *     hexagonrpcd/iobuffer.c:194-228; decoding: hexagonrpcd/iobuffer.c:130-192. There is no
 *     padding after the last buffer.
 *   - Call dispatch by handle: 0 remotectl, 1 apps_std, 2 apps_mem
 *     (hexagonrpcd/rpcd.c:209-213); the method is sc's method, or the first u32 of the first
 *     input buffer when the method field is 31 (extended id; hexagonrpcd/listener.c:501-513,
 *     hexagonrpc.c:715-718, 803-808).
 *   - apps_std methods and their exact argument order (hexagonrpcd/interface/apps_std.c):
 *     fflush 2 {fd} (39-49), fclose 3 {fd} (51-61), fread 4 {fd, size} -> {written, eof} +
 *     data (63-76), fseek 9 {fd, pos, whence} (78-90), fopen_with_env 19 {env, -, path, mode}
 *     -> {fd} (92-106), opendir 26 {path} -> {dir u64} (108-119), closedir 27 {dir u64}
 *     (121-131), readdir 28 {dir u64} -> {inode, name[256], eof} (133-146), stat 31 (extended
 *     id) {path} -> 96 bytes of stat fields (161-184). The implementations, the NUL checks,
 *     the write-mode refusal and the env bases are hexagonrpcd/apps_std.c:53-352; the method
 *     table (which ids exist) is 408-474.
 *   - Paths the sensors PD is served (hexagonrpcd/rpcd_builder.c:112-209): /persist and
 *     /mnt/vendor/persist both carry sensors/registry/registry (159-169, 185-191);
 *     /vendor/etc/sensors/{config,sns_reg_config} and /system/vendor/... (171-183);
 *     /sys/devices/soc0 is a directory whose files come from the platform's socinfo directory
 *     (192-196). hexagonrpcd synthesizes each virtual file's stat
 *     (hexagonrpcd/hexagonfs_plat_subtype_name.c:76-96) and the values below are HYPOTHESES
 *     for a vayu: they are logged every time one is served so they can be corrected from one
 *     boot.
 *   - fw/sensors.pak: "SNSPAK1\0", u32 count, u32 reserved, then count entries of
 *     {char path[192], u32 offset, u32 size, u32 mode (0 file, 1 dir), u32 zero}, then the
 *     data at those absolute file offsets (ref/mksnspak.py:9-12, 31-38).
 *   - AEE result codes (hexagonrpc/include/libhexagonrpc/error.h:36-85).
 *
 * WHAT THIS FILE DOES NOT KNOW
 *
 *   - Whether the DSP's stat out-buffer is 96 or 104 bytes. Both are handled: one 96-byte
 *     buffer, or the 104-byte variant (96 + the extra u64 as a second buffer when the request
 *     says sc.out == 2); the size used is logged on every stat.
 *   - Whether it asks for absolute paths or relative ones under ADSP_LIBRARY_PATH /
 *     ADSP_AVS_CFG_PATH; both are accepted, as are /persist and /mnt/vendor/persist.
 *   - The platform values: soc_id "339", hw_platform "MTP", platform_subtype "Unknown",
 *     platform_subtype_id "0", platform_version "65536", revision "2.2".
 *
 * Boot-args:
 *   vayu_frpc=0|1|2   0: nothing (the channel stays unanswered); 1: attach, listener and
 *                     apps_std from fw/sensors.pak; 2: also hex-dump the first 16 messages
 *                     each way. Read here and in vayu_slpi.c (which adds the channel).
 *   vayu_frpc_cb=N    the context-bank number in bits 32+ (default 1; 0: plain physical
 *                     addresses).
 *   vayu_frpc_wait=S  how long INIT_ATTACH and the listener handshake are retried, once a
 *                     second, when the DSP does not answer yet (default 60, at most 600).
 *
 * Locking and threads: the GLINK edge's thread calls vayu_fastrpc_input(), which only copies
 * the 16-byte answer into a small ring under a spin lock and issues a wakeup; it never sleeps
 * and never prints. The FastRPC thread polls the ring every millisecond (the same shape as
 * vayu_ssc.c). One next2 is outstanding at a time and its reply is carried by the following
 * next2, so at most two packet buffers are ever needed; both are allocated once, physically
 * contiguous and below 4 GiB. Kernel stacks are 16 KB: the big packet (64 KB), the reply
 * encoder (62 KB) and the read staging buffer (60 KB) are static, never on a stack.
 */
#include <machine/machine_routines.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <os/atomic_private.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/vayu_fastrpc.h>
#include <sys/vayu_pas.h>		/* struct vayu_glink, struct vayu_glink_channel, vayu_glink_send() */
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

extern void loader_log_putc(char c);
extern void IOSleep(unsigned int);
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);

/* fw/sensors.pak, read by the loader's image helper (as fw/adsp.mdt is read by vayu_pas.c). */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out); /* hakios.image.c:26 */

/* The apps SMMU's bypass (vayu_pas.c, a driver commit's d279ffa): a handle >= 0, or -1. */
extern int vayu_smmu_claim(uint16_t sid, uint16_t mask, bool bypass);
extern void vayu_smmu_release(int handle);

/* f30 (opt-in vayu_frpc_smmu=1, default 0): Apps SMMU Stage-1 Context Bank (modeled on vayu_audio.c).
 * SM8150 EL2 rejects S2CR = BYPASS (0x10000); S2CR = context (TRANSLATE) maps ONLY frpc_slot[0..1]. */
extern lck_mtx_t hakios_smmu_lock;
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define FRPC_SMMU_PHYS          0x15000000UL
#define FRPC_SMMU_SCR0          0x000u
#define FRPC_SMMU_IDR0          0x020u
#define FRPC_SMMU_IDR1          0x024u
#define FRPC_SMMU_SGFSR         0x048u
#define FRPC_SMMU_SGFSYNR1      0x054u
#define FRPC_SMMU_SMR(n)        (0x800u + 4u * (n))
#define FRPC_SMMU_S2CR(n)       (0xc00u + 4u * (n))
#define FRPC_SMMU_CBAR(n)       (4u * (n))
#define FRPC_SMMU_CBAR_STAGE_1  ((1u << 16) | (3u << 8) | (0xfu << 12))
#define FRPC_SMMU_CBA2R(n)      (0x800u + 4u * (n))
#define FRPC_SMMU_CBA2R_64_BIT  1u
#define FRPC_SMMU_CB_SCTLR      0x00u
#define FRPC_SMMU_CB_TCR2       0x10u
#define FRPC_SMMU_CB_TTBR0      0x20u
#define FRPC_SMMU_CB_TTBR1      0x28u
#define FRPC_SMMU_CB_TCR        0x30u
#define FRPC_SMMU_CB_MAIR0      0x38u
#define FRPC_SMMU_CB_MAIR1      0x3cu
#define FRPC_SMMU_CB_FSR        0x58u
#define FRPC_SMMU_CB_FAR        0x60u
#define FRPC_SMMU_CB_FSYNR0     0x68u
#define FRPC_SMMU_CB_TLBIASID   0x610u
#define FRPC_SMMU_CB_TLBSYNC    0x7f0u
#define FRPC_SMMU_CB_TLBSTATUS  0x7f4u
#define FRPC_SMMU_SCTLR_ON      ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12))
#define FRPC_SMMU_TCR_39_BITS   (25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23))
#define FRPC_SMMU_TCR2          (1u | (1u << 4) | (7u << 15))
#define FRPC_SMMU_MAIR0         0xf404ff44u
#define FRPC_SMMU_FSR_ALL       0xc00001feu
#define FRPC_SMMU_PTE           (3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) | (1ull << 11))
#define FRPC_IOVA_BASE          0x10000000ull   /* 128 KB: slot 0 @ 0x10000000, slot 1 @ 0x10010000 */
/* n06-f38: frpc_smmu_harden */
#define FRPC_GCC_TBU2_GDSCR     0x17d048UL      /* ANOC2 TBU (SIDs 0x400..0x7ff, incl. 0x5a0..0x5a3) */
#define FRPC_GDSC_SW_COLLAPSE   (1u << 0)
#define FRPC_GDSC_PWR_ON        (1u << 31)
#define FRPC_PTE_PA_MASK        0x0000fffffffff000ull
static uint32_t frpc_tbu_mode;                  /* vayu_frpc_tbu=1 (or vayu_f38=1): ensure ANOC2 TBU on */

/* --------------------------------------------------------------------------------------- */
/* Numbers from the wire format (all cited in the comment above)                           */
/* --------------------------------------------------------------------------------------- */

#define FRPC_PD			2		/* SENSORS_PD: ref/fastrpc.c:128 */
#define FRPC_CLIENT_ID		0x4001		/* the "pid" we present */
#define FRPC_TID		1
#define FRPC_INIT_HANDLE	1		/* ref/fastrpc.c:42 */
#define FRPC_LISTENER_HANDLE	3		/* hexagonrpc adsp_listener.h:28 */
#define FRPC_STAT_MSG_ID	31		/* interface/apps_std.c:178-184 */

#define FRPC_ALIGN		128		/* ref/fastrpc.c:38 */
#define FRPC_MAX_FDLIST		16		/* ref/fastrpc.c:39 */
#define FRPC_MAX_CRCLIST	64		/* ref/fastrpc.c:40 */
#define FRPC_META_PER		40		/* 16 + 8 + 16 bytes per scalar */
#define FRPC_META_FIXED		388		/* 8*16 + 4*64 + 4 */
#define FRPC_PAGE		4096
#define FRPC_BUF_SIZE		65536		/* one packet, comfortably below the 64 KB asked for */
#define FRPC_SLOTS		2
#define FRPC_MAX_ARGS		8
#define FRPC_MAX_IN		8
#define FRPC_MAX_OUT		4

#define FRPC_RING		16
#define FRPC_MAX_FILES		64		/* the registry maps 40 config JSONs; 16 was tight */
#define FRPC_MAX_DIRS		8
#define FRPC_PATH		256
#define FRPC_PAK_MAX		512		/* the stock pak has 312 entries (registry x2, config, etc.);
						 * 256 silently dropped every config JSON at its end */
#define FRPC_REPLY_BYTES	62000		/* a 60 KB read plus its 8-byte scalar block and padding */
#define FRPC_MAX_READ		61440		/* one fread; the whole invoke packet stays below 64 KB */

#define FRPC_DIR_BASE		0x100		/* dir handles are 0x100..0x103 (opaque to the DSP) */
#define FRPC_PD_NOTIFY_CTX	0xABCDABCDULL	/* ref/fastrpc.c:63 */

#define FRPC_SID		0x5a0		/* the SMR covering 0x5a1-0x5a3 (mask 0x3) */
#define FRPC_SID_MASK		0x3

/* The barriers around the shared packet: arm64's dsb sy; the host build (tests/host) uses a
 * compiler barrier of the same strength for its single thread. */
#if defined(__arm64__) || defined(__aarch64__)
#define frpc_barrier()		__asm__ volatile ("dsb sy" : : : "memory")
#else
#define frpc_barrier()		__sync_synchronize()
#endif

/* AEE codes: hexagonrpc/include/libhexagonrpc/error.h:36-85. */
#define AEE_SUCCESS		0
#define AEE_EFAILED		1
#define AEE_ENOMEMORY		2
#define AEE_EBADPARM		14
#define AEE_EUNSUPPORTED	20
#define AEE_EBUFFERTOOSMALL	38

/* sc in the shape ref/fastrpc.c:101-110 builds it, with no handles and attr 0. */
#define FRPC_SC(method, in, out) \
	((((uint32_t)(method) & 0x1f) << 24) | (((uint32_t)(in) & 0xff) << 16) | \
	 (((uint32_t)(out) & 0xff) << 8))
#define FRPC_SC_METHOD(sc)	(((sc) >> 24) & 0x1f)
#define FRPC_SC_IN(sc)		(((sc) >> 16) & 0xff)
#define FRPC_SC_OUT(sc)		(((sc) >> 8) & 0xff)

/*
 * struct fastrpc_msg: the 40 bytes of every FastRPC invoke (ref/fastrpc.c:198-206). Natural
 * alignment on a 64-bit kernel already gives the offsets 0/4/8/16/20/24/32 and size 40.
 */
struct fastrpc_msg {
	int32_t client_id;
	int32_t tid;
	uint64_t ctx;
	uint32_t handle;
	uint32_t sc;
	uint64_t addr;
	uint64_t size;
};

/* --------------------------------------------------------------------------------------- */
/* The loader's log, and small helpers                                                     */
/* --------------------------------------------------------------------------------------- */

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[420];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {	/* (not on the way out: loader_return runs with interrupts off) */
		printf("%s", line);
	}
	return length;
}

static uint32_t
get32(const void *p)
{
	const uint8_t *b = p;

	return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint64_t
get64(const void *p)
{
	return (uint64_t)get32(p) | ((uint64_t)get32((const uint8_t *)p + 4) << 32);
}

static void
put32(void *p, uint32_t v)
{
	uint8_t *b = p;

	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
	b[2] = (uint8_t)(v >> 16);
	b[3] = (uint8_t)(v >> 24);
}

static void
put64(void *p, uint64_t v)
{
	put32(p, (uint32_t)v);
	put32((uint8_t *)p + 4, (uint32_t)(v >> 32));
}

static uint64_t
frpc_now_ns(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

/* A bounded copy that always terminates (path buffers are 192 bytes in the pak). */
static void
frpc_copy(char *to, size_t cap, const char *from)
{
	size_t n;

	if (cap == 0) {
		return;
	}
	n = strlen(from);
	if (n >= cap) {
		n = cap - 1;
	}
	memcpy(to, from, n);
	to[n] = 0;
}

static uint32_t
frpc_min32(uint32_t a, uint32_t b)
{
	return a < b ? a : b;
}

static void
frpc_hexdump(const char *way, const uint8_t *p, uint32_t n)
{
	static const char hex[] = "0123456789abcdef";
	char line[3 * 16 + 1];

	for (uint32_t off = 0; off < n; off += 16) {
		uint32_t k = frpc_min32(16, n - off);
		uint32_t j = 0;

		for (uint32_t i = 0; i < k; i++) {
			line[j++] = hex[p[off + i] >> 4];
			line[j++] = hex[p[off + i] & 0xf];
			if (i != k - 1) {
				line[j++] = ' ';
			}
		}
		line[j] = 0;
		say("vayu-frpc: %s %04x: %s\n", way, off, line);
	}
}

/* --------------------------------------------------------------------------------------- */
/* State                                                                                   */
/* --------------------------------------------------------------------------------------- */

struct frpc_arg {
	void *data;
	uint32_t length;
	bool out;
};

struct frpc_in {
	const uint8_t *data;
	uint32_t size;
};

struct frpc_out {
	const void *data;
	uint32_t size;
};

struct frpc_slot {
	vm_offset_t va;			/* kernel virtual address of the packet */
	uint64_t pa;			/* its physical address (below 4 GiB) */
	uint64_t dsp;			/* pa with vayu_frpc_cb in bits 32+ */
	uint64_t ctx;			/* the ctx last used, sequence included */
	bool busy;
};

struct frpc_ring_entry {
	uint64_t ctx;
	uint32_t length;
	int32_t retval;
	uint8_t data[64];
};

struct frpc_file {
	bool used;
	uint8_t virt;			/* 1: a synthesized sysfs file, 0: a fw/sensors.pak file */
	uint32_t ino;
	const uint8_t *data;
	uint32_t size;
	uint32_t pos;
};

struct frpc_dir {
	bool used;
	uint8_t virt;			/* 1: /sys/devices/soc0, 0: a fw/sensors.pak directory */
	uint32_t next;
	char path[FRPC_PATH];
};

struct frpc_pak_entry {
	const uint8_t *path;
	uint32_t path_len;
	uint32_t offset, size, mode;	/* mode 0 file, 1 dir (ref/mksnspak.py:9-12) */
};

static struct vayu_glink *frpc_glink;
static struct vayu_glink_channel *frpc_channel;
static uint32_t frpc_level;		/* vayu_slpi's level, log only */
static uint32_t frpc_mode;		/* vayu_frpc: 1 = serve, 2 = also hex-dump */
static uint32_t frpc_cb = 1;		/* vayu_frpc_cb; 0: plain physical addresses */
static bool frpc_claimed;
static int frpc_smmu = -1;		/* vayu_smmu_claim()'s handle */
static uint32_t frpc_smmu_mode;		/* vayu_frpc_smmu: 0 = legacy bypass, 1 = Stage-1 CB */
static struct {
	bool on;
	uint32_t page, pages, match, context;
	uint32_t old_smr, old_s2cr, old_sctlr;
	uint32_t active_smr;
	vm_offset_t base, second, cb, tables;
} frpc_cb_smmu;
static volatile bool frpc_leaving;	/* vayu_fastrpc_quiesce() */
static bool frpc_running;		/* the run thread is alive (atomic: set before it starts, cleared after its last access) */

static lck_grp_t *frpc_lock_group;
static lck_spin_t frpc_lock;
static bool frpc_lock_ready;

static struct frpc_slot frpc_slot[FRPC_SLOTS];
static uint64_t frpc_seq;		/* our 48-bit sequence (ref/fastrpc.c:51-53) */

static struct frpc_ring_entry frpc_ring[FRPC_RING];
static unsigned frpc_ring_head, frpc_ring_tail;
static uint32_t frpc_rx_count, frpc_rx_dropped, frpc_tx_count, frpc_dumped_tx, frpc_dumped_rx;

/* The packet buffers, allocated once by the run thread. */
static bool frpc_buffers_ok;

/* The file server. Only the run thread touches these. */
static struct frpc_file frpc_file[FRPC_MAX_FILES];
static struct frpc_dir frpc_dir[FRPC_MAX_DIRS];
static struct frpc_pak_entry frpc_pak[FRPC_PAK_MAX];
static uint32_t frpc_pak_count;
static const uint8_t *frpc_pak_data;
static uint64_t frpc_pak_size;

static uint8_t frpc_reply[FRPC_REPLY_BYTES];	/* the encoded output buffers of one answer */
static uint8_t frpc_read_buf[FRPC_MAX_READ];	/* one fread's data */

static uint32_t frpc_requests, frpc_bytes_read, frpc_unmatched, frpc_unsupported;
static uint64_t frpc_last_summary_ns;

/*
 * The platform files hexagonrpcd synthesizes for the sensors PD. The DSP reads them out of
 * /sys/devices/soc0 (hexagonrpcd/rpcd_builder.c:192-196, which maps that directory to the
 * platform's socinfo directory); the values are HYPOTHESES for a vayu and every one served is
 * logged. Newline endings are the sysfs convention.
 */
static const struct {
	const char *path;
	const char *value;
} frpc_virt[] = {
	{ "/sys/devices/soc0/soc_id", "339\n" },
	{ "/sys/devices/soc0/hw_platform", "MTP\n" },
	{ "/sys/devices/soc0/platform_subtype", "Unknown\n" },
	{ "/sys/devices/soc0/platform_subtype_id", "0\n" },
	{ "/sys/devices/soc0/platform_version", "65536\n" },
	{ "/sys/devices/soc0/revision", "2.2\n" },
};
#define FRPC_VIRT_COUNT (sizeof(frpc_virt) / sizeof(frpc_virt[0]))

/* The env bases hexagonrpcd serves (hexagonrpcd/apps_std.c:373-380). */
static const struct {
	const char *name;
	const char *base;
} frpc_env[] = {
	{ "ADSP_LIBRARY_PATH", "/usr/lib/qcom/adsp/" },
	{ "ADSP_AVS_CFG_PATH", "/vendor/etc/acdbdata/" },
};
#define FRPC_ENV_COUNT (sizeof(frpc_env) / sizeof(frpc_env[0]))

/* --------------------------------------------------------------------------------------- */
/* The GLINK thread's side: copy the answer, wake the run thread's poll                    */
/* --------------------------------------------------------------------------------------- */

void
vayu_fastrpc_input(void *context __unused, const uint8_t *data, uint32_t length)
{
	struct frpc_ring_entry *e;
	uint64_t ctx;

	if (data == NULL || length < 16) {
		frpc_rx_dropped++;
		return;
	}
	ctx = get64(data);
	if (ctx == FRPC_PD_NOTIFY_CTX) {	/* a PD exit notification, not an answer (ref/fastrpc.c:56-63) */
		frpc_rx_dropped++;
		return;
	}
	if (!frpc_lock_ready) {			/* (the channel can open before the run thread starts) */
		frpc_rx_dropped++;
		return;
	}
	lck_spin_lock(&frpc_lock);
	if (frpc_ring_head - frpc_ring_tail >= FRPC_RING) {
		frpc_rx_dropped++;
		lck_spin_unlock(&frpc_lock);
		return;
	}
	e = &frpc_ring[frpc_ring_head % FRPC_RING];
	e->ctx = ctx;
	e->length = length;
	e->retval = (int32_t)get32(data + 8);
	memcpy(e->data, data, length < sizeof(e->data) ? length : sizeof(e->data));
	frpc_ring_head++;
	frpc_rx_count++;
	lck_spin_unlock(&frpc_lock);
	wakeup((caddr_t)(void *)&frpc_ring);	/* (the run thread polls; the wake is a courtesy) */
}

/* --------------------------------------------------------------------------------------- */
/* The packet: one physically contiguous buffer per invoke, below 4 GiB                    */
/* --------------------------------------------------------------------------------------- */

static void
frpc_buffers_free(void)
{
	for (unsigned i = 0; i < FRPC_SLOTS; i++) {
		if (frpc_slot[i].va != 0) {
			kmem_free(kernel_map, frpc_slot[i].va, FRPC_BUF_SIZE);
			frpc_slot[i].va = 0;
			frpc_slot[i].pa = 0;
			frpc_slot[i].dsp = 0;
			frpc_slot[i].busy = false;
		}
	}
	frpc_buffers_ok = false;
}

static bool
frpc_buffers_alloc(void)
{
	for (unsigned i = 0; i < FRPC_SLOTS; i++) {
		uint64_t pa = 0;
		vm_offset_t va = 0;
		bool low = false;

		/* The SDSP's DMA is masked to 32 bits (ref/fastrpc.c:2391, 2510): try again if the
		 * physical allocator hands out memory above 4 GiB. */
		for (unsigned attempt = 0; attempt < 4 && !low; attempt++) {
			/* max_pnum: the last page frame below 4 GiB */
			if (kmem_alloc_contig(kernel_map, &va, FRPC_BUF_SIZE, FRPC_PAGE - 1, 0xfffff, 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				say("vayu-frpc: no physically contiguous memory for packet %u (try %u)\n",
				    i, attempt + 1);
				IOSleep(10);
				continue;
			}
			pa = kvtophys(va);
			if (pa != 0 && pa + FRPC_BUF_SIZE <= 0x100000000ULL) {
				low = true;
			} else {
				say("vayu-frpc: packet %u landed at %#llx, above 4 GiB: freed\n", i,
				    (unsigned long long)pa);
				kmem_free(kernel_map, va, FRPC_BUF_SIZE);
				va = 0;
			}
		}
		if (!low) {
			say("vayu-frpc: no packet memory below 4 GiB for packet %u\n", i);
			frpc_buffers_free();
			return false;
		}
		frpc_slot[i].va = va;
		frpc_slot[i].pa = pa;
		frpc_slot[i].dsp = pa | ((uint64_t)frpc_cb << 32);
		frpc_slot[i].busy = false;
		say("vayu-frpc: packet %u: %u KB at physical %#llx, DSP address %#llx\n", i,
		    FRPC_BUF_SIZE >> 10, (unsigned long long)pa, (unsigned long long)frpc_slot[i].dsp);
	}
	frpc_buffers_ok = true;
	return true;
}

static inline uint32_t
frpc_mmio_rd(vm_offset_t addr)
{
	uint32_t v = *(volatile uint32_t *)addr;

	frpc_barrier();
	return v;
}

static inline void
frpc_mmio_wr(vm_offset_t addr, uint32_t v)
{
	frpc_barrier();
	*(volatile uint32_t *)addr = v;
	frpc_barrier();
}

static void
frpc_cache_clean_inv(vm_offset_t va, vm_size_t len)
{
#if defined(__arm64__) || defined(__aarch64__)
	vm_offset_t start = va & ~(vm_offset_t)63;
	vm_offset_t end = (va + len + 63) & ~(vm_offset_t)63;

	for (vm_offset_t line = start; line < end; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" : : : "memory");
#else
	(void)va;
	(void)len;
	frpc_barrier();
#endif
}

static void
frpc_smmu_cb_faults(const char *when)
{
	uint32_t fsr, sgfsr;
	uint64_t far;

	if (!frpc_cb_smmu.on || frpc_cb_smmu.cb == 0 || frpc_cb_smmu.base == 0) {
		return;
	}
	fsr = frpc_mmio_rd(frpc_cb_smmu.cb + FRPC_SMMU_CB_FSR);
	sgfsr = frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SGFSR);
	if ((fsr & FRPC_SMMU_FSR_ALL) == 0 && sgfsr == 0) {
		say("vayu-frpc: smmu-cb (%s): clean (ctx %u fsr %#x sgfsr 0)\n", when, frpc_cb_smmu.context, fsr);
		return;
	}
	far = ((uint64_t)frpc_mmio_rd(frpc_cb_smmu.cb + FRPC_SMMU_CB_FAR + 4) << 32) |
	    frpc_mmio_rd(frpc_cb_smmu.cb + FRPC_SMMU_CB_FAR);
	say("vayu-frpc: smmu-cb (%s): FAULT ctx %u fsr %#x far %#llx fsynr0 %#x sgfsr %#x sgfsynr1 %#x\n",
	    when, frpc_cb_smmu.context, fsr, (unsigned long long)far,
	    frpc_mmio_rd(frpc_cb_smmu.cb + FRPC_SMMU_CB_FSYNR0), sgfsr,
	    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SGFSYNR1));
}

static bool
frpc_smmu_cb_up(void)
{
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts;
	uint32_t match = ~0u, ctx = ~0u, old_smr = 0, old_s2cr = 0, old_sctlr = 0;
	vm_offset_t second_va = 0, cb_va = 0, tables = 0;
	uint64_t *root, *second, *third, table_root;
	uint32_t sees_masked, sees_exact, sees_used = 0;
	bool smr_ok = false;

	if (frpc_tbu_mode != 0) {
		vm_offset_t gcc = ml_io_map(FRPC_GCC_TBU2_GDSCR & ~(vm_offset_t)0xfffu, 0x1000);
		if (gcc != 0) {
			uint32_t off = (uint32_t)(FRPC_GCC_TBU2_GDSCR & 0xfffu);
			uint32_t gdsc = frpc_mmio_rd(gcc + off);
			if ((gdsc & FRPC_GDSC_PWR_ON) == 0u) {
				frpc_mmio_wr(gcc + off, gdsc & ~FRPC_GDSC_SW_COLLAPSE);
				for (unsigned w = 0; w < 100u && (frpc_mmio_rd(gcc + off) & FRPC_GDSC_PWR_ON) == 0u; w++) {
					IOSleep(1);
				}
				say("vayu-frpc: smmu-cb: ANOC2 TBU GDSC %#x -> %#x\n", gdsc, frpc_mmio_rd(gcc + off));
			}
		}
	}
	lck_mtx_lock(&hakios_smmu_lock);
	if (frpc_cb_smmu.base == 0) {
		frpc_cb_smmu.base = ml_io_map(FRPC_SMMU_PHYS, 0x2000);
	}
	if (frpc_cb_smmu.base == 0) {
		lck_mtx_unlock(&hakios_smmu_lock);
		say("vayu-frpc: smmu-cb: failed to map apps SMMU at %#lx\n", (unsigned long)FRPC_SMMU_PHYS);
		return false;
	}
	scr0 = frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SCR0);
	idr0 = frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_IDR0);
	idr1 = frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_IDR1);
	matches = idr0 & 0xffu;
	contexts = idr1 & 0xffu;
	say("vayu-frpc: smmu-cb: scr0 %#x idr0 %#x idr1 %#x (%u SMRs, %u contexts)\n",
	    scr0, idr0, idr1, matches, contexts);
	if (scr0 & (1u << 3)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		say("vayu-frpc: smmu-cb: EXIDS=1 unsupported\n");
		return false;
	}
	frpc_cb_smmu.page = (idr1 >> 31) ? 0x10000u : 0x1000u;
	frpc_cb_smmu.pages = 2u << ((idr1 >> 28) & 7u);

	for (uint32_t n = 0; n < matches && FRPC_SMMU_SMR(n) < 0xc00u; n++) {
		uint32_t smr = frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(n));
		uint32_t s2cr = frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(n));
		if (smr >> 31) {
			uint32_t st = smr & 0x7fffu, mk = (smr >> 16) & 0x7fffu;
			if (((s2cr >> 16) & 3u) == 0u) {
				used[s2cr & 0xffu] = true;
			}
			if (((st ^ FRPC_SID) & ~(mk | FRPC_SID_MASK)) == 0) {
				lck_mtx_unlock(&hakios_smmu_lock);
				say("vayu-frpc: smmu-cb: SMR %u already covers %#x/%#x (smr %#x s2cr %#x); leaving alone\n",
				    n, FRPC_SID, FRPC_SID_MASK, smr, s2cr);
				return false;
			}
		} else if (match == ~0u) {
			match = n;
			old_smr = smr;
			old_s2cr = s2cr;
		}
	}
	if (match == ~0u) {
		lck_mtx_unlock(&hakios_smmu_lock);
		say("vayu-frpc: smmu-cb: no free SMR\n");
		return false;
	}
	for (uint32_t c = 0; c < contexts && c < 256u; c++) {
		vm_offset_t cand;
		uint32_t sctlr;
		if (used[c]) {
			continue;
		}
		cand = ml_io_map(FRPC_SMMU_PHYS + (uint64_t)(frpc_cb_smmu.pages + c) * frpc_cb_smmu.page, 0x1000);
		if (cand == 0) {
			continue;
		}
		sctlr = frpc_mmio_rd(cand + FRPC_SMMU_CB_SCTLR);
		if ((sctlr & 1u) == 0) {
			ctx = c;
			cb_va = cand;
			old_sctlr = sctlr;
			break;
		}
	}
	if (ctx == ~0u || cb_va == 0) {
		lck_mtx_unlock(&hakios_smmu_lock);
		say("vayu-frpc: smmu-cb: no free inactive context bank\n");
		return false;
	}
	second_va = ml_io_map(FRPC_SMMU_PHYS + frpc_cb_smmu.page, 0x1000);
	if (second_va == 0) {
		lck_mtx_unlock(&hakios_smmu_lock);
		say("vayu-frpc: smmu-cb: failed to map GR1\n");
		return false;
	}
	if (kmem_alloc(kernel_map, &tables, 3 * FRPC_PAGE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		lck_mtx_unlock(&hakios_smmu_lock);
		say("vayu-frpc: smmu-cb: failed to allocate 3-page Stage-1 table\n");
		return false;
	}
	root = (uint64_t *)tables;
	second = (uint64_t *)(tables + FRPC_PAGE);
	third = (uint64_t *)(tables + 2 * FRPC_PAGE);
	root[(FRPC_IOVA_BASE >> 30) & 0x1ffu] = kvtophys((vm_offset_t)second) | 3ull;
	second[(FRPC_IOVA_BASE >> 21) & 0x1ffu] = kvtophys((vm_offset_t)third) | 3ull;
	for (unsigned s = 0; s < FRPC_SLOTS; s++) {
		unsigned base_idx = (unsigned)((FRPC_IOVA_BASE >> 12) & 0x1ffu) + s * (FRPC_BUF_SIZE / FRPC_PAGE);
		for (unsigned pg = 0; pg < FRPC_BUF_SIZE / FRPC_PAGE; pg++) {
			third[base_idx + pg] = kvtophys(frpc_slot[s].va + (vm_offset_t)pg * FRPC_PAGE) | FRPC_SMMU_PTE;
		}
	}
	frpc_cache_clean_inv(tables, 3 * FRPC_PAGE);
	{
		uint64_t tpa = kvtophys(tables);
		if (tpa == 0 || (tpa & FRPC_PTE_PA_MASK) != tpa) {
			say("vayu-frpc: smmu-cb: invalid tables PA %#llx\n", (unsigned long long)tpa);
			kmem_free(kernel_map, tables, 3 * FRPC_PAGE);
			lck_mtx_unlock(&hakios_smmu_lock);
			return false;
		}
		table_root = tpa | ((uint64_t)ctx << 48);
	}

	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_SCTLR, 0);
	frpc_mmio_wr(second_va + FRPC_SMMU_CBA2R(ctx), FRPC_SMMU_CBA2R_64_BIT);
	frpc_mmio_wr(second_va + FRPC_SMMU_CBAR(ctx), FRPC_SMMU_CBAR_STAGE_1);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_TCR2, FRPC_SMMU_TCR2);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_TCR, FRPC_SMMU_TCR_39_BITS);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_TTBR0, (uint32_t)table_root);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_TTBR1, 0);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_TTBR1 + 4, 0);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_MAIR0, FRPC_SMMU_MAIR0);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_MAIR1, 0);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_FSR, FRPC_SMMU_FSR_ALL);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_TLBIASID, ctx);
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; frpc_mmio_rd(cb_va + FRPC_SMMU_CB_TLBSTATUS) & 1u; ms++) {
		if (ms >= 100u) {
			say("vayu-frpc: smmu-cb: TLBSYNC timed out\n");
			frpc_mmio_wr(cb_va + FRPC_SMMU_CB_SCTLR, old_sctlr);
			kmem_free(kernel_map, tables, 3 * FRPC_PAGE);
			lck_mtx_unlock(&hakios_smmu_lock);
			return false;
		}
		IOSleep(1);
	}
	frpc_mmio_wr(cb_va + FRPC_SMMU_CB_SCTLR, FRPC_SMMU_SCTLR_ON);

	{
		uint32_t exact_cb = (frpc_cb & 0xfu) != 0u ? (frpc_cb & 0xfu) : 1u;
		bool cb_regs_ok = (frpc_mmio_rd(cb_va + FRPC_SMMU_CB_SCTLR) & 1u) != 0 &&
		    (frpc_mmio_rd(second_va + FRPC_SMMU_CBAR(ctx)) & 0x30000u) == (FRPC_SMMU_CBAR_STAGE_1 & 0x30000u) &&
		    frpc_mmio_rd(cb_va + FRPC_SMMU_CB_TTBR0) == (uint32_t)table_root &&
		    frpc_mmio_rd(cb_va + FRPC_SMMU_CB_TTBR0 + 4) == (uint32_t)(table_root >> 32);
		sees_masked = (1u << 31) | ((uint32_t)(FRPC_SID_MASK & 0x7fffu) << 16) | (FRPC_SID & 0x7fffu);
		sees_exact = (1u << 31) | ((FRPC_SID | exact_cb) & 0x7fffu);
		frpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match), ctx);
		frpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_SMR(match), sees_masked);
		if (cb_regs_ok &&
		    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)) == sees_masked &&
		    (frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)) & 0x300ffu) == ctx) {
			smr_ok = true;
			sees_used = sees_masked;
		} else {
			say("vayu-frpc: smmu-cb: masked SMR %#x readback smr=%#x s2cr=%#x; retrying exact SID %#x\n",
			    sees_masked, frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)),
			    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)), sees_exact);
			frpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match), ctx);
			frpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_SMR(match), sees_exact);
			if (cb_regs_ok &&
			    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)) == sees_exact &&
			    (frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)) & 0x300ffu) == ctx) {
				smr_ok = true;
				sees_used = sees_exact;
			}
		}
	}
	if (!smr_ok) {
		say("vayu-frpc: smmu-cb: FAILED readback smr=%#x s2cr=%#x sctlr=%#x ttbr0=%#x; restoring\n",
		    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)),
		    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)),
		    frpc_mmio_rd(cb_va + FRPC_SMMU_CB_SCTLR),
		    frpc_mmio_rd(cb_va + FRPC_SMMU_CB_TTBR0));
		frpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_SMR(match), old_smr);
		frpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match), old_s2cr);
		frpc_mmio_wr(cb_va + FRPC_SMMU_CB_SCTLR, old_sctlr);
		kmem_free(kernel_map, tables, 3 * FRPC_PAGE);
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	frpc_cb_smmu.match = match;
	frpc_cb_smmu.context = ctx;
	frpc_cb_smmu.old_smr = old_smr;
	frpc_cb_smmu.old_s2cr = old_s2cr;
	frpc_cb_smmu.old_sctlr = old_sctlr;
	frpc_cb_smmu.active_smr = sees_used;
	frpc_cb_smmu.second = second_va;
	frpc_cb_smmu.cb = cb_va;
	frpc_cb_smmu.tables = tables;
	frpc_cb_smmu.on = true;
	lck_mtx_unlock(&hakios_smmu_lock);

	for (unsigned s = 0; s < FRPC_SLOTS; s++) {
		uint64_t iova = FRPC_IOVA_BASE + (uint64_t)s * FRPC_BUF_SIZE;
		frpc_slot[s].dsp = iova | ((uint64_t)frpc_cb << 32);
		say("vayu-frpc: smmu-cb: packet %u pa %#llx -> IOVA %#llx (DSP %#llx)\n", s,
		    (unsigned long long)frpc_slot[s].pa, (unsigned long long)iova,
		    (unsigned long long)frpc_slot[s].dsp);
	}
	say("vayu-frpc: smmu-cb: ACTIVE SMR %u (%#x) -> Stage-1 context %u (ttbr0 %#llx, 128 KB mapped)\n",
	    match, sees_used, ctx, (unsigned long long)(table_root & 0x0000fffffffff000ull));
	return true;
}

static void
frpc_smmu_cb_down(void)
{
	if (!frpc_cb_smmu.on) {
		return;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	frpc_smmu_cb_faults("release");
	frpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_SMR(frpc_cb_smmu.match), frpc_cb_smmu.old_smr);
	frpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_S2CR(frpc_cb_smmu.match), frpc_cb_smmu.old_s2cr);
	frpc_mmio_wr(frpc_cb_smmu.cb + FRPC_SMMU_CB_SCTLR, frpc_cb_smmu.old_sctlr);
	if (frpc_cb_smmu.tables != 0) {
		kmem_free(kernel_map, frpc_cb_smmu.tables, 3 * FRPC_PAGE);
		frpc_cb_smmu.tables = 0;
	}
	frpc_cb_smmu.on = false;
	lck_mtx_unlock(&hakios_smmu_lock);
	say("vayu-frpc: smmu-cb: SMR %u and context %u restored\n", frpc_cb_smmu.match, frpc_cb_smmu.context);
}

/* --------------------------------------------------------------------------------------- */
/* Invoke                                                                                  */
/* --------------------------------------------------------------------------------------- */

static bool
frpc_slot_get(unsigned *index)
{
	lck_spin_lock(&frpc_lock);
	for (unsigned i = 0; i < FRPC_SLOTS; i++) {
		if (!frpc_slot[i].busy) {
			frpc_slot[i].busy = true;
			*index = i;
			lck_spin_unlock(&frpc_lock);
			return true;
		}
	}
	lck_spin_unlock(&frpc_lock);
	return false;
}

static void
frpc_slot_put(unsigned index)
{
	lck_spin_lock(&frpc_lock);
	frpc_slot[index].busy = false;
	lck_spin_unlock(&frpc_lock);
}

static void
frpc_summary(void)
{
	uint64_t now = frpc_now_ns();
	unsigned files = 0, dirs = 0;

	if (frpc_last_summary_ns == 0) {
		frpc_last_summary_ns = now;
		return;
	}
	if (now - frpc_last_summary_ns < 30000000000ULL) {
		return;
	}
	frpc_last_summary_ns = now;
	for (unsigned i = 0; i < FRPC_MAX_FILES; i++) {
		if (frpc_file[i].used) {
			files++;
		}
	}
	for (unsigned i = 0; i < FRPC_MAX_DIRS; i++) {
		if (frpc_dir[i].used) {
			dirs++;
		}
	}
	say("vayu-frpc: 30 s: %u request(s), %u byte(s) read, %u open file(s), %u open dir(s), "
	    "%u tx / %u rx frame(s), %u dropped, %u answer(s) nobody waited for\n", frpc_requests,
	    frpc_bytes_read, files, dirs, frpc_tx_count, frpc_rx_count, frpc_rx_dropped, frpc_unmatched);
}

/*
 * Wait for the answer with our ctx and sequence. The ring is filled by the GLINK thread; only
 * this thread consumes it. Returns false on timeout (timeout_ms == 0: no timeout) or when
 * vayu_fastrpc_quiesce() was called.
 */
static bool
frpc_wait(struct frpc_slot *slot, uint32_t timeout_ms, int32_t *retval)
{
	uint64_t start = frpc_now_ns();

	for (;;) {
		bool found = false;
		uint8_t rx[40];
		uint32_t rx_len = 0;
		int32_t rv = -1;

		lck_spin_lock(&frpc_lock);
		for (unsigned i = frpc_ring_tail; i != frpc_ring_head; i++) {
			struct frpc_ring_entry *e = &frpc_ring[i % FRPC_RING];

			/* id (15:8) and sequence (63:16), not the PD nibble (ref/fastrpc.c:2728-2754) */
			if ((e->ctx & ~0xffULL) == (slot->ctx & ~0xffULL)) {
				frpc_unmatched += i - frpc_ring_tail;	/* not ours: gone */
				rv = e->retval;
				rx_len = e->length < sizeof(rx) ? e->length : (uint32_t)sizeof(rx);
				memcpy(rx, e->data, rx_len);
				frpc_ring_tail = i + 1;
				found = true;
				break;
			}
		}
		lck_spin_unlock(&frpc_lock);
		if (found) {
			*retval = rv;
			if (frpc_mode >= 2 && frpc_dumped_rx < 16) {	/* (dumped here, not on the GLINK thread) */
				frpc_dumped_rx++;
				frpc_hexdump("rx", rx, rx_len);
			}
			return true;
		}
		if (frpc_leaving) {
			return false;
		}
		if (timeout_ms != 0 && frpc_now_ns() - start >= (uint64_t)timeout_ms * 1000000ULL) {
			return false;
		}
		frpc_summary();
		IOSleep(1);
	}
}

/*
 * One FastRPC invoke: args[0 .. nargs) are the scalars in order, all input buffers first and
 * then the output buffers (ref/fastrpc.c:1092-1192, 1225-1240). The packet layout, the DSP
 * addresses and the copy-back follow ref/fastrpc.c exactly; see the file comment.
 */
static int32_t
frpc_invoke(uint32_t handle, uint32_t sc, const struct frpc_arg *args, uint32_t nargs, uint32_t timeout_ms)
{
	uint64_t metalen, off, pkt_size;
	uint32_t offsets[FRPC_MAX_ARGS];
	struct fastrpc_msg msg;
	struct frpc_slot *slot;
	unsigned index;
	int32_t retval = -1;
	int err;

	if (nargs > FRPC_MAX_ARGS) {
		say("vayu-frpc: invoke with %u arguments refused\n", nargs);
		return -1;
	}
	if (frpc_glink == NULL || frpc_channel == NULL || !frpc_buffers_ok) {
		return -1;
	}
	if (!frpc_slot_get(&index)) {
		say("vayu-frpc: both packets are busy; invoke (handle %u) dropped\n", handle);
		return -1;
	}
	slot = &frpc_slot[index];

	/* 40 bytes of metadata per scalar plus the fixed tail (ref/fastrpc.c:1009-1021). */
	metalen = (uint64_t)FRPC_META_PER * nargs + FRPC_META_FIXED;
	off = (metalen + (FRPC_ALIGN - 1)) & ~(uint64_t)(FRPC_ALIGN - 1);
	for (uint32_t i = 0; i < nargs; i++) {
		offsets[i] = 0;
		if (args[i].length == 0) {
			continue;
		}
		off = (off + (FRPC_ALIGN - 1)) & ~(uint64_t)(FRPC_ALIGN - 1);
		offsets[i] = (uint32_t)off;
		off += args[i].length;
	}
	pkt_size = off;
	if (pkt_size > FRPC_BUF_SIZE) {
		say("vayu-frpc: invoke (handle %u, sc %#x) needs %llu bytes: too large\n", handle, sc,
		    (unsigned long long)pkt_size);
		frpc_slot_put(index);
		return -1;
	}

	{
		uint8_t *base = (uint8_t *)slot->va;
		uint64_t dsp = slot->dsp;

		memset(base, 0, (size_t)pkt_size);
		for (uint32_t i = 0; i < nargs; i++) {
			uint32_t len = args[i].length;
			uint64_t pv = dsp + offsets[i];

			/* rpra[i] = {pv, len}: pv is OUR virtual address of the argument, as upstream
			 * puts it (ref/fastrpc.c:1163 rpra[i].buf.pv = args - offset); the DSP finds the
			 * bytes through phy_page[i] (DSP address, page-aligned) + (pv & page offset). */
			put64(base + 16 * i, len != 0 ? (uint64_t)(slot->va + offsets[i]) : 0);
			put64(base + 16 * i + 8, len);
			/* invoke_buf[i] = {num, pgidx} (ref/fastrpc.c:1127-1130). */
			put32(base + 16 * nargs + 8 * i, len != 0 ? 1 : 0);
			put32(base + 16 * nargs + 8 * i + 4, i);
			if (len != 0) {
				uint64_t first = pv >> 12;
				uint64_t last = (pv + len - 1) >> 12;

				/* phy_page[i] = {page-aligned address, pages spanned}
				 * (ref/fastrpc.c:1166-1173). */
				put64(base + 24 * nargs + 16 * i, pv & ~(uint64_t)(FRPC_PAGE - 1));
				put64(base + 24 * nargs + 16 * i + 8, (last - first + 1) * FRPC_PAGE);
			}
			if (!args[i].out && len != 0) {
				memcpy(base + offsets[i], args[i].data, len);
			}
		}
		/* fdlist[16], crclist[64] and the poll word stay zero: no fds, no CRC, no poll. */
	}

	slot->ctx = ((frpc_seq + 1) << 16) | ((uint64_t)(index + 1) << 8) | FRPC_PD;
	frpc_seq++;

	memset(&msg, 0, sizeof(msg));
	msg.client_id = FRPC_CLIENT_ID;
	msg.tid = FRPC_TID;
	msg.ctx = slot->ctx;
	msg.handle = handle;
	msg.sc = sc;
	msg.addr = slot->dsp;
	msg.size = (pkt_size + FRPC_PAGE - 1) & ~(uint64_t)(FRPC_PAGE - 1);

	if (frpc_cb_smmu.on) {
		frpc_cache_clean_inv(slot->va, (vm_size_t)msg.size);
	} else {
		frpc_barrier();			/* the DSP must see every byte first */
	}
	if (frpc_mode >= 2 && frpc_dumped_tx < 16) {
		frpc_dumped_tx++;
		frpc_hexdump("tx", (const uint8_t *)&msg, sizeof(msg));
	}
	frpc_tx_count++;
	err = vayu_glink_send(frpc_glink, frpc_channel, &msg, sizeof(msg));
	if (err != 0) {		/* vayu_glink_send: 0 or an errno (EMSGSIZE is 40 = sizeof(msg)!) */
		say("vayu-frpc: GLINK refused a %u-byte message (handle %u, sc %#x): %d\n",
		    (uint32_t)sizeof(msg), handle, sc, err);
		frpc_slot_put(index);
		return -1;
	}

	if (!frpc_wait(slot, timeout_ms, &retval)) {
		if (frpc_leaving) {
			say("vayu-frpc: quiesced while waiting for handle %u sc %#x\n", handle, sc);
		} else {
			say("vayu-frpc: no answer for handle %u sc %#x after %u ms\n", handle, sc, timeout_ms);
			frpc_smmu_cb_faults("timeout");
		}
		frpc_slot_put(index);
		return -1;
	}
	if (frpc_cb_smmu.on) {
		frpc_cache_clean_inv(slot->va, (vm_size_t)msg.size);
	} else {
		frpc_barrier();			/* and we must see every byte it wrote */
	}

	{
		uint8_t *base = (uint8_t *)slot->va;

		for (uint32_t i = 0; i < nargs; i++) {
			if (args[i].out && args[i].length != 0) {
				/* fastrpc_put_args: the outputs live in the same packet
				 * (ref/fastrpc.c:1225-1240). */
				memcpy(args[i].data, base + offsets[i], args[i].length);
			}
		}
	}
	frpc_slot_put(index);
	return retval;
}

/* --------------------------------------------------------------------------------------- */
/* The buffer sequence of the reverse protocol (hexagonrpcd/iobuffer.c)                     */
/* --------------------------------------------------------------------------------------- */

/* Decode n buffers out of a request's byte sequence: u32 length, pad to 8, bytes. A zero-size
 * buffer has no padding of its own and the next length follows at once
 * (hexagonrpcd/iobuffer.c:130-192: the alignment is only consumed before data). */
static bool
frpc_decode_inbufs(uint32_t n, const uint8_t *blob, uint32_t blob_len, struct frpc_in *in, uint32_t max)
{
	uint32_t pos = 0;

	if (n > max) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		uint32_t size;

		if (blob_len - pos < 4) {
			return false;
		}
		size = get32(blob + pos);
		pos += 4;
		in[i].data = blob + pos;
		in[i].size = size;
		if (size == 0) {
			continue;
		}
		while ((pos & 7) != 0) {
			if (pos >= blob_len) {
				return false;
			}
			pos++;
		}
		if (size > blob_len - pos) {
			return false;
		}
		in[i].data = blob + pos;
		pos += size;
	}
	return true;
}

/* Size of the encoded sequence, with no padding around a zero-size buffer and none after the
 * last buffer (hexagonrpcd/iobuffer.c:194-228 as its encoder actually writes it). */
static uint32_t
frpc_outbufs_size(uint32_t n, const struct frpc_out *out)
{
	uint32_t pos = 0;

	for (uint32_t i = 0; i < n; i++) {
		pos += 4;
		if (out[i].size != 0) {
			while ((pos & 7) != 0) {
				pos++;
			}
			pos += out[i].size;
		}
	}
	return pos;
}

/* Encode n buffers: u32 length, pad to 8, bytes (hexagonrpcd/iobuffer.c:194-228). */
static bool
frpc_encode_outbufs(uint32_t n, const struct frpc_out *out, uint8_t *to, uint32_t cap, uint32_t *length)
{
	uint32_t pos = 0;

	for (uint32_t i = 0; i < n; i++) {
		if (cap - pos < 4) {
			return false;
		}
		put32(to + pos, out[i].size);
		pos += 4;
		if (out[i].size == 0) {
			continue;
		}
		while ((pos & 7) != 0) {
			if (pos >= cap) {
				return false;
			}
			to[pos++] = 0;
		}
		if (out[i].size > cap - pos) {
			return false;
		}
		memcpy(to + pos, out[i].data, out[i].size);
		pos += out[i].size;
	}
	*length = pos;
	return true;
}

/* --------------------------------------------------------------------------------------- */
/* fw/sensors.pak                                                                          */
/* --------------------------------------------------------------------------------------- */

static bool
frpc_pak_parse(const uint8_t *data, uint64_t size)
{
	uint32_t count;

	if (size < 16 || memcmp(data, "SNSPAK1\0", 8) != 0) {
		return false;
	}
	count = get32(data + 8);
	if (count > FRPC_PAK_MAX) {
		say("vayu-frpc: fw/sensors.pak has %u entries: only %u are kept\n", count, FRPC_PAK_MAX);
		count = FRPC_PAK_MAX;
	}
	if (size < 16 + (uint64_t)count * 208) {
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = data + 16 + (uint64_t)i * 208;
		uint32_t plen = 0;

		while (plen < 192 && e[plen] != 0) {
			plen++;
		}
		if (plen == 0 || plen == 192) {
			continue;
		}
		frpc_pak[i].path = e;
		frpc_pak[i].path_len = plen;
		frpc_pak[i].offset = get32(e + 192);
		frpc_pak[i].size = get32(e + 196);
		frpc_pak[i].mode = get32(e + 200);
		if ((uint64_t)frpc_pak[i].offset + frpc_pak[i].size > size) {
			say("vayu-frpc: fw/sensors.pak entry %u points outside the file; dropped\n", i);
			frpc_pak[i].path = NULL;
		}
	}
	frpc_pak_count = count;
	return true;
}

static int frpc_pak_find(const char *path);	/* below; the load's summary asks it */

static void
frpc_pak_load(void)
{
	uint64_t size = 0;

	frpc_pak_data = hakios_image_file("fw", "sensors.pak", &size, NULL);
	frpc_pak_size = size;
	if (frpc_pak_data == NULL || size == 0) {
		say("vayu-frpc: no fw/sensors.pak: only the synthesized files are served\n");
		frpc_pak_data = NULL;
		return;
	}
	if (!frpc_pak_parse(frpc_pak_data, frpc_pak_size)) {
		say("vayu-frpc: fw/sensors.pak (%llu bytes) is not the SNSPAK1 format of ref/mksnspak.py\n",
		    (unsigned long long)frpc_pak_size);
		frpc_pak_data = NULL;
		frpc_pak_count = 0;
		return;
	}
	say("vayu-frpc: fw/sensors.pak: %llu bytes, %u entries\n", (unsigned long long)frpc_pak_size,
	    frpc_pak_count);
	{
		/* The paths the DSP must find for the registry to come up; the first ENOENT of one
		 * of these is the thing to look at after the run. */
		static const char *const key[] = {
			"/mnt/vendor/persist/sensors/registry/registry",
			"/mnt/vendor/persist/sensors/registry/registry/lsm6dso_0",
			"/vendor/etc/sensors/config",
			"/vendor/etc/sensors/config/sm8150_lsm6dso_0.json",
			"/vendor/etc/sensors/sns_reg_config",
		};

		for (unsigned i = 0; i < sizeof(key) / sizeof(key[0]); i++) {
			say("vayu-frpc: pak %s: %s\n", key[i],
			    frpc_pak_find(key[i]) >= 0 ? "present" : "MISSING");
		}
	}
}

static int
frpc_pak_exact(const char *path)
{
	size_t n = strlen(path);

	if (frpc_pak_data == NULL) {
		return -1;
	}
	for (uint32_t i = 0; i < frpc_pak_count; i++) {
		if (frpc_pak[i].path != NULL && frpc_pak[i].path_len == n &&
		    memcmp(frpc_pak[i].path, path, n) == 0) {
			return (int)i;
		}
	}
	return -1;
}

/*
 * The same file under the two registry prefixes: the pak may have been built with either
 * (ref/hexagonrpc/hexagonrpcd/rpcd_builder.c:159-169 maps the same tree at /persist and
 * /mnt/vendor/persist).
 */
static int
frpc_pak_find(const char *path)
{
	char alt[FRPC_PATH];
	int i;

	i = frpc_pak_exact(path);
	if (i >= 0) {
		return i;
	}
	if (strncmp(path, "/mnt/vendor/persist/", 20) == 0) {
		frpc_copy(alt, sizeof(alt), path + 11);		/* "/mnt/vendor" is 11 characters */
		return frpc_pak_exact(alt);
	}
	if (strncmp(path, "/persist/", 9) == 0) {
		snprintf(alt, sizeof(alt), "/mnt/vendor%s", path);
		return frpc_pak_exact(alt);
	}
	if (strncmp(path, "/system/vendor/", 15) == 0) {
		/* hexagonrpcd serves /vendor and /system/vendor for the same tree
		 * (rpcd_builder.c:171-183); the pak keeps the /vendor names. */
		snprintf(alt, sizeof(alt), "/vendor/%s", path + 15);
		return frpc_pak_exact(alt);
	}
	return -1;
}

static int
frpc_virt_find(const char *path)
{
	for (unsigned i = 0; i < FRPC_VIRT_COUNT; i++) {
		if (strcmp(path, frpc_virt[i].path) == 0) {
			return (int)i;
		}
	}
	return -1;
}

static const char *
frpc_env_base(const char *env)
{
	for (unsigned i = 0; i < FRPC_ENV_COUNT; i++) {
		if (strcmp(env, frpc_env[i].name) == 0) {
			return frpc_env[i].base;
		}
	}
	return NULL;
}

/*
 * Full path the file server should look at. An absolute path is used as it is; a relative one
 * is joined to the base the DSP named (hexagonrpcd/apps_std.c:175-191). An unknown env is
 * logged and treated as "/" so the request still shows up in the log.
 */
static void
frpc_resolve(const char *env, const char *path, const char *relative_base, char *full, size_t cap)
{
	const char *base;

	if (path[0] == '/') {
		frpc_copy(full, cap, path);
		return;
	}
	base = relative_base != NULL ? relative_base : frpc_env_base(env);
	if (base == NULL) {
		say("vayu-frpc: relative path \"%s\" with unknown env \"%s\": trying it as absolute\n",
		    path, env);
		base = "/";
	}
	if (base[0] != 0 && base[strlen(base) - 1] == '/') {
		snprintf(full, cap, "%s%s", base, path);
	} else {
		snprintf(full, cap, "%s/%s", base, path);
	}
}

/* For opendir, whose paths hexagonrpcd resolves against its root (apps_std.c:223). */
static void
frpc_resolve_abs(const char *path, char *full, size_t cap)
{
	if (path[0] == '/') {
		frpc_copy(full, cap, path);
	} else {
		snprintf(full, cap, "/%s", path);
	}
}

/* Strip one trailing slash (but not the root's). */
static void
frpc_trim_slash(char *path)
{
	size_t n = strlen(path);

	while (n > 1 && path[n - 1] == '/') {
		path[--n] = 0;
	}
}

/*
 * A path lookup for fopen/stat: first the env-joined (or base-joined) form, then, for a
 * relative path that missed, the virtual root's "/path". The DSP does not always name its
 * registry files under ADSP_LIBRARY_PATH; hexagonrpcd's virtual root also carries them at "/".
 * full is the path that hit (or the env-joined one when nothing did), for the log.
 */
static int
frpc_pak_find_resolved(const char *env, const char *path, const char *relative_base, char *full,
    size_t cap)
{
	char alt[FRPC_PATH];
	int e;

	frpc_resolve(env, path, relative_base, full, cap);
	frpc_trim_slash(full);
	e = frpc_pak_find(full);
	if (e >= 0 || path[0] == '/') {
		return e;
	}
	snprintf(alt, sizeof(alt), "/%s", path);
	frpc_trim_slash(alt);
	e = frpc_pak_find(alt);
	if (e >= 0) {
		frpc_copy(full, cap, alt);
	}
	return e;
}

/* --------------------------------------------------------------------------------------- */
/* The file and directory tables                                                           */
/* --------------------------------------------------------------------------------------- */

static struct frpc_file *
frpc_file_get(uint32_t fd)
{
	if (fd == 0 || fd > FRPC_MAX_FILES) {
		return NULL;
	}
	if (!frpc_file[fd - 1].used) {
		return NULL;
	}
	return &frpc_file[fd - 1];
}

static struct frpc_dir *
frpc_dir_get(uint64_t handle)
{
	uint64_t index;

	if (handle < FRPC_DIR_BASE || handle >= FRPC_DIR_BASE + FRPC_MAX_DIRS) {
		return NULL;
	}
	index = handle - FRPC_DIR_BASE;
	if (!frpc_dir[index].used) {
		return NULL;
	}
	return &frpc_dir[index];
}

static int
frpc_file_slot(void)
{
	for (unsigned i = 0; i < FRPC_MAX_FILES; i++) {
		if (!frpc_file[i].used) {
			return (int)i;
		}
	}
	return -1;
}

static int
frpc_dir_slot(void)
{
	for (unsigned i = 0; i < FRPC_MAX_DIRS; i++) {
		if (!frpc_dir[i].used) {
			return (int)i;
		}
	}
	return -1;
}

static bool
frpc_dir_exists(const char *path)
{
	char full[FRPC_PATH];
	int e;

	frpc_copy(full, sizeof(full), path);
	frpc_trim_slash(full);
	if (strcmp(full, "/sys/devices/soc0") == 0) {
		return true;
	}
	e = frpc_pak_find(full);
	return e >= 0 && frpc_pak[e].mode == 1;
}

/* The name of the entry-th child of dir, or false at the end. */
static bool
frpc_dir_child(const struct frpc_dir *dir, uint32_t entry, char *name, size_t cap)
{
	if (dir->virt) {
		if (entry >= FRPC_VIRT_COUNT) {
			return false;
		}
		frpc_copy(name, cap, frpc_virt[entry].path + strlen("/sys/devices/soc0/"));
		return true;
	}
	{
		size_t plen = strlen(dir->path);
		uint32_t seen = 0;

		for (uint32_t i = 0; i < frpc_pak_count; i++) {
			const struct frpc_pak_entry *e = &frpc_pak[i];
			const char *child;
			uint32_t child_len;
			bool nested = false;

			if (e->path == NULL || e->path_len <= plen + 1) {
				continue;
			}
			if (memcmp(e->path, dir->path, plen) != 0 || e->path[plen] != '/') {
				continue;
			}
			child = (const char *)e->path + plen + 1;
			child_len = e->path_len - plen - 1;
			for (uint32_t k = 0; k < child_len; k++) {
				if (child[k] == '/') {
					nested = true;
					break;
				}
			}
			if (nested) {
				continue;
			}
			if (seen == entry) {
				uint32_t n = child_len < cap - 1 ? child_len : (uint32_t)cap - 1;

				memcpy(name, child, n);
				name[n] = 0;
				return true;
			}
			seen++;
		}
	}
	return false;
}

/* --------------------------------------------------------------------------------------- */
/* apps_std                                                                                */
/* --------------------------------------------------------------------------------------- */

/* The 96-byte stat block hexagonrpcd fills (hexagonrpcd/apps_std.c:289-352). */
static void
frpc_stat_fill(uint8_t *out, uint32_t size, uint32_t ino, uint32_t mode, uint32_t file_size)
{
	memset(out, 0, size);
	put64(out + 0, 0);		/* tsz: unknown purpose, zero (apps_std.c:336) */
	put64(out + 8, 0);		/* dev */
	put64(out + 16, ino);
	put32(out + 24, mode);
	put32(out + 28, 1);		/* nlink */
	put64(out + 32, 0);		/* rdev */
	put64(out + 40, file_size);
	/* atime, atimensec, mtime, mtimensec, ctime, ctimensec: all zero. */
}

/* Does this input buffer look like a NUL-terminated string (hexagonrpcd/apps_std.c:162-165)? */
static bool
frpc_string_ok(const struct frpc_in *in)
{
	return in->size != 0 && in->data[in->size - 1] == 0;
}

/*
 * One request from the DSP. Fills reply[] with the encoded output buffers and returns the AEE
 * result the DSP's blocked call will see. Every known method announces its output buffers even
 * when it fails, so the DSP's decoder always finds the sizes it expects.
 */
static uint32_t
frpc_serve_request(uint32_t handle, uint32_t sc, const uint8_t *blob, uint32_t blob_len,
    uint8_t *reply, uint32_t *reply_len)
{
	struct frpc_in in[FRPC_MAX_IN];
	struct frpc_out out[FRPC_MAX_OUT];
	uint32_t nin = FRPC_SC_IN(sc);
	uint32_t nout = FRPC_SC_OUT(sc);
	uint32_t method, result = AEE_SUCCESS, outc = 0;
	uint8_t prim[264];		/* readdir's {inode, name[256], eof} is the largest */
	uint8_t statb[104];
	struct {
		uint32_t written;
		uint32_t eof;
	} fread_out;
	uint32_t fd_out = 0;
	uint64_t dir_out = 0;

	*reply_len = 0;
	frpc_requests++;
	if (frpc_requests <= 32) {
		say("vayu-frpc: request %u: handle %u method %u sc %#x, %u inbuf(s), %u outbuf(s)\n",
		    frpc_requests, handle, FRPC_SC_METHOD(sc), sc, nin, nout);
	}
	if (nin > FRPC_MAX_IN || nout > FRPC_MAX_OUT) {
		say("vayu-frpc: request with %u in / %u out buffers is beyond the table\n", nin, nout);
		result = AEE_EBADPARM;
		if (nin > FRPC_MAX_IN) {
			nin = 0;		/* do not hand a half-known argument list to a method */
		}
		nout = frpc_min32(nout, FRPC_MAX_OUT);
	}
	if (!frpc_decode_inbufs(nin, blob, blob_len, in, FRPC_MAX_IN)) {
		say("vayu-frpc: handle %u sc %#x: the %u input buffer(s) do not decode\n", handle, sc, nin);
		result = AEE_EBADPARM;
		nin = 0;
	}
	method = FRPC_SC_METHOD(sc);
	if (method == FRPC_STAT_MSG_ID && nin > 0 && in[0].size >= 4) {
		/*
		 * sc's 5-bit method field is 31 for apps_std's stat. Some DSP builds put the real
		 * method id in the first u32 of the params block (hexagonrpcd/listener.c:501-513);
		 * others put the path length there and stat is simply method 31. Only a 4-byte
		 * params block that names another known apps_std method is taken as an extension;
		 * anything else stays stat, and the words are logged for the first requests.
		 * (The old code always read the first word, so a path length >= 32 turned stat into
		 * an unsupported method.)
		 */
		uint32_t ext = get32(in[0].data);

		if (in[0].size == 4 &&
		    (ext == 2 || ext == 3 || ext == 4 || ext == 9 || ext == 19 ||
		     ext == 26 || ext == 27 || ext == 28)) {
			method = ext;
		}
		if (frpc_requests <= 32) {
			say("vayu-frpc: stat params %u byte(s): first word %u%s\n", in[0].size, ext,
			    method == FRPC_STAT_MSG_ID ? "" : " (taken as the extended method id)");
		}
	}

	if (handle == 0) {
		/* remotectl: the DSP may try to resolve an interface by name. Not served here. */
		if (frpc_unsupported++ < 32) {
			say("vayu-frpc: handle 0 (remotectl) method %u: not supported\n", method);
		}
		result = AEE_EUNSUPPORTED;
	} else if (handle != 1) {
		if (frpc_unsupported++ < 32) {
			say("vayu-frpc: handle %u method %u: not supported\n", handle, method);
		}
		result = AEE_EUNSUPPORTED;
	} else {
		switch (method) {
		case 2:		/* fflush: {fd}, nothing out (apps_std.c:53-66) */
			result = AEE_SUCCESS;
			break;

		case 3:		/* fclose: {fd} (apps_std.c:68-87) */
			if (nin < 1 || in[0].size < 4) {
				result = AEE_EBADPARM;
				break;
			}
			{
				struct frpc_file *f = frpc_file_get(get32(in[0].data));

				if (f == NULL) {
					result = AEE_EFAILED;
				} else {
					f->used = false;
				}
			}
			break;

		case 4: {	/* fread: {fd, size} -> {written, eof} + data (apps_std.c:89-121) */
			uint32_t fd, size = 0;
			struct frpc_file *f;

			memset(&fread_out, 0, sizeof(fread_out));
			out[0].data = &fread_out;
			out[0].size = 8;
			out[1].data = frpc_read_buf;
			out[1].size = 0;
			outc = 2;
			if (nin < 1 || in[0].size < 8) {
				result = AEE_EBADPARM;
				break;
			}
			fd = get32(in[0].data);
			size = get32(in[0].data + 4);
			if (size > FRPC_MAX_READ) {
				say("vayu-frpc: fread of %u bytes refused (at most %u)\n", size, FRPC_MAX_READ);
				result = AEE_EBUFFERTOOSMALL;
				break;
			}
			out[1].size = size;	/* the DSP expects this many bytes back */
			memset(frpc_read_buf, 0, size);
			f = frpc_file_get(fd);
			if (f == NULL) {
				result = AEE_EBADPARM;
				break;
			}
			{
				uint32_t avail = f->pos < f->size ? f->size - f->pos : 0;
				uint32_t n = frpc_min32(size, avail);

				if (n != 0) {
					memcpy(frpc_read_buf, f->data + f->pos, n);
				}
				f->pos += n;
				fread_out.written = n;
				fread_out.eof = n < size;	/* apps_std.c:118 */
				frpc_bytes_read += n;
			}
			break;
		}

		case 9: {	/* fseek: {fd, pos, whence} (apps_std.c:123-151) */
			uint32_t fd, whence;
			int32_t pos;
			int64_t newpos;
			struct frpc_file *f;

			if (nin < 1 || in[0].size < 12) {
				result = AEE_EBADPARM;
				break;
			}
			fd = get32(in[0].data);
			pos = (int32_t)get32(in[0].data + 4);	/* signed: a seek may go back */
			whence = get32(in[0].data + 8);
			f = frpc_file_get(fd);
			if (f == NULL || whence > 2) {
				result = AEE_EBADPARM;
				break;
			}
			switch (whence) {
			case 0:			/* SEEK_SET */
				newpos = pos;
				break;
			case 1:			/* SEEK_CUR */
				newpos = (int64_t)f->pos + pos;
				break;
			default:		/* SEEK_END */
				newpos = (int64_t)f->size + pos;
				break;
			}
			if (newpos < 0) {
				newpos = 0;
			}
			if (newpos > (int64_t)f->size) {
				newpos = (int64_t)f->size;
			}
			f->pos = (uint32_t)newpos;
			break;
		}

		case 19: {	/* fopen_with_env: {env, -, path, mode} -> {fd} (apps_std.c:153-209) */
			const char *env, *path, *mode;
			char full[FRPC_PATH];
			int e;

			put32(prim, 0);
			out[0].data = prim;
			out[0].size = 4;
			outc = 1;
			if (nin < 5 || in[0].size < 16 || !frpc_string_ok(&in[1]) ||
			    !frpc_string_ok(&in[3]) || !frpc_string_ok(&in[4])) {
				result = AEE_EBADPARM;
				break;
			}
			env = (const char *)in[1].data;
			path = (const char *)in[3].data;
			mode = (const char *)in[4].data;
			if (mode[0] == 'w' || mode[0] == 'a') {
				say("vayu-frpc: fopen \"%s\" (env %s): write mode \"%s\" refused\n", path, env, mode);
				result = AEE_EUNSUPPORTED;	/* apps_std.c:168-173 */
				break;
			}
			e = frpc_pak_find_resolved(env, path, NULL, full, sizeof(full));
			if (e >= 0 && frpc_pak[e].mode == 0) {
				int slot = frpc_file_slot();

				if (slot < 0) {
					say("vayu-frpc: fopen \"%s\" (env %s): all %u files are open\n", path, env,
					    FRPC_MAX_FILES);
					result = AEE_ENOMEMORY;
					break;
				}
				frpc_file[slot].used = true;
				frpc_file[slot].virt = 0;
				frpc_file[slot].ino = e + 1;
				frpc_file[slot].data = frpc_pak_data + frpc_pak[e].offset;
				frpc_file[slot].size = frpc_pak[e].size;
				frpc_file[slot].pos = 0;
				fd_out = slot + 1;
				say("vayu-frpc: fopen \"%s\" (env %s) -> fd %u, size %u\n", path, env,
				    fd_out, frpc_file[slot].size);
			} else {
				char alt[FRPC_PATH];
				int v = frpc_virt_find(full);

				if (v < 0 && path[0] != '/') {	/* a relative name at the virtual root */
					snprintf(alt, sizeof(alt), "/%s", path);
					frpc_trim_slash(alt);
					v = frpc_virt_find(alt);
					if (v >= 0) {
						frpc_copy(full, sizeof(full), alt);
					}
				}
				if (v >= 0) {
					int slot = frpc_file_slot();

					if (slot < 0) {
						say("vayu-frpc: fopen \"%s\" (env %s): all %u files are open\n",
						    path, env, FRPC_MAX_FILES);
						result = AEE_ENOMEMORY;
						break;
					}
					frpc_file[slot].used = true;
					frpc_file[slot].virt = 1;
					frpc_file[slot].ino = 1000 + v;
					frpc_file[slot].data = (const uint8_t *)frpc_virt[v].value;
					frpc_file[slot].size = (uint32_t)strlen(frpc_virt[v].value);
					frpc_file[slot].pos = 0;
					fd_out = slot + 1;
					{
						const char *value = frpc_virt[v].value;
						int vlen = (int)strlen(value);

						if (vlen > 0 && value[vlen - 1] == '\n') {
							vlen--;		/* (the file keeps the newline; the log does not) */
						}
						say("vayu-frpc: fopen \"%s\" (env %s) -> fd %u, size %u; "
						    "virtual value \"%.*s\"\n", path, env, fd_out,
						    frpc_file[slot].size, vlen, value);
					}
				} else {
					say("vayu-frpc: fopen \"%s\" (env %s) -> ENOENT\n", path, env);
					result = AEE_EFAILED;
				}
			}
			put32(prim, fd_out);
			break;
		}

		case 26: {	/* opendir: {path} -> {dir u64} (apps_std.c:211-238) */
			char full[FRPC_PATH];

			put64(prim, 0);
			out[0].data = prim;
			out[0].size = 8;
			outc = 1;
			if (nin < 2 || in[0].size < 4 || !frpc_string_ok(&in[1])) {
				result = AEE_EBADPARM;
				break;
			}
			frpc_resolve_abs((const char *)in[1].data, full, sizeof(full));
			frpc_trim_slash(full);
			if (frpc_dir_exists(full)) {
				int slot = frpc_dir_slot();

				if (slot < 0) {
					say("vayu-frpc: opendir \"%s\": all %u dirs are open\n",
					    (const char *)in[1].data, FRPC_MAX_DIRS);
					result = AEE_ENOMEMORY;
					break;
				}
				frpc_dir[slot].used = true;
				frpc_dir[slot].virt = strcmp(full, "/sys/devices/soc0") == 0;
				frpc_dir[slot].next = 0;
				frpc_copy(frpc_dir[slot].path, sizeof(frpc_dir[slot].path), full);
				dir_out = FRPC_DIR_BASE + slot;
				say("vayu-frpc: opendir \"%s\" -> dir %llu\n",
				    (const char *)in[1].data, (unsigned long long)dir_out);
			} else {
				say("vayu-frpc: opendir \"%s\" -> ENOENT\n", (const char *)in[1].data);
				result = AEE_EFAILED;
			}
			put64(prim, dir_out);
			break;
		}

		case 27:	/* closedir: {dir u64} (apps_std.c:240-257) */
			if (nin < 1 || in[0].size < 8) {
				result = AEE_EBADPARM;
				break;
			}
			{
				struct frpc_dir *d = frpc_dir_get(get64(in[0].data));

				if (d == NULL) {
					result = AEE_EFAILED;
				} else {
					d->used = false;
				}
			}
			break;

		case 28: {	/* readdir: {dir u64} -> {inode, name[256], eof} (apps_std.c:259-287) */
			struct frpc_dir *d;
			char name[256];

			memset(prim, 0, sizeof(prim));
			out[0].data = prim;
			out[0].size = 264;
			outc = 1;
			if (nin < 1 || in[0].size < 8) {
				result = AEE_EBADPARM;
				break;
			}
			d = frpc_dir_get(get64(in[0].data));
			if (d == NULL) {
				result = AEE_EFAILED;
				break;
			}
			if (frpc_dir_child(d, d->next, name, sizeof(name))) {
				d->next++;
				memcpy(prim + 4, name, frpc_min32((uint32_t)strlen(name), 255));
				put32(prim, 0);				/* inode: apps_std.c:283 */
				put32(prim + 260, 0);			/* not eof */
			} else {
				put32(prim, 0);
				put32(prim + 260, 1);			/* eof (apps_std.c:284) */
			}
			break;
		}

		case 31: {	/* stat: {ext id, path} -> 96 (or 96 + 8) bytes (apps_std.c:289-352) */
			char full[FRPC_PATH];
			const char *path;
			uint32_t out_size = nout >= 2 ? 104 : 96;
			uint32_t ino = 0, mode = 0, file_size = 0;
			int e, v;

			frpc_stat_fill(statb, sizeof(statb), 0, 0, 0);
			/*
			 * The 104-byte form is two buffers: the 96-byte struct and the extra u64.
			 * Encoding out[0] as 104 bytes and then the u64 as well would give the DSP a
			 * 104-byte first buffer where it expects 96.
			 */
			out[0].data = statb;
			out[0].size = 96;
			outc = 1;
			if (nout >= 2) {
				out[1].data = statb + 96;
				out[1].size = 8;
				outc = 2;
			}
			if (nin < 2 || in[0].size < 4 || !frpc_string_ok(&in[1])) {
				result = AEE_EBADPARM;
				break;
			}
			path = (const char *)in[1].data;
			/* hexagonrpcd resolves a relative stat under /usr/lib/qcom/adsp/
			 * (apps_std.c:316). */
			e = frpc_pak_find_resolved("", path, "/usr/lib/qcom/adsp/", full, sizeof(full));
			if (e >= 0) {
				ino = e + 1;
				mode = frpc_pak[e].mode == 1 ? 0040000 | 0555 : 0100000 | 0444;
				file_size = frpc_pak[e].mode == 1 ? 0 : frpc_pak[e].size;
			} else {
				char alt[FRPC_PATH];

				v = frpc_virt_find(full);
				if (v < 0 && path[0] != '/') {
					snprintf(alt, sizeof(alt), "/%s", path);
					frpc_trim_slash(alt);
					v = frpc_virt_find(alt);
					if (v >= 0) {
						frpc_copy(full, sizeof(full), alt);
					}
				}
				if (v >= 0) {
					ino = 1000 + v;
					mode = 0100000 | 0444;
					file_size = (uint32_t)strlen(frpc_virt[v].value);
				} else if (strcmp(full, "/sys/devices/soc0") == 0) {
					ino = 2000;
					mode = 0040000 | 0555;
					file_size = 0;
				} else {
					say("vayu-frpc: stat \"%s\" -> ENOENT (out %u bytes)\n", path, out_size);
					result = AEE_EFAILED;
					break;
				}
			}
			frpc_stat_fill(statb, out_size, ino, mode, file_size);
			say("vayu-frpc: stat \"%s\" -> size %u, mode %#x, out buffer %u bytes "
			    "(request says %u out)\n", path, file_size, mode, out_size, nout);
			break;
		}

		default:
			if (frpc_unsupported++ < 32) {
				say("vayu-frpc: apps_std method %u (sc %#x) is not supported\n", method, sc);
			}
			result = AEE_EUNSUPPORTED;
			break;
		}
	}

	/* The DSP's listener decodes exactly sc's out count (hexagonrpcd/iobuffer.c:130-192). */
	if (outc > nout) {
		say("vayu-frpc: method %u produced %u out buffers, the request expects %u\n", method, outc, nout);
		outc = nout;
	}
	while (outc < nout) {
		out[outc].data = NULL;
		out[outc].size = 0;
		outc++;
	}
	if (frpc_outbufs_size(outc, out) > FRPC_REPLY_BYTES ||
	    !frpc_encode_outbufs(outc, out, reply, FRPC_REPLY_BYTES, reply_len)) {
		say("vayu-frpc: method %u: the answer does not fit %u bytes\n", method, FRPC_REPLY_BYTES);
		*reply_len = 0;
		result = AEE_EBUFFERTOOSMALL;
	}
	return result;
}

/* --------------------------------------------------------------------------------------- */
/* The listener sequence                                                                   */
/* --------------------------------------------------------------------------------------- */

static bool
frpc_attach(void)
{
	int32_t client = FRPC_CLIENT_ID;
	struct frpc_arg arg;
	int32_t ret;

	arg.data = &client;
	arg.length = sizeof(client);
	arg.out = false;
	/* INIT_ATTACH: handle 1, method 0, one int in, no out (ref/fastrpc.c:1842-1856). */
	ret = frpc_invoke(FRPC_INIT_HANDLE, FRPC_SC(0, 1, 0), &arg, 1, 5000);
	say("vayu-frpc: INIT_ATTACH for the sensors PD (client %#x): retval %d\n", FRPC_CLIENT_ID, ret);
	return ret == 0;
}

static bool
frpc_remotectl_open(uint32_t *handle)
{
	char name[] = "adsp_default_listener";
	uint32_t prim[2];
	struct {
		uint32_t handle;
		uint32_t error;
	} ret;
	uint8_t err[256];
	struct frpc_arg args[4];
	int32_t rv;

	prim[0] = sizeof(name);			/* strlen + 1 (libhexagonrpc/handle.c:34) */
	prim[1] = sizeof(err);
	memset(&ret, 0, sizeof(ret));
	memset(err, 0, sizeof(err));
	args[0].data = prim;
	args[0].length = sizeof(prim);
	args[0].out = false;
	args[1].data = name;
	args[1].length = sizeof(name);
	args[1].out = false;
	args[2].data = &ret;
	args[2].length = sizeof(ret);
	args[2].out = true;
	args[3].data = err;
	args[3].length = sizeof(err);
	args[3].out = true;
	/* remotectl open: handle 0, method 0, 2 in, 2 out
	 * (libhexagonrpc/interface/remotectl.c:25-38). */
	rv = frpc_invoke(0, FRPC_SC(0, 2, 2), args, 4, 5000);
	err[sizeof(err) - 1] = 0;
	say("vayu-frpc: remotectl open \"%s\": retval %d, handle %u, dlerr %u%s%s\n", name, rv,
	    ret.handle, ret.error, ret.error != 0 && err[0] != 0 ? ", " : "",
	    ret.error != 0 && err[0] != 0 ? (const char *)err : "");
	if (rv != 0 || ret.error != 0 || ret.handle == 0) {
		/* Handle 0 is the static remotectl itself, never the listener (ref/fastrpc.c:49
		 * FASTRPC_MAX_STATIC_HANDLE is 20 and the DSP's dynamic handles are above it). */
		return false;
	}
	*handle = ret.handle;
	return true;
}

static bool
frpc_register(uint32_t handle)
{
	int32_t rv = frpc_invoke(handle, 0, NULL, 0, 5000);

	say("vayu-frpc: adsp_default_listener register (handle %u): retval %d\n", handle, rv);
	return rv == 0;
}

static bool
frpc_init2(void)
{
	int32_t rv = frpc_invoke(FRPC_LISTENER_HANDLE, FRPC_SC(3, 0, 0), NULL, 0, 5000);

	say("vayu-frpc: adsp_listener init2 (handle %u, method 3): retval %d\n", FRPC_LISTENER_HANDLE, rv);
	return rv == 0;
}

/*
 * next2: carry the previous answer, wait for the next request. No timeout -- the DSP may ask
 * nothing for minutes; vayu_fastrpc_quiesce() ends the wait.
 */
static void
frpc_listener_loop(void)
{
	uint32_t rctx = 0, result = 0xffffffff;	/* the first call (hexagonrpcd/listener.c:569-572) */
	uint32_t reply_len = 0;
	uint32_t errors = 0;

	for (;;) {
		struct frpc_arg args[4];
		uint32_t prim[4];
		uint32_t back[4];
		uint8_t inbufs[256];
		int32_t rv;

		prim[0] = rctx;
		prim[1] = result;
		prim[2] = reply_len;
		prim[3] = sizeof(inbufs);
		memset(back, 0, sizeof(back));
		memset(inbufs, 0, sizeof(inbufs));

		args[0].data = prim;
		args[0].length = sizeof(prim);
		args[0].out = false;
		args[1].data = frpc_reply;
		args[1].length = reply_len;
		args[1].out = false;
		args[2].data = back;
		args[2].length = sizeof(back);
		args[2].out = true;
		args[3].data = inbufs;
		args[3].length = sizeof(inbufs);
		args[3].out = true;

		rv = frpc_invoke(FRPC_LISTENER_HANDLE, FRPC_SC(4, 2, 2), args, 4, 0);
		if (frpc_leaving) {
			return;
		}
		if (rv != 0) {
			if (errors++ < 8) {
				say("vayu-frpc: next2 returned %d; the listener is not answering\n", rv);
			}
			if (errors > 100) {
				say("vayu-frpc: next2 failed 100 times: giving up on the listener\n");
				return;
			}
			IOSleep(100);
			continue;
		}
		errors = 0;

		{
			uint32_t inlen = back[3];

			if (inlen > sizeof(inbufs)) {
				say("vayu-frpc: next2 says %u bytes of input, only %u fit: cut\n", inlen,
				    (uint32_t)sizeof(inbufs));
				inlen = sizeof(inbufs);
			}
			rctx = back[0];
			result = frpc_serve_request(back[1], back[2], inbufs, inlen, frpc_reply, &reply_len);
		}
	}
}

/* --------------------------------------------------------------------------------------- */
/* Thread and API                                                                          */
/* --------------------------------------------------------------------------------------- */

/*
 * The DSP's FastRPC service may not be answering yet when the channel opens (its sensorspd is
 * still starting; on Android the userspace daemon is attached before boot_slpi even runs). A
 * single 5-second INIT_ATTACH at +1 s after the SLPI is up would lose the run, so the attach
 * and the listener handshake are retried once a second for vayu_frpc_wait seconds (default 60).
 */
static bool
frpc_bringup(void)
{
	uint32_t wait_s = 60, handle = 0;
	bool attached = false;
	unsigned attempt;
	uint64_t began;

	PE_parse_boot_argn("vayu_frpc_wait", &wait_s, sizeof(wait_s));
	if (wait_s > 600) {
		wait_s = 600;
	}
	began = frpc_now_ns();

	for (attempt = 1; ; attempt++) {
		if (!attached) {
			attached = frpc_attach();
		}
		if (attached && frpc_remotectl_open(&handle) && frpc_register(handle) && frpc_init2()) {
			say("vayu-frpc: listener up after %u attempt(s), %llu ms\n", attempt,
			    (unsigned long long)((frpc_now_ns() - began) / 1000000ULL));
			return true;
		}
		if (frpc_leaving) {
			return false;
		}
		if (frpc_now_ns() - began >= (uint64_t)wait_s * 1000000000ULL) {
			say("vayu-frpc: the listener is not up after %u s and %u attempt(s); giving up\n",
			    wait_s, attempt);
			return false;
		}
		say("vayu-frpc: bring-up attempt %u failed; trying again in 1 s\n", attempt);
		IOSleep(1000);
	}
}

static void
frpc_thread(void *arg __unused, wait_result_t wr __unused)
{
	unsigned waited;

	say("vayu-frpc: thread started (vayu_slpi level %u, vayu_frpc_cb %u)\n", frpc_level, frpc_cb);

	if (frpc_leaving) {			/* (the SLPI is already on its way down) */
		goto out;
	}
	/* 1. Apps SMMU setup: vayu_frpc_smmu=1 installs a Stage-1 Context Bank for frpc_slot[0..1];
	 *    default (0) preserves legacy S1-bypass claim via vayu_smmu_claim(). */
	if (frpc_smmu_mode != 0) {
		if (!frpc_buffers_alloc()) {
			goto out;
		}
		if (!frpc_smmu_cb_up()) {
			say("vayu-frpc: Stage-1 SMMU CB failed for %#x/%#x: no FastRPC\n", FRPC_SID, FRPC_SID_MASK);
			goto out;
		}
		frpc_claimed = true;
	} else {
		frpc_smmu = vayu_smmu_claim(FRPC_SID, FRPC_SID_MASK, true);
		if (frpc_smmu < 0) {
			say("vayu-frpc: the SMMU refused SMR %#x mask %#x: no FastRPC\n", FRPC_SID, FRPC_SID_MASK);
			goto out;
		}
		frpc_claimed = true;
		say("vayu-frpc: SMMU SMR %#x mask %#x is bypassed for the sensors SIDs\n", FRPC_SID, FRPC_SID_MASK);
	}

	/* The SLPI opens the channel by name when its FastRPC service comes up; wait for it. */
	for (waited = 0; waited < 100 && !frpc_leaving; waited++) {
		if (frpc_channel->open) {
			break;
		}
		IOSleep(100);
	}
	if (!frpc_channel->open) {
		say("vayu-frpc: the SLPI never opened \"%s\"; nothing is sent\n", frpc_channel->name);
		goto out;
	}
	say("vayu-frpc: \"%s\" is open\n", frpc_channel->name);

	frpc_pak_load();
	if (!frpc_buffers_ok && !frpc_buffers_alloc()) {
		goto out;
	}
	if (!frpc_bringup()) {
		goto out;
	}
	frpc_last_summary_ns = frpc_now_ns();
	say("vayu-frpc: listener running; serving apps_std for the sensors PD\n");
	frpc_listener_loop();

out:
	/* The packets are NOT freed here: the DSP may still be writing into an outstanding
	 * next2 until the SLPI is stopped. vayu_fastrpc_release() frees them after that. */
	say("vayu-frpc: thread done; the SMR and the packets stay until the SLPI is stopped%s\n",
	    frpc_claimed ? "" : " (nothing was claimed)");
	/* Publish completion after the last access to the packets and SMMU state. */
	os_atomic_store(&frpc_running, false, release);
	thread_terminate(current_thread());
}

void
vayu_fastrpc_start(struct vayu_glink *g, struct vayu_glink_channel *channel, uint32_t level)
{
	uint32_t frpc = 0, frpc_reg = 0, sensors_real = 0;
	thread_t thread;

	if (g == NULL || channel == NULL) {
		return;
	}
	(void)PE_parse_boot_argn("vayu_frpc", &frpc, sizeof(frpc));
	(void)PE_parse_boot_argn("vayu_slpi_frpc_reg", &frpc_reg, sizeof(frpc_reg));
	(void)PE_parse_boot_argn("vayu_sensors_real", &sensors_real, sizeof(sensors_real));
	if (frpc < 1 && (frpc_reg != 0 || sensors_real != 0)) {
		frpc = 1;
	}
	if (frpc < 1) {
		return;
	}
	PE_parse_boot_argn("vayu_frpc_cb", &frpc_cb, sizeof(frpc_cb));
	frpc_smmu_mode = 0;
	frpc_tbu_mode = 0;
	{
		uint32_t f38 = 0;
		if (PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) {
			frpc_smmu_mode = 1;
			frpc_tbu_mode = 1;
		}
	}
	(void)PE_parse_boot_argn("vayu_frpc_smmu", &frpc_smmu_mode, sizeof(frpc_smmu_mode));
	(void)PE_parse_boot_argn("vayu_frpc_tbu", &frpc_tbu_mode, sizeof(frpc_tbu_mode));
	frpc_glink = g;
	frpc_channel = channel;
	frpc_level = level;
	frpc_mode = frpc;
	frpc_leaving = false;

	if (!frpc_lock_ready) {
		frpc_lock_group = lck_grp_alloc_init("vayu-frpc", LCK_GRP_ATTR_NULL);
		if (frpc_lock_group == NULL) {
			say("vayu-frpc: no lock group; nothing is done\n");
			return;
		}
		lck_spin_init(&frpc_lock, frpc_lock_group, LCK_ATTR_NULL);
		frpc_lock_ready = true;
	}
	lck_spin_lock(&frpc_lock);
	frpc_ring_head = frpc_ring_tail = 0;
	lck_spin_unlock(&frpc_lock);
	say("vayu-frpc: vayu_frpc=%u vayu_frpc_cb=%u vayu_frpc_smmu=%u\n", frpc, frpc_cb, frpc_smmu_mode);
	/* Reserve completion before the new thread can be delayed at its first instruction. */
	os_atomic_store(&frpc_running, true, release);
	if (kernel_thread_start(frpc_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		os_atomic_store(&frpc_running, false, release);
		say("vayu-frpc: no thread; nothing is done\n");
	}
}

void
vayu_fastrpc_quiesce(void)
{
	/* No locks, no sleeping: a panic's way back to the loader runs with interrupts off. */
	frpc_leaving = true;
}

bool
vayu_fastrpc_release(bool dsp_stopped)
{
	/* A failed PAS shutdown leaves the DSP able to use these physical addresses. */
	if (!dsp_stopped) {
		say("vayu-frpc: SLPI stop was not confirmed; packets and SMMU entry retained\n");
		return false;
	}
	for (unsigned i = 0; i < 100 && os_atomic_load(&frpc_running, acquire); i++) {
		IOSleep(10);
	}
	if (os_atomic_load(&frpc_running, acquire)) {
		say("vayu-frpc: thread exit was not confirmed; packets and SMMU entry retained\n");
		return false;
	}
	if (frpc_cb_smmu.on) {
		frpc_smmu_cb_down();
		frpc_claimed = false;
		frpc_buffers_free();
		return true;
	}
	frpc_buffers_free();
	if (!frpc_claimed) {
		return true;
	}
	vayu_smmu_release(frpc_smmu);
	frpc_smmu = -1;
	frpc_claimed = false;
	say("vayu-frpc: SMMU SMR %#x mask %#x given back\n", FRPC_SID, FRPC_SID_MASK);
	return true;
}
