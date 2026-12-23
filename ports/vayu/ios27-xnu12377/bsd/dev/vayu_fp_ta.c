/*
 * The TrustZone end of the fingerprint scanner of the POCO X3 Pro (vayu, SM8150-AC): the signed
 * Goodix application "gfvayu" -- /fw/gfvayu.mdt and its gfvayu.b00..b07 sections -- read here as
 * an ELF/MDT image, placed in the memory TrustZone shares with us, looked up in QSEEOS and then
 * handed the client's requests.  Nothing runs unless the loader was started with vayu_fp_real=2
 * (or more), and the image is only written into the shared memory when vayu_fp_ta_load=1 as well.
 * At 0 the bundle is still read and checked and the lookup still runs -- this file is the way in for
 * an application QSEEOS already holds, which is what bsd/dev/vayu_fp.c's fp_ta_start() falls back to
 * -- but not one byte of the qseecom region is written.
 *
 * Where the numbers come from (nothing here is guessed):
 *
 *   the app    "gfvayu" and its MDT/bNN bundle are in the phone's own modem image backup, and the
 *              vendor client library names the same application (reports/P/BIO-FINGERPRINT-STUDY.md,
 *              FACT: gfvayu.b02 carries gf_ta_*, gf_milan_*, gf_qseecomm_client_entry and the QSEE
 *              shared-buffer strings).  The name is a boot-arg (vayu_fp_ta_name) only so that a
 *              different build can be tried without rebuilding the kernel.
 *   the area   qseecom_region@0x9e400000, 0x1400000 (the phone's own ds_sm8150.dtsi:681;
 *              the loader maps it under the same name, wt-vayu-dev/xnuloader/loader.c:3864).  It is
 *              the region the phone's own QSEECom hands to TrustZone, so it is where an application's
 *              buffers belong; this file never maps or writes anything else.
 *   the calls  the QSEECOM interface of this generation, as Linux v6.12 speaks it
 *              (reports/r165/reference-cell166/ml-qcom_scm.c): the owner and the service/command
 *              numbers at :94-111, the three words TrustZone answers at :75-79 and :1536-1548, the
 *              version query with feature 10 at :1610-1638, APP_LOOKUP with the name as a read-write
 *              buffer at :1643-1690, APP_SEND with the request and the response as read-write
 *              buffers at :1697-1740, and the result codes SUCCESS 0, INCOMPLETE 1,
 *              BLOCKED_ON_LISTENER 2, FAILURE 0xffffffff at :81-91.  The function word is
 *              owner << 24 | service << 8 | command -- the layout this kernel already uses for
 *              TrustZone's SIP calls, where the owner is 2 (bsd/dev/vayu_pas.c:1762) and the
 *              64-bit convention is bit 30 (:1761).  The vendor tree names the same thing
 *              SCM_QSEEOS_FNID(1, 6) for its log buffer (reports/i27w/i27t/reference/tz_log.c:1025).
 *
 *   What this generation does NOT have: QSEEOS 4.x has no SCM of its own to start or to stop an
 *   application.  Linux's whole QSEECOM interface is those three calls (ml-qcom_scm.c:1524-1833:
 *   get_version, app_get_id, app_send), and its client library starts an application by looking it
 *   up and stops one by releasing it -- the application itself is loaded and started by TrustZone
 *   from the image in its own storage, and it exits on the shutdown request its own protocol
 *   carries (the Goodix client sends that one through APP_SEND).  So vayu_fp_ta_shutdown() sends
 *   nothing invented: it releases the id, and a caller who needs the application to stop asks the
 *   client protocol to (AFS's and Goodix's own "exit" command, of which gfvayu.b02 has gf_ta_exit)
 *   through VAYU_FP_TA_IOC_SEND first.  A call with a made-up service/command number would be
 *   answered 0xffffffff (failure) at best and would leave TrustZone in an unknown state at worst.
 *
 *   The same is true of the listener: when an application needs the kernel to answer for it
 *   (RPMB, the shared buffer, the log), TrustZone says BLOCKED_ON_LISTENER and names the listener
 *   in the second word (0xEE02, ml-qcom_scm.c:88-91).  This kernel runs no listener and its wire
 *   protocol is not among our sources, so that answer is reported as the error it is (EIO, with the
 *   listener id in the log) instead of an invented reply or a false success.
 *
 * Boot-args (all default to nothing):
 *   vayu_fp_real=N       0 or absent: this file does nothing at all.  1: the device only
 *                        (/dev/vayu-fp, read-only; the image may be read and checked but not
 *                        written, and no TrustZone call is made).  2 and above: the QSEEOS work --
 *                        the probe, the lookup, APP_SEND and the release.
 *   vayu_fp_ta_scm=1     the QSEECOM calls themselves may be made (the version query, the lookup,
 *                        APP_SEND, the release).  Default 0: the image is read and checked and
 *                        nothing is sent to the secure world -- no call in owners 48 and 50, which
 *                        is what an untested QSEECOM interface on this port deserves until one
 *                        argument is given for it.  Nothing in the PMIC, the flash or a pin is
 *                        touched at any value.
 *   vayu_fp_ta_load=1    the image may be written into the memory TrustZone shares with us
 *                        (VAYU_FP_TA_IOC_LOAD).  Default 0: only read, checked and reported.
 *   vayu_fp_ta_region=1  the qseecom region at TA_SHARED_PHYS may be mapped and written at all.
 *                        Default 0: the region is not mapped, not read and not written, and the
 *                        image is therefore only read and checked.  Both this and
 *                        vayu_fp_ta_load=1 are needed for a write, and the write is bounded: one
 *                        8-byte pattern past the image's footprint is written and read back first,
 *                        the placement has a deadline, and a pattern that does not come back stops
 *                        every further write for the rest of the boot.
 *
 *                        Why the region has its own argument: the run that first tried to place an
 *                        image with vayu_fp_ta_load=1 (i16-f12-fp-store, 2026-12-09) never reached
 *                        the kernel's own log -- the loader's watchdog reset the phone about 50 s
 *                        after the payload was handed over, and the phone came back up in the
 *                        flashed image.  Nothing else in that run's kernel-side difference had ever
 *                        been executed on this hardware, and TA_SHARED_PHYS is the one address in
 *                        this file that belongs to the secure world: on vayu it is the
 *                        qseecom_region of the phone's own device tree (no-map, handed to
 *                        TrustZone), so a write there is a write into memory the AP may only
 *                        touch once TrustZone has said it may.  Until that step is tested on its
 *                        own -- vayu_fp_real=2 vayu_fp_ta_scm=1 vayu_fp_ta_load=1
 *                        vayu_fp_ta_region=1, nothing else new in the command line -- it is not
 *                        reached by a boot that only asks for the sensor.
 *   vayu_fp_ta_name=NAME the application's file name and QSEEOS name (default "gfvayu").
 *
 * The name, the request, the answer and the spill of APP_SEND's fifth argument live in pages of our
 * own: kalloc_data(PAGE_SIZE) each, given to the secure world with MEM_PROT_ASSIGN exactly as
 * bsd/dev/vayu_fp.c does for its own page and bsd/dev/vayu_rmtfs.c for the modem's.  A lookup needs
 * a buffer TrustZone may read, not a buffer inside the qseecom window, so the whole client path --
 * lookup and every command -- runs without the region being mapped.  Only the image placement
 * touches TA_SHARED_PHYS.
 *
 * The image is placed at TA_IMAGE_OFF of the region and every file byte is read back and compared,
 * as vayu_pas.c does with a remote processor's memory; a mismatch is said and is not a success.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <vm/vm_kern.h>
#include <kern/locks.h>
#include <kern/thread.h>                /* delay_for_interval(): the waits for the interrupt line */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/namei.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/vayu_fp_ta.h>
#include <sys/vayu_fp_f46_logic.h> /* F46-03: shared 'P'-group ABI & F45-01 Touch ID safety logic */
#include <sys/vayu_fw_part.h>           /* vayu_fw_part_file(): i27's firmware partition loader */
#include <sys/vayu_scm.h>
#include <sys/vayu_pas.h>               /* vayu_scm_assign_shared(), vayu_pas_ta_enter() */
extern void loader_log_putc(char c);
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/memory_types.h>
#include <sys/vayu_dma_compat.h>
#include <machine/machine_routines.h>
#define TA_GF_ERROR_NOT_MATCH   1064            /* Goodix's GF_ERROR_NOT_MATCH (i16-f12 fp.c:2384) */
#define TA_GF_ERROR_1094        1094            /* the trustlet's "sensor is not ready" (fp.c:2498) */
#define TA_GF_1094_RETRIES      4u              /* fp.c:2498: four of those, then the caller is told */



/* osfmk/arm64 and the loader's headers are not among the ones bsd/ is built with */
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);   /* osfmk/arm64/caches_asm.s */
extern void loader_log_putc(char c);                                /* the loader's own log */

/* ---- the qseecom region: the image's window only ---------------------------------------------- */

/*
 * The region's own layout, used by one step: the placement of the application's image.  The name, the
 * request, the answer and the spill of APP_SEND live in pages of our own (TA_PAGE_DATA below), so a
 * lookup and a command never touch this address at all.
 */
#define TA_SHARED_PHYS          0x9e400000ull   /* qseecom_region, ds_sm8150.dtsi:681 */
#define TA_SHARED_SIZE          0x1400000ull
#define TA_EXTENDED_WORDS       8u              /* arguments 4 and up, behind x5 (vayu_pas.c:1801-1806) */
#define TA_IMAGE_OFF            0x00100000ull   /* the ELF/MDT image itself */
#define TA_IMAGE_SIZE           0x00800000ull   /* 4 MB: the biggest section of the bundle is far smaller */
#define TA_HEADER_LIMIT         0x10000ull      /* the .mdt is a header, not an image */

/*
 * Our own pages: the name, the request, the answer and the eight words APP_SEND's fifth argument
 * spills into.  One page each, so every buffer is physically contiguous without a scatter-gather
 * list; PAGE_SIZE is 16 KB on this kernel and the ABI's largest request or answer is 4000 bytes.
 */
#define TA_PAGE_DATA            ((uint32_t)PAGE_SIZE)
#define TA_PLACE_MAGIC          0x5a17c0de5a17c0deull
#define TA_PLACE_BUDGET_US      4000000ull      /* 4 s for the whole placement, read-back included */
#define TA_PLACE_CHECK          64u             /* bytes compared per step of the read-back */

/* ---- TrustZone's QSEECOM interface (ml-qcom_scm.c:94-111) ------------------------------------- */

#define TA_OWNER_SIP            2ull            /* QSEECOM_TZ_OWNER_SIP */
#define TA_OWNER_TZ_APPS        48ull           /* QSEECOM_TZ_OWNER_TZ_APPS */
#define TA_OWNER_QSEE_OS        50ull           /* QSEECOM_TZ_OWNER_QSEE_OS */
#define TA_SVC_APP_ID           0ull            /* the app-send service: QSEECOM_TZ_SVC_APP_ID */
#define TA_SVC_APP_MGR          1ull            /* QSEECOM_TZ_SVC_APP_MGR */
#define TA_SVC_LISTENER         2ull            /* TZ_SVC_LISTENER (qseecomi.h) */
#define TA_CMD_REGISTER_LISTENER    1ull        /* TZ_OS_REGISTER_LISTENER_ID (0x72000201) */
#define TA_CMD_DEREGISTER_LISTENER  2ull        /* TZ_OS_DEREGISTER_LISTENER_ID (0x72000202) */
#define TA_CMD_LISTENER_RESP        3ull        /* TZ_OS_LISTENER_RESPONSE_HANDLER_ID (0x72000203) */
#define TA_CMD_CONTINUE_BLOCKED     4ull        /* TZ_OS_CONTINUE_BLOCKED_REQUEST_ID (0x72000204) */
#define TA_SVC_INFO             6ull            /* QSEECOM_TZ_SVC_INFO */
#define TA_CMD_APP_START        1ull            /* QSEOS_APP_START_COMMAND (0x72000101) */
#define TA_CMD_APP_SHUTDOWN     2ull            /* QSEOS_APP_SHUTDOWN_COMMAND (0x72000102) */
#define TA_CMD_APP_SEND         1ull            /* QSEECOM_TZ_CMD_APP_SEND */
#define TA_CMD_APP_LOOKUP       3ull            /* QSEECOM_TZ_CMD_APP_LOOKUP */
#define TA_CMD_APP_REGION       5ull            /* QSEOS_APP_REGION_NOTIFICATION (0x72000105) */
#define TA_CMD_LOAD_SERV_IMG    7ull            /* TZ_OS_LOAD_SERVICES_IMAGE_ID (0x72000107: cmnlib) */
#define TA_CMD_INFO_VERSION     3ull            /* QSEECOM_TZ_CMD_INFO_VERSION */
#define TA_CMD_IS_AVAILABLE     1ull            /* SCM_IS_CALL_AVAILABLE, vayu_pas.c:1772 */
#define TA_SCM_64               (1ull << 30)    /* the 64-bit convention, vayu_pas.c:1761 */

#define TA_FUNCTION(owner, service, command) \
	(((uint64_t)(owner) << 24) | ((uint64_t)(service) << 8) | (uint64_t)(command))

/* The argument types, two bits each from bit 4: a value, a read-only buffer, a read-write one. */
#define TA_ARG_VALUE            0ull
#define TA_ARG_RO               1ull
#define TA_ARG_RW               2ull
#define TA_ARGS(count, t0, t1, t2, t3, t4) \
	((uint64_t)(count) | (uint64_t)(t0) << 4 | (uint64_t)(t1) << 6 | (uint64_t)(t2) << 8 | \
	 (uint64_t)(t3) << 10 | (uint64_t)(t4) << 12)

/* QSEEOS's answers (ml-qcom_scm.c:81-91) */
#define TA_RESULT_SUCCESS       0ull
#define TA_RESULT_INCOMPLETE    1ull            /* the call is not finished: it is made again */
#define TA_RESULT_LISTENER      2ull            /* an answer for a listener this kernel does not run */
#define TA_RESULT_FAILURE       0xffffffffull
#define TA_RESP_TYPE_APP_ID     0xee01ull
#define TA_RESP_TYPE_LISTENER   0xee02ull
#define TA_FEATURE_VERSION      10ull           /* what Linux asks its version for, ml-qcom_scm.c:1614 */
#define TA_VMID_TZ              1u              /* the secure world's VMID, as MEM_PROT_ASSIGN names it
						 * (bsd/dev/vayu_fp.c's FP_QSEE_VMID_TZ, i27's TA_VMID_SM) */

#define TA_TRIES                8u              /* INCOMPLETE: asked again, this many times at most */

/* ---- the ELF/MDT image (Linux's mdt_loader.c rules, as vayu_pas.c:2065-2185 applies them) ----- */

#define TA_MAX_SEGMENTS         32u
#define TA_ELF_CLASS_32         1u
#define TA_ELF_CLASS_64         2u
#define TA_PT_LOAD              1u
#define TA_MDT_HASH(flags)      ((((flags) >> 24) & 7u) == 2u)
#define TA_MDT_RELOCATABLE      (1u << 27)

struct ta_segment {
	const uint8_t *file;            /* the .bNN this segment comes from, NULL when it has none */
	uint64_t file_alloc;            /* bytes of ours holding it, 0: the small image's own memory */
	uint32_t offset;                /* where it goes, from the image's lowest address */
	uint32_t file_offset;           /* p_offset in the ELF file (for QSEEOS_APP_START) */
	uint32_t file_size;             /* bytes in the file */
	uint32_t memory_size;           /* bytes in the image (the rest is zero) */
};

struct ta_image {
	const uint8_t *header;
	uint64_t header_size;           /* the .mdt as it was read */
	uint64_t header_alloc;
	struct ta_segment segment[TA_MAX_SEGMENTS];
	uint32_t segments;
	uint32_t elf_class;
	uint32_t hashes;                /* bytes of hashes in the header, if it carries them */
	uint32_t lowest;                /* the lowest address a loadable segment asks for */
	uint32_t relocatable;
	uint64_t files;                 /* bytes of .bNN files */
	uint64_t size;                  /* page-aligned footprint, from the lowest address */
};

/* ---- state ----------------------------------------------------------------------------------- */

static uint32_t ta_level;                       /* vayu_fp_real: 0 nothing, 1 the device, 2 and up this */
static bool ta_load;                            /* vayu_fp_ta_load=1: the image may be written */
static bool ta_start_enabled;
static bool ta_start_notif;                     /* vayu_fp_ta_notif=1: call 0x72000105 secapp-region before APP_START */
static bool ta_start_imgbody;                   /* vayu_fp_ta_imgbody=1: pass img_len = img_end - mdt_len */
static bool ta_start_cmnlib;                    /* vayu_fp_ta_cmnlib=1: load cmnlib via 0x72000107 before ELF32 TA */
static vm_offset_t ta_start_pre_va;
static uint8_t *ta_page_gf;                     /* <4GiB shared payload page for Goodix tz_app_cmd_handler */
static uint64_t ta_page_gf_phys;
#define TA_MAX_PNUM_4G ((ppnum_t)((4ULL << 30) >> PAGE_SHIFT) - 1)
#define TA_START_PRE_SIZE (5u * 1024u * 1024u)                   /* vayu_fp_ta_start=1: QSEEOS_APP_START (0x72000101) */
static bool ta_scm;                             /* vayu_fp_ta_scm=1: the QSEECOM calls may be made */
static bool ta_region;                          /* vayu_fp_ta_region=1: the region may be written */
static bool ta_region_bad;                      /* a write there did not come back: none follows */
static char ta_name[VAYU_FP_TA_NAME_MAX] = "gfvayu";
static uint64_t ta_convention = TA_SCM_64;      /* what TrustZone answered, as vayu_pas.c:1775 */
static bool ta_convention_settled;
static bool ta_convention_found;                /* the settlement found the app manager */
static bool ta_quiescing;                       /* the loader's way back: no further call */

static vm_offset_t ta_mapped;                   /* the region, once mapped */
static bool ta_map_tried;

/*
 * Our four pages, and the one state their allocation has: they are taken once per boot, given to
 * the secure world once, and never given back (an address TrustZone holds must not be reused by
 * anything else).  A failure is remembered with its errno and said once.
 */
static uint8_t *ta_page_name;
static uint64_t ta_page_name_phys;
static uint8_t *ta_page_request;
static uint64_t ta_page_request_phys;
static uint8_t *ta_page_response;
static uint64_t ta_page_response_phys;
static uint8_t *ta_page_ctl;
static uint64_t ta_page_ctl_phys;
static bool ta_pages_tried;
static int ta_pages_error;

static uint32_t ta_app_id;                      /* QSEEOS's id of the application, 0: not looked up */

static struct ta_image ta_image;
static uint32_t ta_image_state;                /* VAYU_FP_TA_IMAGE_* */
/* The last bundle's figures, kept here because the image itself is released once it is placed. */
static uint32_t ta_image_segments;
static uint32_t ta_image_elf_class;
static uint64_t ta_image_header_bytes;
static uint64_t ta_image_files_bytes;
static uint64_t ta_image_size_bytes;
static uint64_t ta_image_placed_phys;
static bool     ta_tz_abandoned = false;        /* latch if QSEE SMC session was ever abandoned */     /* true once DETECT_SENSOR(1000) + INIT(1001) + INIT_FINISHED(1005) all == 0 */
static uint32_t ta_version_word;               /* QSEEOS's version, 0: not asked */

static LCK_GRP_DECLARE(ta_lock_group, "vayu-fp-ta");
static LCK_MTX_DECLARE(ta_lock_storage, &ta_lock_group);
static lck_mtx_t *const ta_lock = &ta_lock_storage;
static LCK_MTX_DECLARE(ta_gf_lock_storage, &ta_lock_group);
static lck_mtx_t *const ta_gf_lock = &ta_gf_lock_storage;
static LCK_MTX_DECLARE(ta_smc_lock_storage, &ta_lock_group);
static lck_mtx_t *const ta_smc_lock = &ta_smc_lock_storage;

static char ta_report[VAYU_FP_TA_REPORT_MAX];
static size_t ta_report_len;

/*
 * The face this tree's callers speak (see the section at the foot of this file): the interrupt line
 * bsd/dev/vayu_fp.c resolved and handed over, the two dispatch codes it may send, and the two
 * behaviours vayu_fp_f15 names, with vayu_fp_gf_op_id's operation ids.  All of them are 0 or false
 * until a boot argument says otherwise.
 */
static uint32_t ta_calls;                       /* APP_SENDs made this boot */
static int32_t ta_last_result;                  /* what the last command answered (0, or an errno) */
static uint32_t ta_code;                        /* vayu_fp_qsee_code= */
static uint32_t ta_capture_code;                /* vayu_fp_qsee_cap= */
static uint32_t ta_gf_f15;                      /* vayu_fp_f15=N: 1 = arm again when refused, 2 = and settle */
static bool ta_gf_op_id_on;                     /* vayu_fp_gf_op_id=1: one operation id per arm */
static uint64_t ta_gf_op_id;
static volatile int ta_gf_cancel_req;           /* the AUTH's wait stops between two touches */
static vm_offset_t ta_irq_pin;                  /* the interrupt line's io register, 0: not watched */

/* ---- the clock the placement's budget is measured on ------------------------------------------ */

static uint64_t
ta_now_us(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/* ---- the log: one line to the kernel's log and kept for the report ---------------------------- */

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
	snprintf(line, sizeof(line), "vayu-fp-ta: %s", text);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {
		(printf)("%s", line);
	}
	if (ta_report_len + strlen(line) < sizeof(ta_report)) {
		memcpy(ta_report + ta_report_len, line, strlen(line));
		ta_report_len += strlen(line);
	}
	return length;
}

/* ---- our own pages: the buffers TrustZone reads ------------------------------------------------ */

/*
 * One page, mapped where the kernel put it, given to the secure world with MEM_PROT_ASSIGN (the
 * step vayu_pas.c:1770 does for a remote processor's memory and vayu_rmtfs.c:434 for the modem's
 * buffer).  The mapping stays as kalloc_data() made it -- cacheable -- and every write is flushed to
 * the point of coherency before a call, which is what makes TrustZone's non-caching view of it
 * current.
 */
static bool
ta_no_assign_allowed(void)
{
	uint32_t v = 0;

	return PE_parse_boot_argn("vayu_fp_ta_no_assign", &v, sizeof(v)) && v != 0;
}

static uint8_t *
ta_page_get(uint8_t **page, uint64_t *physical, const char *what, int *error)
{
	bool no_assign = ta_no_assign_allowed();

	*error = 0;
	if (*page != NULL) {
		return *page;
	}
	{
		vm_offset_t va = 0;
		const ppnum_t max_4g = (ppnum_t)((4ULL << 30) >> PAGE_SHIFT) - 1;
		if (kmem_alloc_contig(kernel_map, &va, PAGE_SIZE, PAGE_MASK, max_4g, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS || va == 0) {
			note("no <4GiB contiguous page for the %s\n", what);
			*error = ENOMEM;
			return NULL;
		}
		*page = (uint8_t *)va;
	}
	*physical = kvtophys((vm_offset_t)*page);
	if (*physical == 0 || (*physical & (uint64_t)PAGE_MASK) != 0 ||
	    *physical + PAGE_SIZE > 0x100000000ULL) {
		note("the %s's page is at %#llx, unusable for TrustZone\n", what,
		    (unsigned long long)*physical);
		kmem_free(kernel_map, (vm_offset_t)*page, PAGE_SIZE);
		*page = NULL;
		*physical = 0;
		*error = EFAULT;
		return NULL;
	}
	if (no_assign) {
		FlushPoC_DcacheRegion((vm_offset_t)*page, PAGE_SIZE);
		note("the %s is at %#llx (vayu_fp_ta_no_assign=1, contig<4GiB, HLOS direct to TZ)\n", what,
		    (unsigned long long)*physical);
		return *page;
	}
	if (vayu_scm_assign_shared(*physical, PAGE_SIZE, TA_VMID_TZ) != 0) {
		note("TrustZone did not take the %s at %#llx (VMID %u): nothing is sent\n", what,
		    (unsigned long long)*physical, TA_VMID_TZ);
		kmem_free(kernel_map, (vm_offset_t)*page, PAGE_SIZE);
		*page = NULL;
		*physical = 0;
		*error = EIO;
		return NULL;
	}
	note("the %s is at %#llx, given to TrustZone (VMID %u)\n", what, (unsigned long long)*physical,
	    TA_VMID_TZ);
	return *page;
}

/* All four, or the errno of the one that failed; taken once and remembered. */
static int
ta_pages(void)
{
	int error = 0;

	if (ta_page_name != NULL && ta_page_request != NULL && ta_page_response != NULL &&
	    ta_page_ctl != NULL) {
		return 0;
	}
	if (ta_pages_tried && ta_pages_error != 0) {
		return ta_pages_error;
	}
	ta_pages_tried = true;
	ta_pages_error = 0;
	if (ta_page_get(&ta_page_name, &ta_page_name_phys, "application's name", &error) == NULL ||
	    ta_page_get(&ta_page_request, &ta_page_request_phys, "request", &error) == NULL ||
	    ta_page_get(&ta_page_response, &ta_page_response_phys, "answer", &error) == NULL ||
	    ta_page_get(&ta_page_ctl, &ta_page_ctl_phys, "call's spill", &error) == NULL) {
		ta_pages_error = error != 0 ? error : ENOMEM;
		return ta_pages_error;
	}
	return 0;
}

/* ---- the qseecom region: the image's window, and nothing else ---------------------------------- */

/*
 * Mapped once and only when a boot gave both arguments that allow a write (vayu_fp_ta_load,
 * vayu_fp_ta_region): the region is the secure world's, and touching it is the one thing in this
 * file that a boot which only asked for the sensor must not do.  A failure is remembered and said
 * once; no address is written before this succeeds.
 */
static uint8_t *
ta_region_window(void)
{
	if (ta_mapped != 0) {
		return (uint8_t *)ta_mapped;
	}
	if (ta_map_tried) {
		return NULL;
	}
	if (!ta_region || (!ta_load && !ta_start_enabled)) {
		note("the qseecom region is not mapped: vayu_fp_ta_region=1 and vayu_fp_ta_load=1 are what "
		    "allow it (this boot has region %u, load %u)\n", ta_region ? 1 : 0, ta_load ? 1 : 0);
		ta_map_tried = true;
		return NULL;
	}
	ta_map_tried = true;
	ta_mapped = ml_io_map_unmappable((vm_offset_t)TA_SHARED_PHYS, (vm_size_t)TA_SHARED_SIZE, VM_WIMG_WCOMB);
	if (ta_mapped == 0) {
		note("the qseecom region at %#llx (%#llx bytes) cannot be mapped\n", TA_SHARED_PHYS, TA_SHARED_SIZE);
		return NULL;
	}
	note("the qseecom region at %#llx (%#llx bytes) is mapped at %#llx\n", TA_SHARED_PHYS, TA_SHARED_SIZE,
	    (uint64_t)ta_mapped);
	return (uint8_t *)ta_mapped;
}

static uint64_t
ta_phys(uint64_t offset)
{
	return TA_SHARED_PHYS + offset;
}

/* (byte by byte: the mapping is write-combining, and nothing here needs to be fast) */
static uint8_t *
ta_at(uint64_t offset)
{
	uint8_t *window = ta_region_window();

	return window != NULL ? window + offset : NULL;
}

static bool
ta_put(uint64_t offset, const void *source, size_t length)
{
	volatile uint8_t *target = ta_at(offset);
	const uint8_t *bytes = source;

	if (target == NULL) {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		target[i] = bytes[i];
	}
	return true;
}

static bool
ta_get(uint64_t offset, void *target, size_t length)
{
	const volatile uint8_t *source = ta_at(offset);
	uint8_t *bytes = target;

	if (source == NULL) {
		memset(bytes, 0, length);
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		bytes[i] = source[i];
	}
	return true;
}

static bool
ta_zero(uint64_t offset, size_t length)
{
	volatile uint8_t *target = ta_at(offset);

	if (target == NULL) {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		target[i] = 0;
	}
	return true;
}

/* ---- files: the root's /fw, as bsd/dev/vayu_pas.c:2146-2200 reads them (this tree has no small image) --- */

static const uint8_t *
ta_root_file(const char *name, uint64_t limit, uint64_t *size)
{
	static const char *const dirs[] = { "/fw", "/private/bootstrap/fw", "/redwood/fw" };
	char path[128];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	if (rootvnode == NULLVP) {
		return NULL;
	}
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		snprintf(path, sizeof(path), "%s/%s", dirs[i], name);
		if (vnode_lookup(path, 0, &vnode, context) == 0) {
			break;
		}
		vnode = NULLVP;
	}
	if (vnode == NULLVP) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    (uint64_t)attributes.va_data_size > limit) {
		vnode_put(vnode);
		return NULL;
	}
	data = kalloc_data((vm_size_t)attributes.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		return NULL;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		note("%s: read error %d, %d bytes left\n", path, error, left);
		kfree_data(data, (vm_size_t)attributes.va_data_size);
		return NULL;
	}
	*size = (uint64_t)attributes.va_data_size;
	return data;
}

/*
 * The root's /fw first, as bsd/dev/vayu_pas.c's image_file() reads an image, and then the phone's own
 * firmware partition (bsd/dev/vayu_fw_part.c, behind the loader's fw_part=1 boot argument, which the
 * 8796 line's hakios_image_file_once() used to be for the small image); *allocated: bytes of ours, to
 * be given back once the image is placed.
 */
static const uint8_t *
ta_file(const char *name, uint64_t limit, uint64_t *size, uint64_t *allocated)
{
	const uint8_t *data;
	uint64_t part_size = 0;

	data = ta_root_file(name, limit, size);
	if (data != NULL) {
		*allocated = *size;
		return data;
	}
	data = vayu_fw_part_file(name, &part_size);
	if (data == NULL) {
		return NULL;
	}
	if (part_size == 0 || part_size > limit) {
		note("%s: %llu bytes is not a size this loader takes (limit %llu)\n", name, part_size, limit);
		{ void *tmp_ = __DECONST(void *, data); kfree_data(tmp_, (vm_size_t)part_size); }
		return NULL;
	}
	*size = part_size;
	*allocated = part_size;
	return data;
}

static void
ta_image_forget(struct ta_image *image)
{
	for (uint32_t s = 0; s < image->segments; s++) {
		if (image->segment[s].file_alloc != 0) {
			{ void *tmp_ = __DECONST(void *, image->segment[s].file); kfree_data(tmp_, (vm_size_t)image->segment[s].file_alloc); image->segment[s].file = NULL; }
		}
		image->segment[s].file = NULL;
		image->segment[s].file_alloc = 0;
	}
	image->segments = 0;
	if (image->header_alloc != 0) {
		{ void *tmp_ = __DECONST(void *, image->header); kfree_data(tmp_, (vm_size_t)image->header_alloc); image->header = NULL; }
	}
	image->header = NULL;
	image->header_alloc = 0;
	image->header_size = 0;
	image->files = 0;
	image->size = 0;
	image->hashes = 0;
	image->lowest = 0;
	image->relocatable = 0;
	image->elf_class = 0;
}

/* ---- the ELF/MDT image: read, check, and place ------------------------------------------------ */

static uint16_t
le16(const uint8_t *bytes)
{
	return (uint16_t)(bytes[0] | bytes[1] << 8);
}

static uint32_t
le32(const uint8_t *bytes)
{
	return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint64_t
le64(const uint8_t *bytes)
{
	return (uint64_t)le32(bytes) | (uint64_t)le32(bytes + 4) << 32;
}

/*
 * One program header, read the way its class lays it out: ELF32 keeps p_offset, p_paddr, p_filesz,
 * p_memsz and p_flags at 4, 12, 16, 20 and 24 of a 32-byte record, ELF64 at 8, 24, 32, 40 and 4 of
 * a 56-byte one (System V gABI; the same fields Linux's mdt_loader.c reads through elf32_phdr and
 * elf64_phdr).
 */
static void
phdr_read(const uint8_t *record, uint32_t elf_class, uint32_t *type, uint32_t *file_offset, uint32_t *paddr,
    uint32_t *file_size, uint32_t *memory_size, uint32_t *flags)
{
	if (elf_class == TA_ELF_CLASS_64) {
		*type = le32(record);
		*flags = le32(record + 4);
		*file_offset = (uint32_t)le64(record + 8);
		*paddr = (uint32_t)le64(record + 24);
		*file_size = (uint32_t)le64(record + 32);
		*memory_size = (uint32_t)le64(record + 40);
	} else {
		*type = le32(record);
		*file_offset = le32(record + 4);
		*paddr = le32(record + 12);
		*file_size = le32(record + 16);
		*memory_size = le32(record + 20);
		*flags = le32(record + 24);
	}
}

/*
 * The header and every segment, or false with the reason said.  The rules are Linux's
 * mdt_loader.c as vayu_pas.c applies them: only PT_LOAD segments that are not the hashes are
 * placed (bit 25 of p_flags' top byte marks a hash segment, bit 27 a relocatable image), a
 * segment may not be larger in its file than in its memory, and the .bNN file of a segment has
 * exactly the bytes the header says.
 */
static bool
ta_image_read(struct ta_image *image)
{
	char name[VAYU_FP_TA_NAME_MAX + 8];
	const uint8_t *header;
	uint64_t header_size = 0, header_alloc = 0, files = 0;
	uint32_t phoff, phentsize, phnum, entry, records, highest = 0;
	uint32_t type, file_offset, paddr, file_size, memory_size, flags;

	ta_image_forget(image);
	snprintf(name, sizeof(name), "%s.mdt", ta_name);
	header = ta_file(name, TA_HEADER_LIMIT, &header_size, &header_alloc);
	if (header == NULL) {
		note("no /fw/%s and nothing of that name in the small image: the application cannot be read\n", name);
		return false;
	}
	image->header = header;
	image->header_size = header_size;
	image->header_alloc = header_alloc;
	if (header_size < 52 || memcmp(header, "\177ELF", 4) != 0 || (header[4] != TA_ELF_CLASS_32 &&
	    header[4] != TA_ELF_CLASS_64) || header[5] != 1) {
		note("%s is not an ELF image this loader reads (%02x %02x %02x %02x, class %u, data %u, %llu bytes)\n",
		    name, header[0], header[1], header[2], header[3], header_size >= 6 ? header[4] : 0,
		    header_size >= 6 ? header[5] : 0, header_size);
		goto fail;
	}
	image->elf_class = header[4];
	if (image->elf_class == TA_ELF_CLASS_64) {
		if (header_size < 64) {
			goto fail;
		}
		phoff = (uint32_t)le64(header + 32);
		phentsize = le16(header + 54);
		phnum = le16(header + 56);
		entry = 56;
	} else {
		phoff = le32(header + 28);
		phentsize = le16(header + 42);
		phnum = le16(header + 44);
		entry = 32;
	}
	if (phnum == 0 || phnum > TA_MAX_SEGMENTS || phentsize < entry || (uint64_t)phoff + (uint64_t)phentsize * phnum > header_size) {
		note("%s: %u program headers of %u bytes at %u do not fit its %llu bytes\n", name, phnum, phentsize, phoff,
		    header_size);
		goto fail;
	}
	records = phnum;
	image->lowest = ~0u;
	for (uint32_t i = 0; i < records; i++) {
		phdr_read(header + phoff + (uint64_t)phentsize * i, image->elf_class, &type, &file_offset, &paddr, &file_size,
		    &memory_size, &flags);
		if (TA_MDT_HASH(flags)) {
			image->hashes = file_size;
		}
		if (type != TA_PT_LOAD || TA_MDT_HASH(flags) || memory_size == 0) {
			continue;
		}
		image->relocatable |= (flags & TA_MDT_RELOCATABLE) != 0;
		image->lowest = paddr < image->lowest ? paddr : image->lowest;
	}
	if (image->lowest == ~0u) {
		note("%s carries no loadable segment\n", name);
		goto fail;
	}
	for (uint32_t i = 0; i < records; i++) {
		phdr_read(header + phoff + (uint64_t)phentsize * i, image->elf_class, &type, &file_offset, &paddr, &file_size,
		    &memory_size, &flags);
		if (type != TA_PT_LOAD || TA_MDT_HASH(flags) || memory_size == 0) {
			continue;
		}
		if (paddr < image->lowest || file_size > memory_size ||
		    (uint64_t)(paddr - image->lowest) + memory_size > TA_IMAGE_SIZE) {
			note("%s: segment %u (%#x, %#x bytes) is not within the image's memory (lowest %#x, %#llx bytes)\n",
			    name, i, paddr, memory_size, image->lowest, TA_IMAGE_SIZE);
			goto fail;
		}
		image->segment[image->segments].offset = paddr - image->lowest;
		image->segment[image->segments].file_offset = file_offset;
		image->segment[image->segments].file_size = file_size;
		image->segment[image->segments].memory_size = memory_size;
		image->segment[image->segments].file = NULL;
		image->segment[image->segments].file_alloc = 0;
		if (file_size != 0) {
			uint64_t segment_size = 0;

			snprintf(name, sizeof(name), "%s.b%02u", ta_name, i);
			image->segment[image->segments].file = ta_file(name, TA_IMAGE_SIZE, &segment_size,
			    &image->segment[image->segments].file_alloc);
			if (image->segment[image->segments].file == NULL) {
				goto fail;
			}
			if (segment_size != file_size) {
				note("%s has %llu bytes, the header says %u\n", name, segment_size, file_size);
				image->segments++;      /* (from here its file is given back with the rest) */
				goto fail;
			}
			files += segment_size;
		}
		image->segments++;
		highest = paddr + memory_size > highest ? paddr + memory_size : highest;
	}
	if (image->segments == 0 || (image->hashes != 0 && (uint64_t)phoff + (uint64_t)phentsize * phnum + image->hashes != header_size)) {
		note("%s: %u segments and %u bytes of hashes do not add up to its %llu bytes (headers end at %llu)\n", name,
		    image->segments, image->hashes, header_size, (uint64_t)phoff + (uint64_t)phentsize * phnum);
		goto fail;
	}
	image->files = files;
	image->size = (((uint64_t)highest - image->lowest) + 0xfffull) & ~0xfffull;
	if (image->size == 0 || image->size > TA_IMAGE_SIZE) {
		note("%s: the image would be %llu bytes, the region has %#llx for it\n", name, image->size, TA_IMAGE_SIZE);
		goto fail;
	}
	note("%s: %s, %u segments, %llu header bytes (%u of hashes), %llu bytes of files, %llu bytes of image from %#x%s\n",
	    name, image->elf_class == TA_ELF_CLASS_64 ? "ELF64" : "ELF32", image->segments, header_size, image->hashes,
	    files, image->size, image->lowest, image->relocatable ? ", relocatable" : "");
	return true;
fail:
	ta_image_forget(image);
	return false;
}

/*
 * The image written at TA_IMAGE_OFF: one pattern first, so that a window this kernel may not write
 * says so before two megabytes of it are written; then every segment's file bytes, the rest of its
 * memory zeroed, and the file bytes read back and compared.  Returns false and says why if the
 * pattern does not come back, a segment cannot be written, a byte differs, or the whole placement
 * takes longer than TA_PLACE_BUDGET_US (a read of write-combining memory that stalls is a stall
 * this file must not sit in).  Any failure latches ta_region_bad: nothing is written there again
 * during this boot.
 */
static bool
ta_image_place(struct ta_image *image, uint64_t *placed)
{
	uint64_t wrong = 0, written = 0, cleared = 0, pattern = TA_PLACE_MAGIC, back = 0;
	uint64_t deadline;
	uint8_t check[TA_PLACE_CHECK];

	if (ta_region_bad) {
		note("the region is marked unusable by an earlier write: nothing more is written there\n");
		return false;
	}
	if (ta_region_window() == NULL) {
		return false;
	}
	/*
	 * The preflight: eight bytes just past the image's footprint, which no segment covers, written
	 * and read back before the image itself.  A window the AP may not write, or one that is not
	 * memory at all, answers with something else -- or with the bus error the caller then reports --
	 * and this is the smallest write that can say so.
	 */
	if (!ta_put(TA_IMAGE_OFF + image->size, &pattern, sizeof(pattern))) {
		note("the region at %#llx cannot be written at all: no image is placed\n",
		    ta_phys(TA_IMAGE_OFF + image->size));
		ta_region_bad = true;
		return false;
	}
	/* the barrier the write needs before it is read back (a write-combining buffer is not memory) */
	FlushPoC_DcacheRegion((vm_offset_t)(ta_mapped + TA_IMAGE_OFF + image->size), sizeof(pattern));
	if (!ta_get(TA_IMAGE_OFF + image->size, &back, sizeof(back))) {
		note("the region at %#llx cannot be written at all: no image is placed\n",
		    ta_phys(TA_IMAGE_OFF + image->size));
		ta_region_bad = true;
		return false;
	}
	if (back != pattern) {
		note("the region at %#llx does not keep what is written there (%#llx came back for %#llx): "
		    "no image is placed, and nothing else is written in this boot\n",
		    ta_phys(TA_IMAGE_OFF + image->size), back, pattern);
		ta_region_bad = true;
		return false;
	}
	note("the region at %#llx kept the pattern: about to write the image there (%llu bytes) and read "
	    "it back\n", ta_phys(TA_IMAGE_OFF + image->size), image->size);
	deadline = ta_now_us() + TA_PLACE_BUDGET_US;
	if (!ta_zero(TA_IMAGE_OFF, (size_t)image->size)) {
		ta_region_bad = true;
		return false;
	}
	for (uint32_t s = 0; s < image->segments; s++) {
		if (!ta_put(TA_IMAGE_OFF + image->segment[s].offset, image->segment[s].file,
		    image->segment[s].file_size)) {
			ta_region_bad = true;
			return false;
		}
		written += image->segment[s].file_size;
		cleared += image->segment[s].memory_size - image->segment[s].file_size;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(ta_mapped + TA_IMAGE_OFF), (size_t)image->size);
	/*
	 * Only the bytes that came from a file are compared: the zero fill is what the preflight and
	 * the write already covered, and reading four megabytes of write-combining memory back costs
	 * far more than the comparison is worth.
	 */
	{
		uint64_t done = 0;

		for (uint32_t s = 0; s < image->segments; s++) {
			uint32_t at = 0;

			while (at < image->segment[s].file_size) {
				size_t n = image->segment[s].file_size - at < sizeof(check) ?
				    image->segment[s].file_size - at : sizeof(check);

				if (ta_now_us() >= deadline) {
					note("the read-back passed its %llu us budget after %llu bytes: the "
					    "region at %#llx is not answering the way memory does, so no image "
					    "is claimed here\n", TA_PLACE_BUDGET_US, done, ta_phys(TA_IMAGE_OFF));
					ta_region_bad = true;
					return false;
				}
				if (!ta_get(TA_IMAGE_OFF + image->segment[s].offset + at, check, n)) {
					ta_region_bad = true;
					return false;
				}
				for (size_t i = 0; i < n; i++) {
					wrong += check[i] != image->segment[s].file[at + i];
				}
				at += (uint32_t)n;
				done += n;
			}
		}
	}
	note("%u segments, %llu bytes written and %llu cleared; read back, %llu bytes differ\n", image->segments,
	    written, cleared, wrong);
	if (wrong != 0) {
		ta_region_bad = true;
		return false;
	}
	*placed = ta_phys(TA_IMAGE_OFF);
	return true;
}

/* ---- TrustZone: the QSEECOM calls --------------------------------------------------------------- */

/*
 * One call, composed the way this kernel composes the SIP ones (vayu_pas.c:1779-1794): the function
 * word and the four values the same way, and the answer read from x1..x3, which is what QSEEOS
 * answers in.  The shared lock is vayu_scm.c's; what is for the log.
 */
static int32_t
ta_ask(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t fourth, uint64_t answer[3])
{
	int32_t result;

	function |= ta_convention;
	note("about to ask TrustZone %s: smc %#llx (%#llx, %#llx, %#llx, %#llx)\n", what, function, first, second, third,
	    fourth);
	result = vayu_scm_call_answers(function, arguments, first, second, third, fourth, answer);
	if (result == VAYU_SCM_INTERRUPTED) {
		ta_tz_abandoned = true;
		note("TrustZone keeps saying the call was interrupted (latching ta_tz_abandoned)\n");
		return -1;
	}
	note("TrustZone returns %d, answer %#llx %#llx %#llx\n", result, answer[0], answer[1], answer[2]);
	return result;
}

/* TrustZone's answer, with the protocol's "not finished, ask again" honoured and repeated. */
static int32_t
ta_qseos(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t fourth, uint64_t answer[3])
{
	for (unsigned attempt = 0; attempt < TA_TRIES; attempt++) {
		int32_t result = ta_ask(what, function, arguments, first, second, third, fourth, answer);

		if (result != 0) {
			return result;
		}
		if (answer[0] != TA_RESULT_INCOMPLETE || answer[1] == TA_RESP_TYPE_LISTENER) {
			return 0;
		}
		note("%s: TrustZone says the call is not finished: asking again\n", what);
	}
	note("%s: TrustZone never finished the call (asked %u times)\n", what, TA_TRIES);
	return -1;
}

/* A completed call whose first word is QSEEOS's result: 0, or the errno it means. */
static int
ta_expect(const char *what, const uint64_t answer[3])
{
	switch (answer[0]) {
	case TA_RESULT_SUCCESS:
		return 0;
	case TA_RESULT_FAILURE:
		note("%s: TrustZone says there is no such application or command (failure)\n", what);
		return ENOENT;
	case TA_RESULT_LISTENER:
		note("%s: the application needs a listener this kernel does not run (type %#llx, listener %#llx): no reply "
		    "is sent and the request is not answered\n", what, answer[1], answer[2]);
		return EIO;
	default:
		note("%s: TrustZone answers %#llx, which this interface does not define\n", what, answer[0]);
		return EIO;
	}
}

/* Whether TrustZone says one function of the QSEECOM interface is there at all. */
static int
ta_available(uint64_t function)
{
	uint64_t answer[3] = { 0, 0, 0 };

	if (ta_ask("whether the QSEECOM interface answers", TA_FUNCTION(TA_OWNER_SIP, TA_SVC_INFO, TA_CMD_IS_AVAILABLE),
	    TA_ARGS(1, TA_ARG_VALUE, 0, 0, 0, 0), function, 0, 0, 0, answer) != 0) {
		return 0;
	}
	return answer[0] == 1 ? 1 : 0;
}

/*
 * Which convention the QSEECOM interface answers in, asked the way vayu_pas_supported() asks it
 * (vayu_pas.c:1944-1960): the 64-bit calls first, the 32-bit ones if those are not there.  The
 * answer is also what decides whether a call is made at all: an interface that says it is not there
 * is not asked, because an SMC into a function number TrustZone has no handler for is the one thing
 * here that cannot be turned into an errno.
 */
static bool
ta_settle_convention(void)
{
	uint64_t lookup = TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_APP_MGR, TA_CMD_APP_LOOKUP);

	if (ta_convention_settled) {
		return ta_convention_found;
	}
	ta_convention_settled = true;
	ta_convention_found = false;
	ta_convention = TA_SCM_64;
	if (ta_available(lookup) == 1) {
		note("the QSEECOM interface answers the 64-bit calls\n");
		ta_convention_found = true;
		return true;
	}
	ta_convention = 0;
	if (ta_available(lookup) == 1) {
		note("the QSEECOM interface answers the 32-bit calls only\n");
		ta_convention_found = true;
		return true;
	}
	ta_convention = TA_SCM_64;
	note("TrustZone answers neither convention for the QSEECOM app manager: the interface is not there, "
	    "and no lookup or command is attempted\n");
	return false;
}

/* QSEECOM's version, which is also how Linux checks that the interface exists (ml-qcom_scm.c:1787). */
static int
ta_version(uint32_t *version)
{
	uint64_t answer[3] = { 0, 0, 0 };

	if (ta_ask("for the QSEECOM version", TA_FUNCTION(TA_OWNER_SIP, TA_SVC_INFO, TA_CMD_INFO_VERSION),
	    TA_ARGS(1, TA_ARG_VALUE, 0, 0, 0, 0), TA_FEATURE_VERSION, 0, 0, 0, answer) != 0) {
		return EIO;
	}
	*version = (uint32_t)answer[0];
	note("QSEECOM's version word is %#x\n", *version);
	return 0;
}

/*
 * The application's name into its own page, which TrustZone reads as a read-write buffer.  The page
 * is ours and is handed to the secure world with MEM_PROT_ASSIGN (ta_page_get), so a lookup does not
 * need the qseecom region at all -- and a boot that asks for a lookup therefore writes nothing into
 * the region the secure world owns.
 */
static bool
ta_name_write(void)
{
	size_t length = strnlen(ta_name, sizeof(ta_name));

	if (length == 0 || length >= sizeof(ta_name)) {
		note("the application's name is empty\n");
		return false;
	}
	if (ta_pages() != 0) {
		return false;
	}
	memset(ta_page_name, 0, PAGE_SIZE);
	memcpy(ta_page_name, ta_name, length);
	FlushPoC_DcacheRegion((vm_offset_t)ta_page_name, PAGE_SIZE);
	return true;
}

/* QSEEOS APP_LOOKUP: the application's id, what the requests are addressed to. */
static int
ta_lookup(uint32_t *app_id)
{
	uint64_t answer[3] = { 0, 0, 0 };
	size_t length = strnlen(ta_name, sizeof(ta_name));
	int32_t result;

	if (!ta_name_write()) {
		return EIO;
	}
	result = ta_qseos("whether the application is there", TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_APP_MGR,
	    TA_CMD_APP_LOOKUP), TA_ARGS(2, TA_ARG_RW, TA_ARG_VALUE, 0, 0, 0), ta_page_name_phys, length, 0, 0,
	    answer);
	if (result != 0) {
		return EIO;
	}
	if (answer[0] != TA_RESULT_SUCCESS) {
		return ta_expect("the lookup", answer);
	}
	if (answer[1] != TA_RESP_TYPE_APP_ID) {
		note("the lookup answers type %#llx, not an application id (%#llx)\n", answer[1], TA_RESP_TYPE_APP_ID);
		return EIO;
	}
	*app_id = (uint32_t)answer[2];
	note("the application \"%s\" is %u in the secure world\n", ta_name, *app_id);
	return 0;
}

/*
 * QSEEOS APP_START (0x72000101), gated on vayu_fp_ta_start=1 (default 0):
 * Packs gfvayu.mdt at offset 0 and each PT_LOAD .bNN segment at its ELF p_offset inside a single
 * < 4 GiB contiguous DMA buffer (HLOS direct, no XPU qseecom_region write needed) and calls TZ.
 */
static int ta_send(uint32_t app_id, const void *request, uint32_t request_length,
    void *response, uint32_t response_capacity, uint32_t *response_length);

/*
 * Goodix gfvayu tz_app_cmd_handler (0x4b5ac in gfvayu.b02) exact binary ABI:
 *   req (40 B) sent via QSEEOS APP_SEND; payload lives in a 64-byte-aligned <4GiB shared page.
 *   operation_id = 1 -> gf_ta_invoke_cmd_entry_point(cmd_id, payload, payload_len >= 96).
 */
struct gf_qsee_cmd {
	uint32_t data_addr;
	uint32_t pad_04;
	uint32_t cmd_token_id;
	uint32_t operation_id;
	uint64_t timestamp;
	uint32_t log_len_flag;
	uint32_t pad_1c;
	uint32_t cmd_id;
	uint32_t payload_len;
} __attribute__((packed));

struct gf_qsee_rsp {
	int32_t  ta_result;
	int32_t  qsee_status;
} __attribute__((packed));

static uint32_t ta_gf_token = 1;
static bool     ta_gf_real_enabled = false;     /* vayu_fp_gf_real=1 (default 0): exact Goodix GF_CMD_* ABI & 384KB DMA */
static bool     ta_gf_auto_enabled = false;
static uint32_t ta_gpfile_mode = 0;             /* vayu_fp_gpfile=0 off (default), 1=contig<4G, 2=qseecom_region */     /* vayu_fp_gf_auto=1 (default 0): run full bringup inside ta_load_start */
static bool     ta_gf_sensor_ready = false;
static uint32_t ta_gf_min_tpl = 0;              /* vayu_fp_min_tpl=N (default 0=TA default 26): GF_CMD_TEST_SET_CONFIG */
static uint32_t ta_gf_drain = 0;                /* vayu_fp_gf_drain=1 (default 0): run PROCESS (step 7) the TA asks for */
static uint32_t ta_gf_img = 0;                  /* vayu_fp_gf_img=1 (default 0): log coarse frame energy per IRQ */
static uint32_t ta_gf_cfg_dump = 0;             /* vayu_fp_gf_cfg_dump=1 (default 0): dump 408-byte g_config once */
#define GF_CFG_LEN      408u
#define GF_CFG_MAX_SET  8u
static struct { uint32_t off; uint32_t val; } ta_gf_cfg_set[GF_CFG_MAX_SET];
static uint32_t ta_gf_cfg_set_count = 0;        /* vayu_fp_gf_cfg_set=off:val[,off:val] */
static uint8_t  ta_gf_cfg[408];
static bool     ta_gf_cfg_valid = false;

static void
ta_gf_cfg_note(const char *why, const uint8_t *cfg)
{
	for (unsigned row = 0; row < GF_CFG_LEN / 16u; row++) {
		const uint32_t *w = (const uint32_t *)(const void *)(cfg + row * 16u);
		note("gf_cfg(%s) +%03x: %08x %08x %08x %08x\n", why, row * 16u, w[0], w[1], w[2], w[3]);
	}
}

static void
ta_gf_cfg_parse_set(const char *text)
{
	const char *p = text;
	ta_gf_cfg_set_count = 0;
	while (*p != 0 && ta_gf_cfg_set_count < GF_CFG_MAX_SET) {
		uint32_t off = 0, val = 0;
		bool seen = false;
		while (*p >= '0' && *p <= '9') { off = off * 10u + (uint32_t)(*p - '0'); p++; }
		if (*p != ':') break;
		p++;
		while (*p >= '0' && *p <= '9') { val = val * 10u + (uint32_t)(*p - '0'); p++; seen = true; }
		if (!seen) break;
		ta_gf_cfg_set[ta_gf_cfg_set_count].off = off;
		ta_gf_cfg_set[ta_gf_cfg_set_count].val = val;
		ta_gf_cfg_set_count++;
		if (*p == ',') p++;
	}
	note("gf_cfg: %u override(s) from vayu_fp_gf_cfg_set\n", ta_gf_cfg_set_count);
}
static uint8_t *ta_gf_big = NULL;               /* 384 KB <4GiB contiguous DMA buffer for GF_CMD_IRQ (327616 B) */
static uint64_t ta_gf_big_phys = 0;
static uint32_t ta_gf_big_size = 0;

/* Exact Goodix gfvayu command IDs from gfvayu.b04 table (0x148b9c) & Android logcat */
#define GF_CMD_DETECT_SENSOR    1000u   /* 576 B, input [504]=0 */
#define GF_CMD_INIT             1001u   /* 384 B */
#define GF_CMD_EXIT             1002u   /* 192 B */
#define GF_CMD_INIT_FINISHED    1005u   /* 192 B */
#define GF_CMD_PRE_ENROLL       1006u   /* 192 B, out [96]=u64 challenge */
#define GF_CMD_ENROLL           1007u   /* 256 B, in [96]=u32 group, [105]=ver, [106..174]=HAT(69B) */
#define GF_CMD_POST_ENROLL      1008u   /* 192 B */
#define GF_CMD_CANCEL           1009u   /* 192 B */
#define GF_CMD_AUTHENTICATE     1010u   /* 192 B, in [96]=u32 group, [104]=u64 op_id */
#define GF_CMD_GET_AUTH_ID      1011u   /* 192 B, out [96]=u64 auth_id */
#define GF_CMD_SAVE             1012u   /* 192 B, in [96]=u32 group, [100]=u32 finger_id */
#define GF_CMD_REMOVE           1013u   /* 192 B, in [96]=u32 group, [100]=u32 finger_id */
#define GF_CMD_SET_ACTIVE_GROUP 1014u   /* 192 B, in [96]=u32 group */
#define GF_CMD_ENUMERATE        1015u   /* 256 B, out [96]=count, [100]=gids[10], [140]=fids[10] (gf_ta_enumerate @ 0x10dbc) */
#define GF_CMD_IRQ              1016u   /* 327616 B (0x4ffc0), in/out [0x4ff9c]=step */
#define GF_CMD_TEST_SET_CONFIG  1058u   /* op=3, 576 B, in/out [96..503]=g_config(408 B), +0x44=enrolling_min_templates */
#define GF_IRQ_STEP_GET_IRQ     1u
#define GF_IRQ_STEP_POLLING     2u
#define GF_IRQ_STEP_PRE_IMG     3u
#define GF_IRQ_STEP_GET_IMG     4u
#define GF_IRQ_STEP_POST_IMG    5u
#define GF_IRQ_STEP_CLEAR_IRQ   6u
#define GF_IRQ_STEP_PROCESS     7u

#define GF_IRQ_LEN              327616u
#define GF_IRQ_OFF_TYPE         96u
#define GF_IRQ_OFF_OP           100u
#define GF_IRQ_OFF_MODE         104u
#define GF_IRQ_OFF_GROUP        0x4fcc0u
#define GF_IRQ_OFF_FINGER       0x4fcc4u
#define GF_IRQ_OFF_REM          0x4fcc8u
#define GF_IRQ_OFF_STEP         0x4ff9cu
#define GF_BIG_DMA_SIZE         (384u * 1024u)

bool vayu_fp_ta_gf_real_enabled(void) { return ta_gf_real_enabled; }
bool vayu_fp_ta_gf_sensor_ready(void) { return ta_gf_sensor_ready; }

/* Minimal RFC 2104 / FIPS 180-4 HMAC-SHA256 for HAT token signing (used only under vayu_fp_gf_real=1) */
static const uint32_t gf_sha256_k[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
	0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
	0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
	0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
	0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
	0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
	0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};
static inline uint32_t gf_rotr32(uint32_t v, unsigned n) { return (v >> n) | (v << (32u - n)); }

static void
gf_sha256(const uint8_t *msg, size_t len, uint8_t out[32])
{
	uint32_t h[8] = {
		0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
		0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
	};
	uint8_t blk[128];
	size_t full = len & ~(size_t)63u;
	size_t rem = len - full;
	uint64_t bits = (uint64_t)len * 8u;

	for (size_t off = 0; off < full; off += 64) {
		const uint8_t *p = msg + off;
		uint32_t w[64], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
		for (unsigned i = 0; i < 16; i++)
			w[i] = ((uint32_t)p[4*i]<<24)|((uint32_t)p[4*i+1]<<16)|((uint32_t)p[4*i+2]<<8)|p[4*i+3];
		for (unsigned i = 16; i < 64; i++) {
			uint32_t s0 = gf_rotr32(w[i-15],7)^gf_rotr32(w[i-15],18)^(w[i-15]>>3);
			uint32_t s1 = gf_rotr32(w[i-2],17)^gf_rotr32(w[i-2],19)^(w[i-2]>>10);
			w[i] = w[i-16] + s0 + w[i-7] + s1;
		}
		for (unsigned i = 0; i < 64; i++) {
			uint32_t s1 = gf_rotr32(e,6)^gf_rotr32(e,11)^gf_rotr32(e,25);
			uint32_t ch = (e & f) ^ (~e & g);
			uint32_t t1 = hh + s1 + ch + gf_sha256_k[i] + w[i];
			uint32_t s0 = gf_rotr32(a,2)^gf_rotr32(a,13)^gf_rotr32(a,22);
			uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t t2 = s0 + maj;
			hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
		}
		h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
	}
	memset(blk, 0, sizeof(blk));
	if (rem != 0) memcpy(blk, msg + full, rem);
	blk[rem] = 0x80;
	size_t pad_len = (rem < 56) ? 64 : 128;
	for (unsigned i = 0; i < 8; i++) blk[pad_len - 8 + i] = (uint8_t)(bits >> (56u - 8u * i));
	for (size_t off = 0; off < pad_len; off += 64) {
		const uint8_t *p = blk + off;
		uint32_t w[64], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
		for (unsigned i = 0; i < 16; i++)
			w[i] = ((uint32_t)p[4*i]<<24)|((uint32_t)p[4*i+1]<<16)|((uint32_t)p[4*i+2]<<8)|p[4*i+3];
		for (unsigned i = 16; i < 64; i++) {
			uint32_t s0 = gf_rotr32(w[i-15],7)^gf_rotr32(w[i-15],18)^(w[i-15]>>3);
			uint32_t s1 = gf_rotr32(w[i-2],17)^gf_rotr32(w[i-2],19)^(w[i-2]>>10);
			w[i] = w[i-16] + s0 + w[i-7] + s1;
		}
		for (unsigned i = 0; i < 64; i++) {
			uint32_t s1 = gf_rotr32(e,6)^gf_rotr32(e,11)^gf_rotr32(e,25);
			uint32_t ch = (e & f) ^ (~e & g);
			uint32_t t1 = hh + s1 + ch + gf_sha256_k[i] + w[i];
			uint32_t s0 = gf_rotr32(a,2)^gf_rotr32(a,13)^gf_rotr32(a,22);
			uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t t2 = s0 + maj;
			hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
		}
		h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
	}
	for (unsigned i = 0; i < 8; i++) {
		out[4*i] = (uint8_t)(h[i]>>24); out[4*i+1] = (uint8_t)(h[i]>>16);
		out[4*i+2] = (uint8_t)(h[i]>>8); out[4*i+3] = (uint8_t)h[i];
	}
}

static void __attribute__((unused))
gf_hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[32])
{
	uint8_t kblk[64], inner[64 + 128], outer[64 + 32], ih[32];
	memset(kblk, 0, sizeof(kblk));
	if (klen > 64) { gf_sha256(key, klen, kblk); }
	else if (klen > 0) { memcpy(kblk, key, klen); }
	for (unsigned i = 0; i < 64; i++) {
		inner[i] = kblk[i] ^ 0x36u;
		outer[i] = kblk[i] ^ 0x5cu;
	}
	if (mlen > 128) mlen = 128;
	memcpy(inner + 64, msg, mlen);
	gf_sha256(inner, 64 + mlen, ih);
	memcpy(outer + 64, ih, 32);
	gf_sha256(outer, 96, out);
}

static void
ta_memzero_safe(void *dst, size_t len)
{
	volatile uint32_t *w = (volatile uint32_t *)dst;
	size_t n = len / 4;
	for (size_t i = 0; i < n; i++) w[i] = 0;
	volatile uint8_t *b = (volatile uint8_t *)dst;
	for (size_t i = n * 4; i < len; i++) b[i] = 0;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
ta_memcpy_safe(void *dst, const void *src, size_t len)
{
	volatile uint8_t *d = (volatile uint8_t *)dst;
	const uint8_t *s_ptr = (const uint8_t *)src;
	for (size_t i = 0; i < len; i++) d[i] = s_ptr[i];
	__asm__ volatile("dsb sy" ::: "memory");
}


/*
 * Native QSEECOM GPFILE_SERVICE (listener_id = 0x7000) handler, gated on vayu_fp_gpfile (default 0)
 * or live sysctl kern.vayu.fp_gpfile_step.
 * Exact wire protocol from POCO X3 Pro cmnlib.b02 (gpFileRead/Write/Remove/Rename).
 * CRITICAL: ta_gpfile_handle_request() is 100% in-RAM (ZERO VFS/disk calls inside ta_smc_lock!).
 * Persistent /private/var/db/vayu-fp-sfs/ preload & dirty flush always run OUTSIDE ta_smc_lock.
 */
#define TA_GPFILE_LISTENER_ID   0x7000u
#define TA_GPFILE_SB_SIZE       (512u * 1024u)
#define TA_GPFILE_SB_OFF        0x900000ULL
#define TA_FS_LISTENER_ID       0x0au           /* QSEECOM FILE_SERVICE (cmnlib open/close for fts_open O_RDONLY) */
#define TA_FS_SB_SIZE           (64u * 1024u)
#define TA_FS_SB_OFF            0x980000ULL
/* F46-03: expanded GPFILE slots (32: 5 fingers + cal/OTP/FDT/nav/group) */
#define TA_GPFILE_MAX_FILES     32u
#define TA_GPFILE_MAX_FILE_SZ   (512u * 1024u)
#define TA_GPFILE_MAX_NAME      120u

struct ta_gpfile_slot {
	bool     used;
	bool     dirty;
	bool     deleted;
	char     name[TA_GPFILE_MAX_NAME];
	uint8_t *data;
	uint32_t size;
};

static struct ta_gpfile_slot ta_gpfiles[TA_GPFILE_MAX_FILES];
static uint8_t  *ta_gpfile_sb = NULL;
static uint64_t  ta_gpfile_sb_phys = 0;
static bool      ta_gpfile_registered = false;
static uint8_t  *ta_fs_sb = NULL;
static uint64_t  ta_fs_sb_phys = 0;
static bool      ta_fs_registered = false;
static bool      ta_gpfile_preloaded = false;
static uint32_t  ta_gpfile_req_count = 0;
/* F46-03: late-mount GPFILE reload + F45/bio_ta opt-in state */
static uint32_t  ta_gpfile_preloaded_files = 0;
static bool      ta_gf_bringup_done = false;
static bool      ta_gf_group_reloaded = false;
static bool      ta_gf_group_reloading = false;
static uint32_t  ta_qsee_app_arg = 0;
static struct vayu_fp_f46_cfg       ta_f46_cfg;
static struct vayu_fp_f46_fdt_guard ta_f46_fdt;
static bool      ta_f46_fdt_inited = false;

static void
ta_read_safe(void *dst, const void *src_wc, size_t len)
{
	uint8_t *d = (uint8_t *)dst;
	const volatile uint8_t *s = (const volatile uint8_t *)src_wc;
	__asm__ volatile("dsb sy" ::: "memory");
	for (size_t i = 0; i < len; i++) d[i] = s[i];
}

static uint32_t
ta_wc_read32(const void *src_wc, size_t off)
{
	uint8_t b[4];
	ta_read_safe(b, (const uint8_t *)src_wc + off, 4);
	return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void
ta_wc_write32(void *dst_wc, size_t off, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)(v & 0xffu), (uint8_t)((v >> 8) & 0xffu),
	                 (uint8_t)((v >> 16) & 0xffu), (uint8_t)((v >> 24) & 0xffu) };
	ta_memcpy_safe((uint8_t *)dst_wc + off, b, 4);
}

static bool
ta_gpfile_sanitize(const char *raw, char out[TA_GPFILE_MAX_NAME])
{
	const char *base = raw;
	for (const char *p = raw; *p != 0; p++) {
		if (*p == 47) base = p + 1; /* / */
	}
	size_t n = 0;
	while (base[n] != 0 && n < TA_GPFILE_MAX_NAME - 1) {
		char c = base[n];
		if (!((c >= 48 && c <= 57) || (c >= 65 && c <= 90) || (c >= 97 && c <= 122) ||
		      c == 46 || c == 95 || c == 45)) {
			return false;
		}
		out[n] = c;
		n++;
	}
	out[n] = 0;
	if (n == 0 || (n == 1 && out[0] == 46) || (n == 2 && out[0] == 46 && out[1] == 46)) {
		return false;
	}
	return true;
}

static struct ta_gpfile_slot *
ta_gpfile_find(const char *name)
{
	for (unsigned i = 0; i < TA_GPFILE_MAX_FILES; i++) {
		if (ta_gpfiles[i].used && strncmp(ta_gpfiles[i].name, name, TA_GPFILE_MAX_NAME) == 0) {
			return &ta_gpfiles[i];
		}
	}
	return NULL;
}

static struct ta_gpfile_slot *
ta_gpfile_alloc_slot(const char *name)
{
	struct ta_gpfile_slot *s = ta_gpfile_find(name);
	if (s != NULL) return s;
	for (unsigned i = 0; i < TA_GPFILE_MAX_FILES; i++) {
		if (!ta_gpfiles[i].used) {
			ta_gpfiles[i].used = true;
			ta_gpfiles[i].dirty = false;
			ta_gpfiles[i].deleted = false;
			strlcpy(ta_gpfiles[i].name, name, TA_GPFILE_MAX_NAME);
			ta_gpfiles[i].data = NULL;
			ta_gpfiles[i].size = 0;
			return &ta_gpfiles[i];
		}
	}
	return NULL;
}

static void ta_gpfile_save_manifest_unlocked(void);

static int
ta_gpfile_unlink(const char *full)
{
	struct nameidata nd;
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t dvp, vp;
	int error;

	NDINIT(&nd, DELETE, OP_UNLINK, LOCKPARENT, UIO_SYSSPACE, (user_addr_t)(uintptr_t)full, ctx);
	error = namei(&nd);
	if (error != 0) {
		return error;
	}
	dvp = nd.ni_dvp;
	error = vn_remove(dvp, &nd.ni_vp, &nd, 0, NULL, ctx);
	vp = nd.ni_vp;
	if (error == 0 && vp != NULLVP) {
		vnode_setneedinactive(vp);
	}
	nameidone(&nd);
	vnode_put(dvp);
	if (vp != NULLVP) {
		vnode_put(vp);
	}
	return error;
}

/* Flush any dirty slots to /private/var/db/vayu-fp-sfs/ (MUST be called OUTSIDE ta_smc_lock!) */
static void
ta_gpfile_flush_dirty_unlocked(void)
{
	if (rootvnode == NULLVP) return;
	vfs_context_t ctx = vfs_context_kernel();
	for (unsigned i = 0; i < TA_GPFILE_MAX_FILES; i++) {
		if (!ta_gpfiles[i].used || !ta_gpfiles[i].dirty) continue;
		char full[192];
		snprintf(full, sizeof(full), "/private/var/db/vayu-fp-sfs/%s", ta_gpfiles[i].name);
		if (ta_gpfiles[i].deleted) {
			int derr = ta_gpfile_unlink(full);
			note("gpfile: removed %s from disk (err=%d)\n", full, derr);
			ta_gpfiles[i].dirty = false;
			ta_gpfiles[i].used = false;
			ta_gpfiles[i].deleted = false;
			ta_gpfiles[i].name[0] = 0;
			continue;
		}
		vnode_t vp = NULLVP;
		int err = vnode_open(full, O_CREAT | FWRITE | O_TRUNC, 0600, 0, &vp, ctx);
		if (err != 0) {
			note("gpfile: persist open %s err=%d\n", full, err);
			continue;
		}
		if (ta_gpfiles[i].data != NULL && ta_gpfiles[i].size > 0) {
			int resid = 0;
			err = vn_rdwr(UIO_WRITE, vp, (caddr_t)ta_gpfiles[i].data, (int)ta_gpfiles[i].size,
			    0, UIO_SYSSPACE, IO_UNIT | IO_SYNC, vfs_context_ucred(ctx), &resid,
			    vfs_context_proc(ctx));
			note("gpfile: persisted %s (%u B, err=%d resid=%d)\n", full, ta_gpfiles[i].size, err, resid);
		} else {
			note("gpfile: cleared %s on disk\n", full);
		}
		vnode_close(vp, FWRITE, ctx);
		ta_gpfiles[i].dirty = false;
	}
	ta_gpfile_save_manifest_unlocked();
}

static void
ta_gpfile_preload_one(const char *name)
{
	if (rootvnode == NULLVP || ta_gpfile_find(name) != NULL) return;
	char full[192];
	snprintf(full, sizeof(full), "/private/var/db/vayu-fp-sfs/%s", name);
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_open(full, FREAD, 0, 0, &vp, ctx) != 0) return;
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size == 0 || va.va_data_size > TA_GPFILE_MAX_FILE_SZ) {
		vnode_close(vp, FREAD, ctx);
		return;
	}
	uint32_t sz = (uint32_t)va.va_data_size;
	uint8_t *buf = kalloc_data(sz, Z_WAITOK);
	if (buf == NULL) {
		vnode_close(vp, FREAD, ctx);
		return;
	}
	int resid = 0;
	int err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_close(vp, FREAD, ctx);
	if (err != 0 || resid != 0) {
		kfree_data(buf, sz);
		return;
	}
	/* F46-03: reject corrupted all-0x00/0xFF SFS blobs when F45 enabled */
	if (ta_f46_cfg.f45_enabled && !vayu_fp_f46_sfs_blob_valid(buf, sz, 4u)) {
		note("gpfile: ignoring corrupted all-0x00/0xFF SFS blob %s (%u B)\n", full, sz);
		kfree_data(buf, sz);
		return;
	}
	struct ta_gpfile_slot *s = ta_gpfile_alloc_slot(name);
	if (s == NULL) {
		kfree_data(buf, sz);
		return;
	}
	s->data = buf;
	s->size = sz;
	s->dirty = false;
	s->deleted = false;
	ta_gpfile_preloaded_files++;
	note("gpfile: preloaded %s (%u B)\n", full, sz);
}

static void
ta_gpfile_preload_manifest(void)
{
	if (rootvnode == NULLVP || ta_gpfile_preloaded) return;
	ta_gpfile_preloaded = true;
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_open("/private/var/db/vayu-fp-sfs/manifest.txt", FREAD, 0, 0, &vp, ctx) != 0) return;
	char buf[2048];
	int resid = (int)sizeof(buf) - 1;
	int err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sizeof(buf) - 1, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_close(vp, FREAD, ctx);
	if (err != 0) return;
	size_t n = (size_t)((int)sizeof(buf) - 1 - resid);
	buf[n] = 0;
	char *p = buf;
	while (*p != 0) {
		while (*p == 10 || *p == 13 || *p == 32) p++;
		if (*p == 0) break;
		char *start = p;
		while (*p != 0 && *p != 10 && *p != 13) p++;
		if (*p != 0) *p++ = 0;
		char clean[TA_GPFILE_MAX_NAME];
		if (ta_gpfile_sanitize(start, clean)) {
			ta_gpfile_preload_one(clean);
		}
	}
}

static void
ta_gpfile_save_manifest_unlocked(void)
{
	if (rootvnode == NULLVP) return;
	char buf[2048];
	size_t pos = 0;
	for (unsigned i = 0; i < TA_GPFILE_MAX_FILES; i++) {
		if (!ta_gpfiles[i].used || ta_gpfiles[i].deleted || ta_gpfiles[i].size == 0) continue;
		int w = snprintf(buf + pos, sizeof(buf) - pos, "%s\n", ta_gpfiles[i].name);
		if (w > 0 && pos + (size_t)w < sizeof(buf)) pos += (size_t)w;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_open("/private/var/db/vayu-fp-sfs/manifest.txt", O_CREAT | FWRITE | O_TRUNC, 0600, 0, &vp, ctx) == 0) {
		if (pos > 0) {
			int resid = 0;
			(void)vn_rdwr(UIO_WRITE, vp, (caddr_t)buf, (int)pos, 0, UIO_SYSSPACE,
			    IO_UNIT | IO_SYNC, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		}
		vnode_close(vp, FWRITE, ctx);
	}
}

static void
ta_gpfile_flush_if_dirty_unlocked(void)
{
	bool any = false;
	for (unsigned i = 0; i < TA_GPFILE_MAX_FILES; i++) {
		if (ta_gpfiles[i].used && ta_gpfiles[i].dirty) { any = true; break; }
	}
	if (!any) return;
	ta_gpfile_flush_dirty_unlocked();
}

/* PURE IN-RAM GPFILE_SERVICE (0x7000) request handler — called inside ta_send() while TZ is paused */
static int
ta_gpfile_handle_request(void)
{
	uint32_t cmd_id = ta_wc_read32(ta_gpfile_sb, 0);
	uint32_t op = cmd_id & 3u;
	char raw_path[257];
	char name[TA_GPFILE_MAX_NAME];

	ta_gpfile_req_count++;
	ta_read_safe(raw_path, ta_gpfile_sb + 4, 256);
	raw_path[256] = 0;
	if (!ta_gpfile_sanitize(raw_path, name)) {
		note("gpfile[#%u]: bad path cmd=%u raw=%.64s\n", ta_gpfile_req_count, cmd_id, raw_path);
		ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
		ta_wc_write32(ta_gpfile_sb, 4, 22u);
		ta_wc_write32(ta_gpfile_sb, 8, 0u);
		return 0;
	}

	if (op == 0u) {
		uint32_t off = ta_wc_read32(ta_gpfile_sb, 260);
		uint32_t req_sz = ta_wc_read32(ta_gpfile_sb, 264);
		struct ta_gpfile_slot *s = ta_gpfile_find(name);
		if (s == NULL || s->deleted || s->data == NULL) {
			note("gpfile[#%u]: READ %s off=%u sz=%u -> ENOENT(2)\n", ta_gpfile_req_count, name, off, req_sz);
			ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
			ta_wc_write32(ta_gpfile_sb, 4, 2u);
			ta_wc_write32(ta_gpfile_sb, 8, 0u);
			return 0;
		}
		uint32_t nread = 0;
		if (off < s->size) {
			nread = s->size - off;
			if (nread > req_sz) nread = req_sz;
			if (nread > TA_GPFILE_SB_SIZE - 12u) nread = TA_GPFILE_SB_SIZE - 12u;
			if (nread > 0) ta_memcpy_safe(ta_gpfile_sb + 12, s->data + off, nread);
		}
		ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
		ta_wc_write32(ta_gpfile_sb, 4, 0u);
		ta_wc_write32(ta_gpfile_sb, 8, nread);
		note("gpfile[#%u]: READ %s off=%u req=%u -> OK nread=%u (total=%u)\n",
		    ta_gpfile_req_count, name, off, req_sz, nread, s->size);
		return 0;
	} else if (op == 1u) {
		uint32_t off = ta_wc_read32(ta_gpfile_sb, 260);
		uint32_t sz = ta_wc_read32(ta_gpfile_sb, 264);
		if (sz > TA_GPFILE_SB_SIZE - 272u || off > TA_GPFILE_MAX_FILE_SZ || sz > TA_GPFILE_MAX_FILE_SZ - off) {
			note("gpfile[#%u]: WRITE %s bad bounds off=%u sz=%u\n", ta_gpfile_req_count, name, off, sz);
			ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
			ta_wc_write32(ta_gpfile_sb, 4, 22u);
			ta_wc_write32(ta_gpfile_sb, 8, 0u);
			return 0;
		}
		struct ta_gpfile_slot *s = ta_gpfile_alloc_slot(name);
		if (s == NULL) {
			ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
			ta_wc_write32(ta_gpfile_sb, 4, 28u);
			ta_wc_write32(ta_gpfile_sb, 8, 0u);
			return 0;
		}
		uint32_t cur_sz = (!s->deleted && s->data != NULL) ? s->size : 0;
		uint32_t new_sz = (off + sz > cur_sz) ? (off + sz) : cur_sz;
		uint8_t *nbuf = (new_sz > 0) ? kalloc_data(new_sz, Z_WAITOK) : NULL;
		if (new_sz > 0 && nbuf == NULL) {
			ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
			ta_wc_write32(ta_gpfile_sb, 4, 12u);
			ta_wc_write32(ta_gpfile_sb, 8, 0u);
			return 0;
		}
		if (nbuf != NULL) {
			memset(nbuf, 0, new_sz);
			if (cur_sz > 0) {
				memcpy(nbuf, s->data, cur_sz);
			}
			if (sz > 0) ta_read_safe(nbuf + off, ta_gpfile_sb + 272, sz);
		}
		if (s->data != NULL && s->size > 0) kfree_data(s->data, s->size);
		s->data = nbuf;
		s->size = new_sz;
		s->deleted = false;
		s->dirty = true;
		ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
		ta_wc_write32(ta_gpfile_sb, 4, 0u);
		ta_wc_write32(ta_gpfile_sb, 8, sz);
		note("gpfile[#%u]: WRITE %s off=%u sz=%u -> OK (ram total=%u)\n",
		    ta_gpfile_req_count, name, off, sz, s->size);
		return 0;
	} else if (op == 2u) {
		struct ta_gpfile_slot *s = ta_gpfile_find(name);
		bool found = (s != NULL && !s->deleted);
		if (s != NULL) {
			if (s->data != NULL && s->size > 0) kfree_data(s->data, s->size);
			s->data = NULL;
			s->size = 0;
			s->deleted = true;
			s->dirty = true;
		}
		ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
		ta_wc_write32(ta_gpfile_sb, 4, found ? 0u : 2u);
		note("gpfile[#%u]: REMOVE %s -> %s\n", ta_gpfile_req_count, name, found ? "OK" : "ENOENT");
		return 0;
	} else {
		char raw_to[257], to_name[TA_GPFILE_MAX_NAME];
		ta_read_safe(raw_to, ta_gpfile_sb + 260, 256);
		raw_to[256] = 0;
		if (!ta_gpfile_sanitize(raw_to, to_name)) {
			ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
			ta_wc_write32(ta_gpfile_sb, 4, 22u);
			return 0;
		}
		struct ta_gpfile_slot *sf = ta_gpfile_find(name);
		if (sf == NULL || sf->deleted) {
			ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
			ta_wc_write32(ta_gpfile_sb, 4, 2u);
			return 0;
		}
		struct ta_gpfile_slot *st = ta_gpfile_alloc_slot(to_name);
		if (st != NULL && st != sf) {
			if (st->data != NULL && st->size > 0) kfree_data(st->data, st->size);
			st->data = sf->data;
			st->size = sf->size;
			st->deleted = false;
			st->dirty = true;
			sf->data = NULL;
			sf->size = 0;
			sf->deleted = true;
			sf->dirty = true;
		}
		ta_wc_write32(ta_gpfile_sb, 0, cmd_id);
		ta_wc_write32(ta_gpfile_sb, 4, 0u);
		note("gpfile[#%u]: RENAME %s -> %s OK\n", ta_gpfile_req_count, name, to_name);
		return 0;
	}
}

/* PURE IN-RAM FILE_SERVICE (0x0a) handler for cmnlib open(0x202)/close(0x209) used by fts_open(O_RDONLY) */
static int
ta_fs_handle_request(void)
{
	uint32_t cmd_id = ta_wc_read32(ta_fs_sb, 0);
	if (cmd_id == 0x202u) { /* open(path[256]@4, flags@260) -> rsp: cmd@0, fd@4 */
		char raw_path[257];
		char name[TA_GPFILE_MAX_NAME];
		ta_read_safe(raw_path, ta_fs_sb + 4, 256);
		raw_path[256] = 0;
		uint32_t flags = ta_wc_read32(ta_fs_sb, 260);
		int32_t fd = -1;
		if (ta_gpfile_sanitize(raw_path, name)) {
			struct ta_gpfile_slot *s = ta_gpfile_find(name);
			if (s != NULL && !s->deleted && s->data != NULL && s->size > 0) {
				fd = (int32_t)(s - ta_gpfiles) + 1;
			} else if ((flags & 0x40u) != 0) { /* O_CREAT */
				fd = 100;
			}
			note("fs_svc(0x0a): OPEN %s flags=%#x -> fd=%d\n", name, flags, fd);
		} else {
			note("fs_svc(0x0a): OPEN bad path raw=%.64s flags=%#x -> -1\n", raw_path, flags);
		}
		ta_wc_write32(ta_fs_sb, 0, cmd_id);
		ta_wc_write32(ta_fs_sb, 4, (uint32_t)fd);
		return 0;
	} else if (cmd_id == 0x209u) { /* close(fd@4) -> rsp: cmd@0, ret@4 */
		ta_wc_write32(ta_fs_sb, 0, cmd_id);
		ta_wc_write32(ta_fs_sb, 4, 0u);
		return 0;
	} else if (cmd_id == 0x21cu) { /* get_errno_from_hlos -> rsp: cmd@0, errno@4 */
		ta_wc_write32(ta_fs_sb, 0, cmd_id);
		ta_wc_write32(ta_fs_sb, 4, 2u); /* ENOENT */
		return 0;
	}
	note("fs_svc(0x0a): unhandled cmd_id=%#x -> -1\n", cmd_id);
	ta_wc_write32(ta_fs_sb, 0, cmd_id);
	ta_wc_write32(ta_fs_sb, 4, 0xffffffffu);
	return 0;
}

static int
ta_register_listener_id(uint32_t lid, uint8_t *buf, uint64_t phys, uint32_t sz, const char *kind)
{
	uint64_t f_reg = TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_LISTENER, TA_CMD_REGISTER_LISTENER);
	if (ta_available(f_reg) != 1) {
		note("gpfile: REGISTER_LISTENER (%#llx) NOT available in TZ!\n", f_reg);
		return ENOTSUP;
	}
	uint64_t answer[3] = { 0, 0, 0 };
	ta_memzero_safe(buf, sz);
	FlushPoC_DcacheRegion((vm_offset_t)buf, sz);
	__asm__ volatile("dsb sy" ::: "memory");
	int32_t res = ta_qseos("register listener", f_reg,
	    TA_ARGS(3, TA_ARG_VALUE, TA_ARG_RW, TA_ARG_VALUE, 0, 0),
	    (uint64_t)lid, phys, (uint64_t)sz, 0, answer);
	note("gpfile: REGISTER_LISTENER(0x%x, pa=%#llx, sz=%u, %s) -> smc=%d ans=[%#llx %#llx %#llx]\n",
	    lid, (unsigned long long)phys, sz, kind, res, answer[0], answer[1], answer[2]);
	return (res == 0 && answer[0] == TA_RESULT_SUCCESS) ? 0 : EIO;
}

static void
ta_gpfile_probe_avail(void)
{
	lck_mtx_lock(ta_smc_lock);
	uint64_t f1 = TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_LISTENER, TA_CMD_REGISTER_LISTENER);
	uint64_t f2 = TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_LISTENER, TA_CMD_DEREGISTER_LISTENER);
	uint64_t f3 = TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_LISTENER, TA_CMD_LISTENER_RESP);
	uint64_t f4 = TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_LISTENER, TA_CMD_CONTINUE_BLOCKED);
	int a1 = ta_available(f1), a2 = ta_available(f2), a3 = ta_available(f3), a4 = ta_available(f4);
	note("gpfile: avail reg(%#llx)=%d dereg(%#llx)=%d resp(%#llx)=%d cont(%#llx)=%d\n",
	    f1, a1, f2, a2, f3, a3, f4, a4);
	lck_mtx_unlock(ta_smc_lock);
}

static int
ta_gpfile_try_register_buf(uint8_t *buf, uint64_t phys, const char *kind)
{
	uint64_t f_reg = TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_LISTENER, TA_CMD_REGISTER_LISTENER);
	if (ta_available(f_reg) != 1) {
		note("gpfile: REGISTER_LISTENER (%#llx) NOT available in TZ!\n", f_reg);
		return ENOTSUP;
	}
	uint64_t answer[3] = { 0, 0, 0 };
	ta_memzero_safe(buf, TA_GPFILE_SB_SIZE);
	FlushPoC_DcacheRegion((vm_offset_t)buf, TA_GPFILE_SB_SIZE);
	__asm__ volatile("dsb sy" ::: "memory");
	int32_t res = ta_qseos("register gpfile listener", f_reg,
	    TA_ARGS(3, TA_ARG_VALUE, TA_ARG_RW, TA_ARG_VALUE, 0, 0),
	    TA_GPFILE_LISTENER_ID, phys, TA_GPFILE_SB_SIZE, 0, answer);
	note("gpfile: REGISTER_LISTENER(0x%x, pa=%#llx, sz=%u, %s) -> smc=%d ans=[%#llx %#llx %#llx]\n",
	    TA_GPFILE_LISTENER_ID, (unsigned long long)phys, TA_GPFILE_SB_SIZE, kind,
	    res, answer[0], answer[1], answer[2]);
	return (res == 0 && answer[0] == TA_RESULT_SUCCESS) ? 0 : EIO;
}

static int
ta_gpfile_register(uint32_t mode)
{
	if (!ta_gf_real_enabled || mode == 0) return 0;
	ta_gpfile_preload_manifest();
	lck_mtx_lock(ta_smc_lock);
	if (ta_gpfile_registered || ta_tz_abandoned) {
		lck_mtx_unlock(ta_smc_lock);
		return ta_gpfile_registered ? 0 : EIO;
	}
	if (mode == 2 && ta_region && !ta_region_bad && TA_SHARED_SIZE >= TA_GPFILE_SB_OFF + TA_GPFILE_SB_SIZE) {
		uint8_t *win = ta_region_window();
		if (win != NULL) {
			uint8_t *sb = win + TA_GPFILE_SB_OFF;
			uint64_t pa = TA_SHARED_PHYS + TA_GPFILE_SB_OFF;
			if (ta_gpfile_try_register_buf(sb, pa, "qseecom_region") == 0) {
				ta_gpfile_sb = sb;
				ta_gpfile_sb_phys = pa;
				ta_gpfile_registered = true;
				if (!ta_fs_registered && TA_SHARED_SIZE >= TA_FS_SB_OFF + TA_FS_SB_SIZE) {
					uint8_t *fsb = win + TA_FS_SB_OFF;
					uint64_t fpa = TA_SHARED_PHYS + TA_FS_SB_OFF;
					int fs_rc;
					lck_mtx_unlock(ta_smc_lock);
					fs_rc = ta_register_listener_id(TA_FS_LISTENER_ID, fsb, fpa, TA_FS_SB_SIZE, "qseecom_region");
					lck_mtx_lock(ta_smc_lock);
					if (fs_rc == 0) {
						ta_fs_sb = fsb;
						ta_fs_sb_phys = fpa;
						ta_fs_registered = true;
					}
				}
				lck_mtx_unlock(ta_smc_lock);
				return 0;
			}
		}
	}
	vm_offset_t va = 0;
	kern_return_t kr = kmem_alloc_contig(kernel_map, &va, TA_GPFILE_SB_SIZE, PAGE_MASK,
	    (ppnum_t)((0x100000000ULL >> PAGE_SHIFT) - 1), 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
	if (kr == KERN_SUCCESS && va != 0) {
		uint64_t pa = kvtophys(va);
		if (pa != 0 && pa + TA_GPFILE_SB_SIZE <= 0x100000000ULL &&
		    ta_gpfile_try_register_buf((uint8_t *)va, pa, "contig<4G") == 0) {
			ta_gpfile_sb = (uint8_t *)va;
			ta_gpfile_sb_phys = pa;
			ta_gpfile_registered = true;
			lck_mtx_unlock(ta_smc_lock);
			return 0;
		}
		kmem_free(kernel_map, va, TA_GPFILE_SB_SIZE);
	} else {
		note("gpfile: kmem_alloc_contig(%u) failed kr=%d\n", TA_GPFILE_SB_SIZE, (int)kr);
	}
	lck_mtx_unlock(ta_smc_lock);
	return EIO;
}

static int
ta_gf_ensure_big_buf(void)
{
	if (ta_gf_big != NULL && ta_gf_big_size >= GF_BIG_DMA_SIZE) {
		return 0;
	}
	if (ta_region && !ta_region_bad && TA_SHARED_SIZE >= 0x800000ULL + GF_BIG_DMA_SIZE) {
		uint8_t *win = ta_region_window();
		if (win != NULL) {
			ta_gf_big = win + 0x800000ULL;
			ta_gf_big_phys = TA_SHARED_PHYS + 0x800000ULL;
			ta_gf_big_size = GF_BIG_DMA_SIZE;
			ta_memzero_safe(ta_gf_big, ta_gf_big_size);
			FlushPoC_DcacheRegion((vm_offset_t)ta_gf_big, ta_gf_big_size);
			__asm__ volatile("dsb sy" ::: "memory");
			note("gf_big: using qseecom_region slice %u B <4GiB WC at pa=%#llx\n",
			    ta_gf_big_size, (unsigned long long)ta_gf_big_phys);
			return 0;
		}
	}
	vm_offset_t va = 0;
	kern_return_t kr = kmem_alloc_contig(kernel_map, &va, GF_BIG_DMA_SIZE, PAGE_MASK,
	    (ppnum_t)((0x100000000ULL >> PAGE_SHIFT) - 1), 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS || va == 0) {
		note("gf_big: kmem_alloc_contig(%u) failed (kr=%d)\n", GF_BIG_DMA_SIZE, (int)kr);
		return ENOMEM;
	}
	uint64_t pa = kvtophys(va);
	if (pa == 0 || pa + GF_BIG_DMA_SIZE > 0x100000000ULL) {
		note("gf_big: pa=%#llx >= 4GiB!\n", (unsigned long long)pa);
		kmem_free(kernel_map, va, GF_BIG_DMA_SIZE);
		return ENOMEM;
	}
	ta_gf_big = (uint8_t *)va;
	ta_gf_big_phys = pa;
	ta_gf_big_size = GF_BIG_DMA_SIZE;
	note("gf_big: allocated %u B <4GiB contig DMA at pa=%#llx\n", ta_gf_big_size, (unsigned long long)ta_gf_big_phys);
	return 0;
}

int
vayu_fp_ta_gf_cmd(uint32_t operation_id, uint32_t cmd_id, void *payload, uint32_t payload_len,
    int32_t *ta_result_out)
{
	struct gf_qsee_cmd req;
	struct gf_qsee_rsp rsp;
	uint32_t rsp_len = 0;
	int err = 0;

	if (ta_gpfile_registered && !ta_gpfile_preloaded && rootvnode != NULLVP) {
		uint32_t before = ta_gpfile_preloaded_files;
		ta_gpfile_preload_manifest();
		uint32_t loaded_now = ta_gpfile_preloaded_files - before;
		if ((ta_f46_cfg.f45_enabled || ta_f46_cfg.bio_ta_enabled) &&
		    !ta_gf_group_reloading &&
		    vayu_fp_f46_need_group_reload(ta_gf_bringup_done, ta_gpfile_preloaded,
		        loaded_now, ta_gf_group_reloaded)) {
			ta_gf_group_reloading = true;
			ta_gf_group_reloaded = true;
			uint8_t gbuf[192];
			int32_t grc = -1;
			memset(gbuf, 0, sizeof(gbuf));
			*(uint32_t *)(gbuf + 96) = 0;
			(void)vayu_fp_ta_gf_cmd(1, GF_CMD_SET_ACTIVE_GROUP, gbuf, sizeof(gbuf), &grc);
			note("gpfile: late-mount reload (%u file(s)) -> SET_ACTIVE_GROUP(0) rc=%d\n",
			    loaded_now, grc);
			ta_gf_group_reloading = false;
		}
	}
	lck_mtx_lock(ta_gf_lock);
	if (ta_app_id == 0) {
		lck_mtx_unlock(ta_gf_lock);
		return ENOTCONN;
	}
	uint8_t *buf = NULL;
	uint64_t buf_phys = 0;
	uint32_t flush_len = PAGE_SIZE;

	if (payload_len < 96) {
		lck_mtx_unlock(ta_gf_lock);
		return EINVAL;
	}
	if (payload_len > PAGE_SIZE - 128) {
		if (!ta_gf_real_enabled || payload_len > GF_BIG_DMA_SIZE - 128) {
			lck_mtx_unlock(ta_gf_lock);
			return EINVAL;
		}
		err = ta_gf_ensure_big_buf();
		if (err != 0) {
			lck_mtx_unlock(ta_gf_lock);
			return err;
		}
		buf = ta_gf_big;
		buf_phys = ta_gf_big_phys;
		flush_len = (payload_len + 128u + PAGE_MASK) & ~(uint32_t)PAGE_MASK;
		if (flush_len > ta_gf_big_size) flush_len = ta_gf_big_size;
	} else {
		if (ta_page_gf == NULL) {
			if (ta_page_get(&ta_page_gf, &ta_page_gf_phys, "goodix payload", &err) == NULL) {
				lck_mtx_unlock(ta_gf_lock);
				return err != 0 ? err : ENOMEM;
			}
			if (ta_page_gf_phys == 0 || ta_page_gf_phys + PAGE_SIZE > 0x100000000ULL) {
				note("gf_cmd: payload page pa=%#llx >= 4GiB!\n", (unsigned long long)ta_page_gf_phys);
				lck_mtx_unlock(ta_gf_lock);
				return ENOMEM;
			}
		}
		buf = ta_page_gf;
		buf_phys = ta_page_gf_phys;
		flush_len = PAGE_SIZE;
	}
	ta_memzero_safe(buf, flush_len);
	if (payload != NULL) {
		ta_memcpy_safe(buf, payload, payload_len);
	}
	FlushPoC_DcacheRegion((vm_offset_t)buf, flush_len);

	memset(&req, 0, sizeof(req));
	memset(&rsp, 0, sizeof(rsp));
	req.data_addr = (uint32_t)buf_phys;
	req.cmd_token_id = ta_gf_token++;
	req.operation_id = operation_id;
	req.timestamp = mach_absolute_time();
	req.log_len_flag = 0;
	req.cmd_id = cmd_id;
	req.payload_len = payload_len;

	err = ta_send(ta_app_id, &req, (uint32_t)sizeof(req), &rsp, (uint32_t)sizeof(rsp), &rsp_len);
	FlushPoC_DcacheRegion((vm_offset_t)buf, flush_len);
	if (err == 0 && payload != NULL) {
		ta_memcpy_safe(payload, buf, payload_len);
	}
	if (ta_result_out != NULL) {
		*ta_result_out = rsp.ta_result;
	}
	uint32_t w0 = *(volatile uint32_t *)(buf + 96);
	uint32_t w1 = *(volatile uint32_t *)(buf + 100);
	uint32_t w2 = *(volatile uint32_t *)(buf + 104);
	uint32_t w3 = *(volatile uint32_t *)(buf + 108);
	lck_mtx_unlock(ta_gf_lock);
	note("gf_cmd(op=%u cmd=%u len=%u): send_err=%d ta_result=%d qsee_status=%d w96=[%08x %08x %08x %08x]\n",
	    operation_id, cmd_id, payload_len, err, rsp.ta_result, rsp.qsee_status, w0, w1, w2, w3);
	return err;
}

/* ---- High-level Goodix gfvayu command helpers (gated on vayu_fp_gf_real=1) --------------------- */

int
vayu_fp_ta_gf_irq(uint32_t *irq_type_out, uint32_t *op_out, uint32_t *mode_out,
    uint32_t *group_out, uint32_t *finger_out, uint32_t *samples_rem_out, int32_t *ta_rc_out)
{
	lck_mtx_lock(ta_gf_lock);
	if (!ta_gf_real_enabled || ta_app_id == 0) {
		lck_mtx_unlock(ta_gf_lock);
		return ENOTCONN;
	}
	int err = ta_gf_ensure_big_buf();
	if (err != 0) {
		lck_mtx_unlock(ta_gf_lock);
		return err;
	}

	/* F46-03: GF_CMD_IRQ accumulator fixes best_fid=0 freeze, ta_rc_err poison & 0xffffffff garbage */
	uint32_t step = 1;
	int32_t ta_rc = -1;
	int32_t ta_rc_err = 0;
	uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0, extra = 0;
	uint32_t best_irq = 0, best_op = 0, best_mode = 0, best_grp = 0, best_fid = 0, best_rem = 0;
	bool have_best = false;
	struct vayu_fp_f46_gf_irq_acc acc;
	vayu_fp_f46_gf_acc_init(&acc);

	for (unsigned pass = 0; pass < 8; pass++) {
		struct gf_qsee_cmd req;
		struct gf_qsee_rsp rsp;
		uint32_t rsp_len = 0;
		uint32_t flush_len = (GF_IRQ_LEN + 128u + PAGE_MASK) & ~(uint32_t)PAGE_MASK;
		if (flush_len > ta_gf_big_size) flush_len = ta_gf_big_size;

		if (pass == 0) {
			ta_memzero_safe(ta_gf_big, flush_len);
		}
		*(volatile uint32_t *)(ta_gf_big + GF_IRQ_OFF_STEP) = step;
		__asm__ volatile("dsb sy" ::: "memory");
		FlushPoC_DcacheRegion((vm_offset_t)ta_gf_big, flush_len);

		memset(&req, 0, sizeof(req));
		memset(&rsp, 0, sizeof(rsp));
		req.data_addr = (uint32_t)ta_gf_big_phys;
		req.cmd_token_id = ta_gf_token++;
		req.operation_id = 1;
		req.timestamp = mach_absolute_time();
		req.cmd_id = GF_CMD_IRQ;
		req.payload_len = GF_IRQ_LEN;

		err = ta_send(ta_app_id, &req, (uint32_t)sizeof(req), &rsp, (uint32_t)sizeof(rsp), &rsp_len);
		FlushPoC_DcacheRegion((vm_offset_t)ta_gf_big, flush_len);
		ta_rc = rsp.ta_result;
		irq_type = *(volatile uint32_t *)(ta_gf_big + GF_IRQ_OFF_TYPE);
		op       = *(volatile uint32_t *)(ta_gf_big + GF_IRQ_OFF_OP);
		mode     = *(volatile uint32_t *)(ta_gf_big + GF_IRQ_OFF_MODE);
		grp      = *(volatile uint32_t *)(ta_gf_big + GF_IRQ_OFF_GROUP);
		fid      = *(volatile uint32_t *)(ta_gf_big + GF_IRQ_OFF_FINGER);
		rem      = *(volatile uint16_t *)(ta_gf_big + GF_IRQ_OFF_REM);
		extra    = *(volatile uint32_t *)(ta_gf_big + 0x4fcccu);
		uint32_t next_step = *(volatile uint32_t *)(ta_gf_big + GF_IRQ_OFF_STEP);
		if (ta_gf_img != 0 && step == GF_IRQ_STEP_POLLING) {
			uint32_t nonzero = 0, energy = 0;
			for (uint32_t off = 0x100u; off < 0x4fc00u; off += 4u) {
				uint32_t w = *(volatile uint32_t *)(ta_gf_big + off);
				if (w != 0) { nonzero++; energy += w & 0xffu; }
			}
			note("gf_img(step=%u): nonzero_words=%u low_byte_sum=%u\n", step, nonzero, energy);
		}
		if (err == 0) {
			vayu_fp_f46_gf_acc_feed(&acc, irq_type, op, mode, grp, fid, rem, ta_rc);
		}
		if (ta_rc != 0 && ta_rc_err == 0) ta_rc_err = ta_rc;
		if ((irq_type & 0x80u) != 0 && !have_best) {
			best_irq = irq_type; best_op = op; best_mode = mode;
			best_grp = grp; best_fid = fid; best_rem = rem;
			have_best = true;
		}
		note("gf_irq(pass=%u in_step=%u): err=%d ta_rc=%d irq=%#x op=%u mode=%u grp=%u fid=%u rem=%u ex=%u out_step=%u\n",
		    pass, step, err, ta_rc, irq_type, op, mode, grp, fid, rem, extra, next_step);
		if (err != 0) break;
		if (ta_rc != 0) {
			if (ta_gf_drain != 0 && next_step == GF_IRQ_STEP_PROCESS && step != GF_IRQ_STEP_PROCESS) {
				step = GF_IRQ_STEP_PROCESS;
				continue;
			}
			break;
		}
		/* Goodix GF_IRQ_STEP: 1=GET_IRQ 2=POLLING 3=PRE_IMG 4=GET_IMG 5=POST_IMG 6=CLEAR_IRQ 7=PROCESS */
		if (next_step >= GF_IRQ_STEP_POLLING && next_step != step &&
		    (next_step <= GF_IRQ_STEP_CLEAR_IRQ ||
		     (ta_gf_drain != 0 && next_step <= GF_IRQ_STEP_PROCESS))) {
			step = next_step;
			continue;
		}
		break;
	}
	lck_mtx_unlock(ta_gf_lock);
	ta_gpfile_flush_if_dirty_unlocked();
	if (ta_f46_cfg.f45_enabled) {
		uint32_t final_irq = 0, final_fid = 0;
		int32_t final_rc = ta_rc;
		enum vayu_fp_f46_gf_outcome out = vayu_fp_f46_gf_acc_finalize(&acc, &final_irq, &final_fid, &final_rc);
		if (out == VAYU_FP_F46_GF_GARBAGE && err == 0) {
			err = EIO;
		}
		if (irq_type_out) *irq_type_out = final_irq;
		if (op_out) *op_out = acc.op;
		if (mode_out) *mode_out = acc.mode;
		if (group_out) *group_out = acc.grp;
		if (finger_out) *finger_out = final_fid;
		if (samples_rem_out) *samples_rem_out = acc.rem;
		if (ta_rc_out) *ta_rc_out = final_rc;
		return err;
	}
	if (have_best && (irq_type & 0x80u) == 0) {
		irq_type = best_irq; op = best_op; mode = best_mode;
		grp = best_grp; fid = best_fid; rem = best_rem;
	}
	if (irq_type_out) *irq_type_out = irq_type;
	if (op_out) *op_out = op;
	if (mode_out) *mode_out = mode;
	if (group_out) *group_out = grp;
	if (finger_out) *finger_out = fid;
	if (samples_rem_out) *samples_rem_out = rem;
	if (ta_rc_out) *ta_rc_out = ta_rc_err != 0 ? ta_rc_err : ta_rc;
	return err;
}

int
vayu_fp_ta_gf_enumerate(uint32_t *ids_out, uint32_t max_ids, uint32_t *count_out, int32_t *ta_rc_out)
{
	uint8_t buf[256];
	int32_t ta_rc = -1;
	memset(buf, 0, sizeof(buf));
	int err = vayu_fp_ta_gf_cmd(1, GF_CMD_ENUMERATE, buf, sizeof(buf), &ta_rc);
	if (ta_rc_out) *ta_rc_out = ta_rc;
	if (err != 0 || ta_rc != 0) {
		if (count_out) *count_out = 0;
		return err != 0 ? err : EIO;
	}
	uint32_t cnt = *(uint32_t *)(buf + 96);
	if (cnt > 10) cnt = 10;
	if (cnt > max_ids) cnt = max_ids;
	/* gf_ta_enumerate (gfvayu.b02 0x10dbc): r0=buf+0x64 (group_ids[10]), r1=buf+0x8c (finger_ids[10]), r2=buf+0x60 (count) */
	for (uint32_t i = 0; i < cnt; i++) {
		ids_out[i] = *(uint32_t *)(buf + 140 + 4 * i);
	}
	note("gf_enum: cnt=%u fids=[%u %u %u %u %u]\n", cnt,
	    cnt > 0 ? ids_out[0] : 0, cnt > 1 ? ids_out[1] : 0, cnt > 2 ? ids_out[2] : 0,
	    cnt > 3 ? ids_out[3] : 0, cnt > 4 ? ids_out[4] : 0);
	if (count_out) *count_out = cnt;
	return 0;
}

int
vayu_fp_ta_gf_enroll_start(uint32_t group_id, int32_t *ta_rc_out)
{
	uint8_t pre[192], enr[256];
	int32_t ta_rc = -1;
	int err;

	memset(pre, 0, sizeof(pre));
	err = vayu_fp_ta_gf_cmd(1, GF_CMD_PRE_ENROLL, pre, sizeof(pre), &ta_rc);
	if (err != 0 || ta_rc != 0) {
		if (ta_rc_out) *ta_rc_out = ta_rc;
		return err != 0 ? err : EIO;
	}
	uint64_t challenge = 0;
	memcpy(&challenge, pre + 96, sizeof(challenge));
	note("gf_enroll_start: PRE_ENROLL challenge=%#llx\n", (unsigned long long)challenge);

	memset(enr, 0, sizeof(enr));
	*(uint32_t *)(enr + 96) = group_id;
	enr[105] = 0; /* system_auth_token_version */
	/* hw_auth_token_t (69 B) at offset 106: version(1), challenge(8), user_id(8), auth_id(8), auth_type(4 BE), ts(8 BE), hmac(32) */
	uint8_t *hat = enr + 106;
	hat[0] = 0;
	memcpy(hat + 1, &challenge, 8);
	/* user_id = 1 (LE), authenticator_id = 0, authenticator_type = htonl(2 = FINGERPRINT), timestamp = 1 */
	hat[9] = 1;
	hat[28] = 2; /* HW_AUTH_FINGERPRINT in big-endian u32 at hat+25..28 */
	hat[36] = 1;
	/* gfvayu.b02 0xe208..0xe220 & 0x4d63a: when g_hmac_key_len==0 (no Keymaster key loaded),
	 * qsee_hmac returns error without overwriting hat_copy+37, which gf_ta_enroll memset to 0
	 * right before memcmp(hat_copy+37, incoming_hat+37, 32). Keep hat+37 zeroed to match! */
	memset(hat + 37, 0, 32);

	err = vayu_fp_ta_gf_cmd(1, GF_CMD_ENROLL, enr, sizeof(enr), &ta_rc);
	if (ta_rc_out) *ta_rc_out = ta_rc;
	return err != 0 ? err : (ta_rc == 0 ? 0 : EIO);
}

int
vayu_fp_ta_gf_enroll_save(uint32_t group_id, uint32_t finger_id, uint8_t auth_id_out[8], int32_t *ta_rc_out)
{
	uint8_t buf[192];
	int32_t ta_rc = -1;
	int err;

	memset(buf, 0, sizeof(buf));
	*(uint32_t *)(buf + 96) = group_id;
	*(uint32_t *)(buf + 100) = finger_id;
	err = vayu_fp_ta_gf_cmd(1, GF_CMD_SAVE, buf, sizeof(buf), &ta_rc);
	if (ta_rc_out) *ta_rc_out = ta_rc;
	if (err != 0 || ta_rc != 0) {
		return err != 0 ? err : EIO;
	}
	memset(buf, 0, sizeof(buf));
	(void)vayu_fp_ta_gf_cmd(1, GF_CMD_POST_ENROLL, buf, sizeof(buf), NULL);
	if (auth_id_out != NULL) {
		memset(buf, 0, sizeof(buf));
		int32_t arc = -1;
		if (vayu_fp_ta_gf_cmd(1, GF_CMD_GET_AUTH_ID, buf, sizeof(buf), &arc) == 0 && arc == 0) {
			memcpy(auth_id_out, buf + 96, 8);
		} else {
			memset(auth_id_out, 0, 8);
		}
	}
	ta_gpfile_flush_dirty_unlocked();
	return 0;
}

int
vayu_fp_ta_gf_auth_start(uint32_t group_id, uint64_t operation_id, int32_t *ta_rc_out)
{
	uint8_t buf[192];
	int32_t ta_rc = -1;
	memset(buf, 0, sizeof(buf));
	*(uint32_t *)(buf + 96) = group_id;
	memcpy(buf + 104, &operation_id, sizeof(operation_id));
	int err = vayu_fp_ta_gf_cmd(1, GF_CMD_AUTHENTICATE, buf, sizeof(buf), &ta_rc);
	if (ta_rc_out) *ta_rc_out = ta_rc;
	return err != 0 ? err : (ta_rc == 0 ? 0 : EIO);
}

int
vayu_fp_ta_gf_cancel(int32_t *ta_rc_out)
{
	uint8_t buf[192];
	int32_t ta_rc = -1;
	memset(buf, 0, sizeof(buf));
	int err = vayu_fp_ta_gf_cmd(1, GF_CMD_CANCEL, buf, sizeof(buf), &ta_rc);
	if (ta_rc_out) *ta_rc_out = ta_rc;
	return err != 0 ? err : (ta_rc == 0 ? 0 : EIO);
}

int
vayu_fp_ta_gf_remove(uint32_t group_id, uint32_t finger_id, int32_t *ta_rc_out)
{
	uint8_t buf[192];
	int32_t ta_rc = -1;
	memset(buf, 0, sizeof(buf));
	*(uint32_t *)(buf + 96) = group_id;
	*(uint32_t *)(buf + 100) = finger_id;
	int err = vayu_fp_ta_gf_cmd(1, GF_CMD_REMOVE, buf, sizeof(buf), &ta_rc);
	if (ta_rc_out) *ta_rc_out = ta_rc;
	if (err == 0 && ta_rc == 0) {
		ta_gpfile_flush_dirty_unlocked();
	}
	return err != 0 ? err : (ta_rc == 0 ? 0 : EIO);
}

/* F46-03: invalidate stale gf_fdt_base.so and recalibrate FDT on clean air */
int
vayu_fp_ta_gf_recal_fdt(int32_t *ta_rc_out)
{
	int32_t rc = -1;
	uint8_t buf[192];

	if (!ta_gf_real_enabled || ta_app_id == 0) {
		if (ta_rc_out) *ta_rc_out = -1;
		return ENOTCONN;
	}
	(void)vayu_fp_ta_gf_cancel(NULL);
	lck_mtx_lock(ta_smc_lock);
	{
		struct ta_gpfile_slot *fdt = ta_gpfile_find("gf_fdt_base.so");
		if (fdt != NULL) {
			if (fdt->data != NULL && fdt->size > 0) {
				kfree_data(fdt->data, fdt->size);
			}
			fdt->data = NULL;
			fdt->size = 0;
			fdt->deleted = true;
			fdt->dirty = true;
		}
	}
	lck_mtx_unlock(ta_smc_lock);
	ta_gpfile_flush_if_dirty_unlocked();
	memset(buf, 0, sizeof(buf));
	int err = vayu_fp_ta_gf_cmd(1, GF_CMD_INIT_FINISHED, buf, sizeof(buf), &rc);
	ta_gpfile_flush_if_dirty_unlocked();
	note("gf_recal_fdt: cleared stale gf_fdt_base.so + INIT_FINISHED -> err=%d ta_rc=%d\n", err, rc);
	if (ta_rc_out) *ta_rc_out = rc;
	return err;
}

static int
ta_gf_run_step(int step)
{
	uint8_t buf[576];
	int32_t rc = -1;
	int err = 0;

	if (!ta_gf_real_enabled || ta_app_id == 0) {
		note("gf_step(%d): not ready (real=%d app_id=%u)\n", step, ta_gf_real_enabled ? 1 : 0, ta_app_id);
		return ENOTCONN;
	}
	if (step == 1) {
		memset(buf, 0, 576);
		buf[504] = 0;
		err = vayu_fp_ta_gf_cmd(1, GF_CMD_DETECT_SENSOR, buf, 576, &rc);
		if (err == 0 && rc == 0) {
			memcpy(ta_gf_cfg, buf + 96, sizeof(ta_gf_cfg));
			ta_gf_cfg_valid = true;
			note("gf_step(1 DETECT_SENSOR 1000): err=%d ta_rc=%d cfg_min_tpl=%u\n",
			    err, rc, *(uint32_t *)(ta_gf_cfg + 0x44));
		} else {
			note("gf_step(1 DETECT_SENSOR 1000): err=%d ta_rc=%d\n", err, rc);
		}
		return err != 0 ? err : (rc == 0 ? 0 : EIO);
	}
	if (step == 2) {
		memset(buf, 0, 384);
		err = vayu_fp_ta_gf_cmd(1, GF_CMD_INIT, buf, 384, &rc);
		note("gf_step(2 INIT 1001): err=%d ta_rc=%d\n", err, rc);
		return err != 0 ? err : (rc == 0 ? 0 : EIO);
	}
	if (step == 3) {
		memset(buf, 0, 192);
		err = vayu_fp_ta_gf_cmd(1, GF_CMD_INIT_FINISHED, buf, 192, &rc);
		if (err == 0 && rc == 0) ta_gf_sensor_ready = true;
		note("gf_step(3 INIT_FINISHED 1005): err=%d ta_rc=%d ready=%d\n", err, rc, ta_gf_sensor_ready ? 1 : 0);
		if (ta_gf_cfg_dump != 0 && ta_gf_cfg_valid) {
			ta_gf_cfg_note("read", ta_gf_cfg);
		}
		if (err == 0 && rc == 0 && ta_gf_cfg_valid &&
		    ((ta_gf_min_tpl >= 6 && ta_gf_min_tpl <= 26) || ta_gf_cfg_set_count != 0)) {
			uint32_t cur_tpl = *(uint32_t *)(ta_gf_cfg + 0x44);
			bool change = false;
			memset(buf, 0, 576);
			memcpy(buf + 96, ta_gf_cfg, sizeof(ta_gf_cfg));
			if (ta_gf_min_tpl >= 6 && ta_gf_min_tpl <= 26 && cur_tpl >= 6 && cur_tpl <= 40) {
				*(uint32_t *)(buf + 96 + 0x44) = ta_gf_min_tpl;
				change = true;
			}
			for (uint32_t i = 0; i < ta_gf_cfg_set_count; i++) {
				uint32_t off = ta_gf_cfg_set[i].off;
				if (off + 4u > GF_CFG_LEN) continue;
				*(uint32_t *)(buf + 96 + off) = ta_gf_cfg_set[i].val;
				change = true;
				note("gf_cfg: set +%03x = %u (%#x)\n", off, ta_gf_cfg_set[i].val, ta_gf_cfg_set[i].val);
			}
			if (change) {
				int32_t src = -1;
				int serr = vayu_fp_ta_gf_cmd(3, GF_CMD_TEST_SET_CONFIG, buf, 576, &src);
				note("gf_step(3b TEST_SET_CONFIG 1058 min_tpl %u->%u sets=%u): err=%d ta_rc=%d out=%u\n",
				    cur_tpl, ta_gf_min_tpl, ta_gf_cfg_set_count, serr, src, *(uint32_t *)(buf + 96 + 0x44));
				if (serr == 0 && src == 0) {
					memcpy(ta_gf_cfg, buf + 96, sizeof(ta_gf_cfg));
					if (ta_gf_cfg_dump != 0) ta_gf_cfg_note("after-set", ta_gf_cfg);
				}
			}
		}
		return err != 0 ? err : (rc == 0 ? 0 : EIO);
	}
	if (step == 4) {
		uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
		err = vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &rc);
		note("gf_step(4 IRQ 1016): err=%d ta_rc=%d irq=%#x op=%u mode=%u grp=%u fid=%u rem=%u\n",
		    err, rc, irq_type, op, mode, grp, fid, rem);
		return err != 0 ? err : (rc == 0 ? 0 : EIO);
	}
	if (step == 5) {
		int32_t rc14 = -1, rc15 = -1, rc11 = -1;
		memset(buf, 0, 192);
		*(uint32_t *)(buf + 96) = 0;
		(void)vayu_fp_ta_gf_cmd(1, GF_CMD_SET_ACTIVE_GROUP, buf, 192, &rc14);
		memset(buf, 0, 256);
		(void)vayu_fp_ta_gf_cmd(1, GF_CMD_ENUMERATE, buf, 256, &rc15);
		uint32_t cnt = (rc15 == 0) ? *(uint32_t *)(buf + 96) : 0;
		memset(buf, 0, 192);
		(void)vayu_fp_ta_gf_cmd(1, GF_CMD_GET_AUTH_ID, buf, 192, &rc11);
		uint64_t aid = 0;
		memcpy(&aid, buf + 96, sizeof(aid));
		note("gf_step(5 GROUP/ENUM/AUTHID): group=%d enum=%d(cnt=%u) authid=%d(%#llx)\n",
		    rc14, rc15, cnt, rc11, (unsigned long long)aid);
		return (rc14 == 0 && rc15 == 0) ? 0 : EIO;
	}
	if (step == 6) {
		int32_t rc_enr = -1, rc_can = -1;
		err = vayu_fp_ta_gf_enroll_start(0, &rc_enr);
		(void)vayu_fp_ta_gf_cancel(&rc_can);
		note("gf_step(6 ENROLL_SELFTEST): err=%d enr_rc=%d can_rc=%d\n", err, rc_enr, rc_can);
		return err;
	}
	if (step == 7) {
		int32_t rc_enr = -1;
		err = vayu_fp_ta_gf_enroll_start(0, &rc_enr);
		note("gf_step(7 ENROLL_START_LIVE): err=%d enr_rc=%d (place finger on sensor now!)\n", err, rc_enr);
		return err;
	}
	if (step == 8) {
		uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
		err = vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &rc);
		note("gf_step(8 IRQ_POLL): err=%d ta_rc=%d irq=%#x op=%u mode=%u grp=%u fid=%u rem=%u\n",
		    err, rc, irq_type, op, mode, grp, fid, rem);
		return err != 0 ? err : (rc == 0 ? 0 : EIO);
	}
	if (step == 9) {
		int32_t rc_can = -1;
		err = vayu_fp_ta_gf_cancel(&rc_can);
		note("gf_step(9 CANCEL): err=%d can_rc=%d\n", err, rc_can);
		return err;
	}
	if (step == 11) {
		int32_t rc_auth = -1;
		err = vayu_fp_ta_gf_auth_start(0, 0, &rc_auth);
		note("gf_step(11 AUTH_START_LIVE): err=%d auth_rc=%d (touch sensor to match!)\n", err, rc_auth);
		return err;
	}
	if (step == 10) {
		/* Run full init sequence 1->2->3->4->5 */
		if (ta_gf_run_step(1) != 0) return EIO;
		if (ta_gf_run_step(2) != 0) return EIO;
		if (ta_gf_run_step(3) != 0) return EIO;
		(void)ta_gf_run_step(4);
		return ta_gf_run_step(5);
	}
	return EINVAL;
}

static int ta_gf_last_step = 0;

static int
sysctl_vayu_fp_gf_step SYSCTL_HANDLER_ARGS
{
	int val = ta_gf_last_step;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	ta_gf_last_step = val;
	(void)ta_gf_run_step(val);
	return 0;
}

SYSCTL_DECL(_kern_vayu);
SYSCTL_PROC(_kern_vayu, OID_AUTO, fp_gf_step,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_vayu_fp_gf_step, "I",
    "Run Goodix gfvayu bring-up step (1=DETECT 2=INIT 3=FIN 4=IRQ 5=GRP/ENUM 6=ENROLL_TEST 10=ALL)");

static int ta_gpfile_last_step = 0;

static int
sysctl_vayu_fp_gpfile_step SYSCTL_HANDLER_ARGS
{
	int val = ta_gpfile_last_step;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	ta_gpfile_last_step = val;
	if (val == 1) {
		ta_gpfile_probe_avail();
	} else if (val == 2) {
		(void)ta_gpfile_register(1); /* contig<4G */
	} else if (val == 3) {
		(void)ta_gpfile_register(2); /* qseecom_region */
	} else if (val == 4) {
		(void)ta_gf_run_step(5); /* SET_ACTIVE_GROUP + ENUMERATE */
	} else if (val == 5) {
		ta_gpfile_flush_dirty_unlocked();
	}
	return 0;
}

SYSCTL_PROC(_kern_vayu, OID_AUTO, fp_gpfile_step,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_vayu_fp_gpfile_step, "I",
    "QSEECOM GPFILE (0x7000) step (1=AVAIL 2=REG_CONTIG 3=REG_REGION 4=GROUP/ENUM 5=FLUSH)");

static void
ta_gf_bringup_real(void)
{
	if (ta_gpfile_mode != 0) (void)ta_gpfile_register(ta_gpfile_mode);
	if (!ta_gf_auto_enabled) {
		/* Safe default: run steps 1..3 (small <=576B buffers only) right at load, leave 4(320KB IRQ)/5/6 to sysctl or first bio call */
		note("gf_real: auto=0 -> running safe small-buffer sensor init (1000/1001/1005) + group/enum (1014/1015)\n");
		if (ta_gf_run_step(1) == 0 && ta_gf_run_step(2) == 0 && ta_gf_run_step(3) == 0) {
			(void)ta_gf_run_step(5);
		}
		ta_gpfile_flush_if_dirty_unlocked();
		ta_gf_bringup_done = true;
		return;
	}
	(void)ta_gf_run_step(10);
	ta_gf_bringup_done = true;
}

/*
 * Pack a split Qualcomm TA bundle in the EXACT layout SM8150 drivers/misc/qseecom.c
 * (__qseecom_get_fw_data) passes to TZ_OS_APP_START_ID (0x72000101) and
 * TZ_OS_LOAD_SERVICES_IMAGE_ID (0x72000107):
 *   [appname.mdt][appname.b00][appname.b01]...[appname.b{phnum-1}]
 * concatenated contiguously (including .b00 and .b01, with zero p_offset gaps),
 * mdt_len = size(.mdt), img_len = size(.mdt) + sum(size(.b00..b{phnum-1})).
 */
static int
ta_pack_qseecom_bundle(const char *appname, uint8_t *dst, uint64_t cap,
    uint64_t *mdt_len_out, uint64_t *img_len_out, uint32_t *elf_class_out)
{
	char fname[VAYU_FP_TA_NAME_MAX + 12];
	uint64_t mdt_sz = 0, mdt_alloc = 0, pos = 0;
	const uint8_t *mdt;
	uint32_t elf_class, phnum;

	snprintf(fname, sizeof(fname), "%s.mdt", appname);
	mdt = ta_file(fname, TA_HEADER_LIMIT, &mdt_sz, &mdt_alloc);
	if (mdt == NULL || mdt_sz < 52 || memcmp(mdt, "\177ELF", 4) != 0) {
		note("pack(%s): cannot read %s (sz=%llu)\n", appname, fname, mdt_sz);
		if (mdt != NULL && mdt_alloc != 0) {
			void *tmp_ = __DECONST(void *, mdt);
			kfree_data(tmp_, (vm_size_t)mdt_alloc);
		}
		return ENOENT;
	}
	elf_class = mdt[4];
	if (elf_class == TA_ELF_CLASS_64) {
		phnum = mdt_sz >= 64 ? le16(mdt + 56) : 0;
	} else if (elf_class == TA_ELF_CLASS_32) {
		phnum = le16(mdt + 44);
	} else {
		phnum = 0;
	}
	if (phnum == 0 || phnum > TA_MAX_SEGMENTS || mdt_sz > cap) {
		note("pack(%s): bad header (class=%u phnum=%u mdt=%llu cap=%llu)\n",
		    appname, elf_class, phnum, mdt_sz, cap);
		if (mdt_alloc != 0) {
			void *tmp_ = __DECONST(void *, mdt);
			kfree_data(tmp_, (vm_size_t)mdt_alloc);
		}
		return EINVAL;
	}
	memcpy(dst, mdt, (size_t)mdt_sz);
	pos = mdt_sz;
	if (mdt_alloc != 0) {
		void *tmp_ = __DECONST(void *, mdt);
		kfree_data(tmp_, (vm_size_t)mdt_alloc);
	}

	for (uint32_t i = 0; i < phnum; i++) {
		uint64_t bsz = 0, balloc = 0;
		const uint8_t *blob;

		snprintf(fname, sizeof(fname), "%s.b%02u", appname, i);
		blob = ta_file(fname, TA_IMAGE_SIZE, &bsz, &balloc);
		if (blob == NULL) {
			note("pack(%s): missing blob %s\n", appname, fname);
			return ENOENT;
		}
		if (pos + bsz > cap) {
			note("pack(%s): overflow at %s (%llu + %llu > %llu)\n", appname, fname, pos, bsz, cap);
			if (balloc != 0) {
				void *tmp_ = __DECONST(void *, blob);
				kfree_data(tmp_, (vm_size_t)balloc);
			}
			return ENOSPC;
		}
		if (bsz != 0) {
			memcpy(dst + pos, blob, (size_t)bsz);
			pos += bsz;
		}
		if (balloc != 0) {
			void *tmp_ = __DECONST(void *, blob);
			kfree_data(tmp_, (vm_size_t)balloc);
		}
	}
	*mdt_len_out = mdt_sz;
	*img_len_out = pos;
	if (elf_class_out != NULL) {
		*elf_class_out = elf_class;
	}
	note("pack(%s): ELF%u %u blobs contiguous: mdt=%llu img=%llu\n",
	    appname, elf_class == TA_ELF_CLASS_64 ? 64u : 32u, phnum, mdt_sz, pos);
	return 0;
}

static int
ta_load_start(uint32_t *app_id)
{
	uint64_t answer[3] = { 0, 0, 0 };
	uint64_t mdt_len = 0, img_len = 0, img_arg = 0, alloc_len = 0, pa = 0;
	uint32_t elf_class = 0;
	vm_offset_t buf_va = 0;
	bool used_pre = false, used_region = false;
	kern_return_t kr;
	int32_t result;
	int perr;

	if (!ta_start_enabled) {
		return ENOENT;
	}

	/* Serialize against in-flight ADSP/IPA/Modem PAS sessions so TZ PIL/QSEEOS never collide */
	int ta_ret = EIO;
	vayu_pas_ta_enter();

	/* Optional QSEOS_APP_REGION_NOTIFICATION (0x72000105) behind vayu_fp_ta_notif=1 */
	if (ta_start_notif) {
		uint64_t nans[3] = { 0, 0, 0 };
		int32_t nres = ta_qseos("notifying secapp region",
		    TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_APP_MGR, TA_CMD_APP_REGION),
		    TA_ARGS(2, TA_ARG_RW, TA_ARG_VALUE, 0, 0, 0),
		    0x87900000ULL, 0x3e00000ULL, 0, 0, nans);
		note("app_start: region_notif(0x87900000, 0x3e00000) -> res=%d ans=(%#llx, %#llx, %#llx)\n",
		    nres, nans[0], nans[1], nans[2]);
	}

	/* Staging buffer MUST be strictly < 4 GiB (SM8150 qseecom_region or contig RAM) */
	alloc_len = TA_START_PRE_SIZE;
	if (ta_start_pre_va != 0) {
		pa = kvtophys(ta_start_pre_va);
		if (pa != 0 && pa + alloc_len <= 0x100000000ULL) {
			buf_va = ta_start_pre_va;
			ta_start_pre_va = 0;
			memset((void *)buf_va, 0, (size_t)alloc_len);
			used_pre = true;
		}
	}
	if (buf_va == 0) {
		kr = kmem_alloc_contig(kernel_map, &buf_va, (vm_size_t)alloc_len, PAGE_MASK,
		    TA_MAX_PNUM_4G, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		if (kr == KERN_SUCCESS && buf_va != 0) {
			pa = kvtophys(buf_va);
			if (pa == 0 || pa + alloc_len > 0x100000000ULL) {
				kmem_free(kernel_map, buf_va, (vm_size_t)alloc_len);
				buf_va = 0;
				pa = 0;
			}
		} else {
			note("app_start: kmem_alloc_contig(<4GiB, %llu B) failed (%d)\n", alloc_len, kr);
		}
	}
	if (buf_va == 0 && ta_region && !ta_region_bad) {
		uint8_t *win = ta_region_window();
		if (win != NULL && TA_SHARED_SIZE >= 0x1000000ULL) {
			uint64_t pat = TA_PLACE_MAGIC, back = 0;
			if (ta_put(0x7ff000ULL, &pat, sizeof(pat))) {
				FlushPoC_DcacheRegion((vm_offset_t)(ta_mapped + 0x7ff000ULL), sizeof(pat));
				if (ta_get(0x7ff000ULL, &back, sizeof(back)) && back == pat) {
					buf_va = (vm_offset_t)win;
					pa = TA_SHARED_PHYS;
					alloc_len = 0x7f0000ULL;
					used_region = true;
					note("app_start: using qseecom_region at pa=%#llx (preflight OK)\n", pa);
				} else {
					note("app_start: qseecom_region preflight mismatch (%#llx != %#llx)\n", back, pat);
					ta_region_bad = true;
				}
			}
		}
	}
	if (buf_va == 0 || pa == 0 || pa + alloc_len > 0x100000000ULL) {
		note("app_start: no <4GiB staging buffer available\n");
		ta_ret = ENOMEM; goto ta_leave;
	}

	/* Optional cmnlib load via TZ_OS_LOAD_SERVICES_IMAGE_ID (0x72000107) BEFORE packing TA (qseecom.c:4582) */
	if (ta_start_cmnlib) {
		uint64_t cmn_mdt = 0, cmn_img = 0;
		if (ta_pack_qseecom_bundle("cmnlib", (uint8_t *)buf_va, alloc_len, &cmn_mdt, &cmn_img, NULL) == 0) {
			uint64_t cmn_flush = (cmn_img + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
			uint64_t cans[3] = { 0, 0, 0 };
			FlushPoC_DcacheRegion(buf_va, (size_t)cmn_flush);
			__asm__ volatile("dsb sy" ::: "memory");
			int32_t cres = ta_qseos("loading cmnlib services image",
			    TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_APP_MGR, TA_CMD_LOAD_SERV_IMG),
			    TA_ARGS(3, TA_ARG_VALUE, TA_ARG_VALUE, TA_ARG_VALUE, 0, 0),
			    cmn_mdt, cmn_img, pa, 0, cans);
			note("app_start: cmnlib LOAD_SERV_IMG(mdt=%llu img=%llu pa=%#llx) -> res=%d ans=(%#llx, %#llx, %#llx)\n",
			    cmn_mdt, cmn_img, pa, cres, cans[0], cans[1], cans[2]);
			memset((void *)buf_va, 0, (size_t)cmn_flush);
		}
	}

	/* Pack target TA in exact qseecom.c __qseecom_get_fw_data layout: [mdt][b00..bNN] */
	perr = ta_pack_qseecom_bundle(ta_name, (uint8_t *)buf_va, alloc_len, &mdt_len, &img_len, &elf_class);
	if (perr != 0) {
		if (!used_region) {
			kmem_free(kernel_map, buf_va, (vm_size_t)(used_pre ? TA_START_PRE_SIZE : alloc_len));
		}
		ta_ret = perr; goto ta_leave;
	}

	{
		uint64_t flush_len = (img_len + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
		FlushPoC_DcacheRegion(buf_va, (size_t)flush_len);
		__asm__ volatile("dsb sy" ::: "memory");
	}

	img_arg = ta_start_imgbody ? (img_len - mdt_len) : img_len;
	note("app_start: \"%s\" mdt=%llu img=%llu (total=%llu body=%d) pa=%#llx (%s) -> calling QSEEOS APP_START\n",
	    ta_name, mdt_len, img_arg, img_len, ta_start_imgbody ? 1 : 0, pa,
	    used_region ? "qseecom_region" : (used_pre ? "pre-contig" : "contig"));
	result = ta_qseos("starting the application",
	    TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_APP_MGR, TA_CMD_APP_START),
	    TA_ARGS(3, TA_ARG_VALUE, TA_ARG_VALUE, TA_ARG_VALUE, 0, 0),
	    mdt_len, img_arg, pa, 0, answer);
	/* If total img_len got -2, retry once with body-only img_len = img_len - mdt_len */
	if (result == -2 && !ta_start_imgbody) {
		uint64_t alt_len = img_len - mdt_len;
		note("app_start: total img_len got -2, retrying once with body img_len=%llu (pa=%#llx)\n", alt_len, pa);
		memset(answer, 0, sizeof(answer));
		result = ta_qseos("starting the application (body len)",
		    TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_APP_MGR, TA_CMD_APP_START),
		    TA_ARGS(3, TA_ARG_VALUE, TA_ARG_VALUE, TA_ARG_VALUE, 0, 0),
		    mdt_len, alt_len, pa, 0, answer);
	}
	if (!used_region) {
		kmem_free(kernel_map, buf_va, (vm_size_t)(used_pre ? TA_START_PRE_SIZE : alloc_len));
	}
	if (result != 0) {
		note("app_start: SMC failed (%d)\n", result);
		ta_ret = EIO; goto ta_leave;
	}
	note("app_start: TZ answered status=%#llx resp_type=%#llx data=%#llx\n",
	    answer[0], answer[1], answer[2]);
	if (answer[0] == TA_RESULT_LISTENER) {
		note("app_start: BLOCKED ON QSEECOM LISTENER id=%#llx (%llu)!\n", answer[2], answer[2]);
		ta_ret = EIO; goto ta_leave;
	}
	if (answer[0] != TA_RESULT_SUCCESS) {
		ta_ret = ta_expect("starting the application", answer); goto ta_leave;
	}
	if (answer[1] == TA_RESP_TYPE_APP_ID && answer[2] != 0) {
		*app_id = (uint32_t)answer[2];
		ta_app_id = *app_id;
		note("app_start: \"%s\" LOADED in TrustZone! app_id=%u (%#x)\n", ta_name, *app_id, *app_id);
		if (ta_gf_real_enabled) {
			ta_gf_bringup_real();
		} else {
			uint8_t gf_buf[256];
			int32_t ta_rc = -1;
			memset(gf_buf, 0, sizeof(gf_buf));
			(void)vayu_fp_ta_gf_cmd(1, 1001, gf_buf, sizeof(gf_buf), &ta_rc);
			memset(gf_buf, 0, sizeof(gf_buf));
			(void)vayu_fp_ta_gf_cmd(1, 1002, gf_buf, sizeof(gf_buf), &ta_rc);
			memset(gf_buf, 0, sizeof(gf_buf));
			(void)vayu_fp_ta_gf_cmd(1, 1006, gf_buf, sizeof(gf_buf), &ta_rc);
		}
		ta_ret = 0; goto ta_leave;
	}
	ta_ret = EIO;
ta_leave:
	vayu_pas_ta_leave();
	return ta_ret;
}

/*
 * QSEEOS APP_SEND: the request in one page of ours, the answer in another, both read-write buffers.
 * Five arguments do not fit x2..x5, so -- as vayu_pas.c's memory assignment does it (:1801-1806) --
 * the first three go in the registers and the last two behind the address in x5, the spill itself
 * living in a third page of ours.
 */
static int
ta_send(uint32_t app_id, const void *request, uint32_t request_length, void *response, uint32_t response_capacity,
    uint32_t *response_length)
{
	uint64_t answer[3] = { 0, 0, 0 };
	uint64_t extended[TA_EXTENDED_WORDS];
	int32_t result;
	int ret = 0;

	lck_mtx_lock(ta_smc_lock);
	if (ta_tz_abandoned) {
		ret = EIO;
		goto out;
	}
	if (ta_pages() != 0) {
		ret = EIO;
		goto out;
	}
	if (request_length > TA_PAGE_DATA || response_capacity > TA_PAGE_DATA) {
		note("a request of %u bytes and an answer of %u do not fit the %u-byte pages of ours\n", request_length,
		    response_capacity, TA_PAGE_DATA);
		ret = EINVAL;
		goto out;
	}
	if (request == NULL || request_length == 0 || response == NULL || response_capacity == 0) {
		note("a request of %u bytes and an answer of %u are not a command\n", request_length,
		    response_capacity);
		ret = EINVAL;
		goto out;
	}
	memset(ta_page_request, 0, PAGE_SIZE);
	memcpy(ta_page_request, request, request_length);
	memset(ta_page_response, 0, PAGE_SIZE);
	memset(extended, 0, sizeof(extended));
	extended[0] = ta_page_response_phys;
	extended[1] = response_capacity;
	memcpy(ta_page_ctl, extended, sizeof(extended));
	FlushPoC_DcacheRegion((vm_offset_t)ta_page_request, PAGE_SIZE);
	FlushPoC_DcacheRegion((vm_offset_t)ta_page_response, PAGE_SIZE);
	FlushPoC_DcacheRegion((vm_offset_t)ta_page_ctl, PAGE_SIZE);
	result = ta_qseos("the application to take a request", TA_FUNCTION(TA_OWNER_TZ_APPS, TA_SVC_APP_ID,
	    TA_CMD_APP_SEND), TA_ARGS(5, TA_ARG_VALUE, TA_ARG_RW, TA_ARG_VALUE, TA_ARG_RW, TA_ARG_VALUE), app_id,
	    ta_page_request_phys, request_length, ta_page_ctl_phys, answer);
	if (result != 0) {
		ret = EIO;
		goto out;
	}
	for (unsigned lstep = 0; lstep < 64 &&
	    ((answer[0] == TA_RESULT_INCOMPLETE && answer[1] == TA_RESP_TYPE_LISTENER) ||
	     answer[0] == TA_RESULT_LISTENER); lstep++) {
		uint32_t lid = (uint32_t)answer[2];
		int lstatus = -1;
		if (answer[0] == TA_RESULT_LISTENER) {
			note("ta_send: BLOCKED_ON_LISTENER lid=%#x (step=%u), calling CONTINUE_BLOCKED(app=%u)\n",
			    lid, lstep, app_id);
			memset(answer, 0, sizeof(answer));
			result = ta_qseos("continue blocked request",
			    TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_LISTENER, TA_CMD_CONTINUE_BLOCKED),
			    TA_ARGS(1, TA_ARG_VALUE, 0, 0, 0, 0),
			    (uint64_t)app_id, 0, 0, 0, answer);
		} else {
			if (lid == TA_GPFILE_LISTENER_ID && ta_gpfile_registered && ta_gpfile_sb != NULL) {
				FlushPoC_DcacheRegion((vm_offset_t)ta_gpfile_sb, TA_GPFILE_SB_SIZE);
				lstatus = ta_gpfile_handle_request();
				__asm__ volatile("dsb sy" ::: "memory");
				FlushPoC_DcacheRegion((vm_offset_t)ta_gpfile_sb, TA_GPFILE_SB_SIZE);
			} else if (lid == TA_FS_LISTENER_ID && ta_fs_registered && ta_fs_sb != NULL) {
				FlushPoC_DcacheRegion((vm_offset_t)ta_fs_sb, TA_FS_SB_SIZE);
				lstatus = ta_fs_handle_request();
				__asm__ volatile("dsb sy" ::: "memory");
				FlushPoC_DcacheRegion((vm_offset_t)ta_fs_sb, TA_FS_SB_SIZE);
			} else {
				note("ta_send: unhandled QSEECOM listener id=%#x (step=%u), replying status=-1\n", lid, lstep);
			}
			memset(answer, 0, sizeof(answer));
			result = ta_qseos("listener response",
			    TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_LISTENER, TA_CMD_LISTENER_RESP),
			    TA_ARGS(2, TA_ARG_VALUE, TA_ARG_VALUE, 0, 0, 0),
			    (uint64_t)lid, (uint64_t)(int64_t)lstatus, 0, 0, answer);
		}
		if (result != 0) {
			ret = EIO;
			goto out;
		}
	}
	if ((answer[0] == TA_RESULT_INCOMPLETE && answer[1] == TA_RESP_TYPE_LISTENER) ||
	    answer[0] == TA_RESULT_LISTENER) {
		note("ta_send: still on listener ans=(%#llx,%#llx,%#llx) after 64 rounds!\n",
		    answer[0], answer[1], answer[2]);
		ret = EIO;
		goto out;
	}
	if (answer[0] != TA_RESULT_SUCCESS) {
		ret = ta_expect("the request", answer);
		goto out;
	}
	FlushPoC_DcacheRegion((vm_offset_t)ta_page_response, PAGE_SIZE);
	memcpy(response, ta_page_response, response_capacity);
	*response_length = response_capacity;
	note("the application answered %u bytes of the %u it was offered\n", *response_length, response_capacity);
out:
	lck_mtx_unlock(ta_smc_lock);
	return ret;
}

/* ---- the ioctls -------------------------------------------------------------------------------- */

/* The three conditions every call needs, whichever one it is. */
static bool
ta_scm_ready(const char *what)
{
	if (ta_quiescing) {
		note("%s: the kernel is on its way back to the loader: no further call into TrustZone\n", what);
		return false;
	}
	if (ta_level < 2) {
		note("%s: needs vayu_fp_real=2 or more (this boot has %u)\n", what, ta_level);
		return false;
	}
	if (!ta_scm) {
		note("%s: the QSEECOM calls are off (vayu_fp_ta_scm=1 is what allows them): nothing is sent "
		    "to the secure world this boot\n", what);
		return false;
	}
	return true;
}

/*
 * ... and, for everything that needs the application, that the app manager is there.  The probe is
 * the exception: it is what tells an operator that the interface is absent, so it asks its own
 * questions -- the "is this call available" of the SIP owner and QSEECOM's version -- even when the
 * answer to them is what says so.
 */
static bool
ta_trustzone_ready(const char *what)
{
	if (!ta_scm_ready(what)) {
		return false;
	}
	if (!ta_settle_convention()) {
		note("%s: the QSEECOM app manager is not there, so this call is not made\n", what);
		return false;
	}
	return true;
}

static int
ta_ioctl_probe(struct vayu_fp_ta_probe *probe)
{
	int ret;

	memset(probe, 0, sizeof(*probe));
	if (!ta_scm_ready("the probe")) {
		probe->status = EIO;
		return EIO;
	}
	probe->convention = ta_convention == TA_SCM_64 ? 1 : 0;
	probe->available = (uint32_t)ta_available(TA_FUNCTION(TA_OWNER_QSEE_OS, TA_SVC_APP_MGR, TA_CMD_APP_LOOKUP));
	ret = ta_version(&probe->version);
	if (ret != 0) {
		probe->status = ret;
		return ret;
	}
	ta_version_word = probe->version;
	probe->status = 0;
	return 0;
}

static int
ta_ioctl_mdt(struct vayu_fp_ta_mdt *mdt, bool load)
{
	uint64_t placed = 0;

	memset(mdt, 0, sizeof(*mdt));
	if (ta_quiescing) {
		mdt->status = EIO;
		return EIO;
	}
	if (!ta_image_read(&ta_image)) {
		mdt->status = ENOENT;
		return ENOENT;
	}
	mdt->segments = ta_image.segments;
	mdt->elf_class = ta_image.elf_class;
	mdt->relocatable = ta_image.relocatable;
	mdt->header_bytes = ta_image.header_size;
	mdt->files_bytes = ta_image.files;
	mdt->image_bytes = ta_image.size;
	ta_image_segments = ta_image.segments;
	ta_image_elf_class = ta_image.elf_class;
	ta_image_header_bytes = ta_image.header_size;
	ta_image_files_bytes = ta_image.files;
	ta_image_size_bytes = ta_image.size;
	ta_image_placed_phys = 0;
	ta_image_state = VAYU_FP_TA_IMAGE_READ;
	if (!load) {
		mdt->status = 0;
		return 0;
	}
	if (!ta_load) {
		note("the image is read and checked but not written: vayu_fp_ta_load=1 is what allows that\n");
		ta_image_forget(&ta_image);
		mdt->status = EACCES;
		return EACCES;
	}
	if (!ta_region) {
		note("the image is read and checked but not written: vayu_fp_ta_region=1 is what allows the "
		    "qseecom region to be written, and it is the one address here that belongs to the secure "
		    "world\n");
		ta_image_forget(&ta_image);
		mdt->status = EACCES;
		return EACCES;
	}
	if (!ta_image_place(&ta_image, &placed)) {
		ta_image_state = VAYU_FP_TA_IMAGE_FAILED;
		ta_image_forget(&ta_image);             /* (a failed placement keeps nothing either) */
		mdt->status = EIO;
		return EIO;
	}
	mdt->placed_phys = placed;
	mdt->status = 0;
	ta_image_placed_phys = placed;
	ta_image_state = VAYU_FP_TA_IMAGE_PLACED;
	ta_image_forget(&ta_image);            /* (the bytes are in the region; the files need not stay) */
	return 0;
}

static int
ta_ioctl_lookup(struct vayu_fp_ta_lookup *lookup)
{
	uint32_t app_id = 0;
	int ret;

	memset(lookup, 0, sizeof(*lookup));
	strlcpy(lookup->name, ta_name, sizeof(lookup->name));
	if (!ta_trustzone_ready("the lookup")) {
		lookup->status = EIO;
		return EIO;
	}
	ret = ta_lookup(&app_id);
	if (ret != 0) {
		lookup->status = ret;
		return ret;
	}
	ta_app_id = app_id;
	lookup->app_id = app_id;
	lookup->status = 0;
	return 0;
}

static int
ta_ioctl_send(struct vayu_fp_ta_send *send)
{
	uint32_t length = 0;
	int ret;

	if (send->request_length == 0 || send->request_length > sizeof(send->request) ||
	    send->response_capacity == 0 || send->response_capacity > sizeof(send->response)) {
		send->status = EINVAL;
		return EINVAL;
	}
	if (!ta_trustzone_ready("the request")) {
		send->status = EIO;
		return EIO;
	}
	if (ta_app_id == 0 && ta_lookup(&ta_app_id) != 0) {
		send->status = ENOTCONN;
		return ENOTCONN;
	}
	memset(send->response, 0, sizeof(send->response));
	ret = ta_send(ta_app_id, send->request, send->request_length, send->response, send->response_capacity, &length);
	if (ret != 0) {
		send->status = ret;
		return ret;
	}
	send->response_length = length;
	send->status = 0;
	return 0;
}

/*
 * The application released.  QSEEOS has no SCM that stops one (ml-qcom_scm.c:1524-1833 has get_version,
 * app_get_id and app_send and nothing else): the id is dropped here, and an application that must stop
 * is asked to by its own client protocol through VAYU_FP_TA_IOC_SEND first.
 */
static int
ta_ioctl_release(uint32_t *released)
{
	uint32_t app_id = ta_app_id;

	*released = app_id;
	ta_app_id = 0;
	ta_image_state = VAYU_FP_TA_IMAGE_NONE;
	ta_image_segments = 0;
	ta_image_elf_class = 0;
	ta_image_header_bytes = 0;
	ta_image_files_bytes = 0;
	ta_image_size_bytes = 0;
	ta_image_placed_phys = 0;
	note("the application%s released (there is no QSEEOS call that stops one: the id is dropped)\n",
	    app_id != 0 ? " is" : " was not");
	ta_image_forget(&ta_image);
	return 0;
}

static int ta_ioctl_face(u_long command, caddr_t data);

int
vayu_fp_ta_ioctl(u_long command, caddr_t data)
{
	int ret;

	if (data == NULL) {
		return EINVAL;
	}
	/*
	 * The two commands of this tree's face are answered without ta_lock: an AUTH waits for a finger
	 * for seconds, and holding the loader's lock for that would keep the probe and the report out.
	 */
	if (command == VAYU_FP_TA_IOC_BIO_INFO || command == VAYU_FP_TA_IOC_GF) {
		return ta_ioctl_face(command, data);
	}
	lck_mtx_lock(ta_lock);
	switch (command) {
	case VAYU_FP_TA_IOC_PROBE:
		ret = ta_ioctl_probe((struct vayu_fp_ta_probe *)(void *)data);
		break;
	case VAYU_FP_TA_IOC_MDT:
		ret = ta_ioctl_mdt((struct vayu_fp_ta_mdt *)(void *)data, false);
		break;
	case VAYU_FP_TA_IOC_LOAD:
		ret = ta_ioctl_mdt((struct vayu_fp_ta_mdt *)(void *)data, true);
		break;
	case VAYU_FP_TA_IOC_LOOKUP:
		ret = ta_ioctl_lookup((struct vayu_fp_ta_lookup *)(void *)data);
		break;
	case VAYU_FP_TA_IOC_SEND:
		ret = ta_ioctl_send((struct vayu_fp_ta_send *)(void *)data);
		break;
	case VAYU_FP_TA_IOC_RELEASE:
		ret = ta_ioctl_release((uint32_t *)(void *)data);
		break;
	default:
		ret = ENOTTY;
		break;
	}
	lck_mtx_unlock(ta_lock);
	return ret;
}

size_t
vayu_fp_ta_report(char *text, size_t size)
{
	size_t length;

	lck_mtx_lock(ta_lock);
	length = ta_report_len < size ? ta_report_len : size;
	memcpy(text, ta_report, length);
	if (length == size && size != 0) {
		text[size - 1] = 0;
	}
	lck_mtx_unlock(ta_lock);
	return length;
}

/* ---- what the probe publishes ------------------------------------------------------------------ */

/* The last line of the loader's own log: the note() ring is a flat buffer of lines. */
static void
ta_last_note(char *text, size_t size)
{
	size_t end = ta_report_len;
	size_t start = 0;

	while (end != 0 && (ta_report[end - 1] == '\n' || ta_report[end - 1] == '\r')) {
		end--;
	}
	for (start = end; start != 0 && ta_report[start - 1] != '\n'; start--) {
		;
	}
	if (end - start >= size) {
		end = start + size - 1;
	}
	memcpy(text, ta_report + start, end - start);
	text[end - start] = 0;
}

static void
ta_state_locked(struct vayu_fp_ta_state *state)
{
	memset(state, 0, sizeof(*state));
	state->ts_level = ta_level;
	state->ts_load = ta_load ? 1 : 0;
	state->ts_image = ta_image_state;
	state->ts_segments = ta_image_segments;
	state->ts_elf_class = ta_image_elf_class;
	state->ts_header_bytes = ta_image_header_bytes;
	state->ts_files_bytes = ta_image_files_bytes;
	state->ts_image_bytes = ta_image_size_bytes;
	state->ts_placed_phys = ta_image_placed_phys;
	state->ts_app_id = ta_app_id;
	state->ts_ready = ta_app_id != 0 ? 1 : 0;
	state->ts_version = ta_version_word;
	state->ts_scm = ta_scm ? 1 : 0;
	state->ts_region = ta_region ? 1 : 0;
	ta_last_note(state->ts_note, sizeof(state->ts_note));
}

void
vayu_fp_ta_state_get(struct vayu_fp_ta_state *state)
{
	if (state == NULL) {
		return;
	}
	lck_mtx_lock(ta_lock);
	ta_state_locked(state);
	lck_mtx_unlock(ta_lock);
}

/*
 * The two permissions, for bsd/dev/vayu_fp.c: read without the lock because both are written once in
 * vayu_fp_ta_init() before any thread that could ask, and never again.
 */
bool
vayu_fp_ta_scm_allowed(void)
{
	return ta_scm;
}

bool
vayu_fp_ta_region_allowed(void)
{
	return ta_region;
}

/*
 * The whole staging sequence, for the driver's diagnostic probe: the QSEEOS version, the image read
 * out of /fw, its placement (only with vayu_fp_ta_load=1) and the lookup that gives the client its
 * id.  The bundle's files are released as soon as they are in the region.  Nothing here is what a
 * plain read of /dev/vayu-fp would do: a caller asks for it with VAYU_FP_IOC_DIAG.
 */
int
vayu_fp_ta_stage(struct vayu_fp_ta_state *state)
{
	struct vayu_fp_ta_mdt mdt;
	struct vayu_fp_ta_lookup lookup;
	struct vayu_fp_ta_probe probe;
	int error = 0;

	if (state == NULL) {
		return EINVAL;
	}
	lck_mtx_lock(ta_lock);
	if (ta_quiescing) {
		error = EIO;
		goto out;
	}
	if (ta_level < 2) {
		note("the staging needs vayu_fp_real=2 or more (this boot has %u)\n", ta_level);
		error = EPERM;
		goto out;
	}
	if (!ta_scm) {
		note("the staging stops before its first step: the QSEECOM calls need vayu_fp_ta_scm=1, and "
		    "without them there is no lookup to make\n");
		error = EPERM;
		goto out;
	}

	/*
	 * The steps below are asked in the order Linux's QSEECom_start_app takes them, and the first two
	 * are not fatal: the version and the bundle are what an operator reads when the lookup then says
	 * "no such application", and a missing /fw must not keep this file from asking for an
	 * application QSEEOS already holds.  Only the lookup decides whether the client is up.
	 */
	if (ta_ioctl_probe(&probe) != 0) {
		note("the version query failed (%d): the lookup is still worth asking, and it is next\n",
		    probe.status);
	}

	/*
	 * The image is placed only when vayu_fp_ta_load=1 and vayu_fp_ta_region=1 asked for it; the
	 * bundle is read and checked either way, and the region is not mapped at all without them.
	 */
	if (ta_ioctl_mdt(&mdt, ta_load != 0 && ta_region != 0) != 0) {
		note("the bundle was not placed (%d): the lookup asks for an application QSEEOS already "
		    "holds\n", mdt.status);
	}

	if (ta_ioctl_lookup(&lookup) != 0) {
		uint32_t started_id = 0;
		if (ta_start_enabled && ta_load_start(&started_id) == 0 && started_id != 0) {
			lookup.app_id = started_id;
			lookup.status = 0;
			error = 0;
		} else if (ta_f46_cfg.bio_ta_enabled && ta_qsee_app_arg != 0) {
			ta_app_id = ta_qsee_app_arg;
			lookup.app_id = ta_qsee_app_arg;
			lookup.status = 0;
			error = 0;
			note("stage(f46): adopted explicit app_id=%#x\n", ta_app_id);
		} else {
			error = lookup.status != 0 ? lookup.status : EIO;
			goto out;
		}
	}
	/* F46-03: ensure bringup runs for already-loaded gfvayu (e.g. app 0x3) */
	if (ta_f46_cfg.bio_ta_enabled && ta_app_id != 0 && ta_gf_real_enabled && !ta_gf_bringup_done) {
		ta_gf_bringup_real();
	}
out:
	ta_state_locked(state);
	state->ts_result = error;
	lck_mtx_unlock(ta_lock);
	return error;
}

/* ---- start and stop ---------------------------------------------------------------------------- */

/*
 * Called by bsd/dev/vayu_fp.c once the device exists, and only when vayu_fp_real is not 0.  No file
 * is read, no page is taken and no memory is mapped here: the first ioctl that needs them takes
 * them, so a boot that never asks costs nothing.
 */
void
vayu_fp_ta_init(uint32_t level)
{
	uint32_t load = 0, scm = 0, region = 0, start_arg = 0;

	ta_level = level;
	if (PE_parse_boot_argn("vayu_fp_ta_load", &load, sizeof(load))) {
		ta_load = load != 0;
	}
	if (PE_parse_boot_argn("vayu_fp_ta_scm", &scm, sizeof(scm))) {
		ta_scm = scm != 0;
	}
	if (PE_parse_boot_argn("vayu_fp_ta_region", &region, sizeof(region))) {
		ta_region = region != 0;
	}
	if (PE_parse_boot_argn("vayu_fp_ta_start", &start_arg, sizeof(start_arg))) {
		ta_start_enabled = start_arg != 0;
	}
	{
		uint32_t v = 0;
		if (PE_parse_boot_argn("vayu_fp_ta_notif", &v, sizeof(v))) { ta_start_notif = v != 0; }
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_ta_imgbody", &v, sizeof(v))) { ta_start_imgbody = v != 0; }
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_ta_cmnlib", &v, sizeof(v))) { ta_start_cmnlib = v != 0; }
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_gf_real", &v, sizeof(v))) { ta_gf_real_enabled = v != 0; }
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_gpfile", &v, sizeof(v))) { ta_gpfile_mode = v; }
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_gf_auto", &v, sizeof(v))) { ta_gf_auto_enabled = v != 0; }
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_min_tpl", &v, sizeof(v))) { ta_gf_min_tpl = v; }
		/* vayu_fp_f15 no longer sets ta_gf_drain=1 (pass=2 double-consumed Phase 1 steps); vayu_fp_gf_drain stays opt-in */
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_gf_drain", &v, sizeof(v))) { ta_gf_drain = v != 0; }
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_gf_img", &v, sizeof(v))) { ta_gf_img = v != 0; }
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_gf_cfg_dump", &v, sizeof(v))) { ta_gf_cfg_dump = v != 0; }
		{
			char sets[128];
			if (PE_parse_boot_argn("vayu_fp_gf_cfg_set", sets, sizeof(sets))) {
				ta_gf_cfg_parse_set(sets);
			}
		}
	}
	/* F46-03: parse vayu_fp_bio_ta + vayu_fp_f45 with explicit =0 override */
	{
		struct vayu_fp_f46_boot_inputs fin;
		uint32_t tmp = 0;
		memset(&fin, 0, sizeof(fin));
		fin.has_f46 = PE_parse_boot_argn("vayu_f46", &fin.f46, sizeof(fin.f46));
		fin.has_f45 = PE_parse_boot_argn("vayu_f45", &fin.f45, sizeof(fin.f45));
		fin.has_fp_f45 = PE_parse_boot_argn("vayu_fp_f45", &fin.fp_f45, sizeof(fin.fp_f45));
		fin.has_fp_bio_ta = PE_parse_boot_argn("vayu_fp_bio_ta", &fin.fp_bio_ta, sizeof(fin.fp_bio_ta));
		fin.has_fdt_recal = PE_parse_boot_argn("vayu_fp_fdt_recal", &fin.fdt_recal, sizeof(fin.fdt_recal));
		vayu_fp_f46_resolve_cfg(&fin, &ta_f46_cfg);
		if (PE_parse_boot_argn("vayu_fp_qsee_app", &tmp, sizeof(tmp)) && tmp != 0) {
			ta_qsee_app_arg = tmp;
		} else if (PE_parse_boot_argn("vayu_fp_ta_app_id", &tmp, sizeof(tmp)) && tmp != 0) {
			ta_qsee_app_arg = tmp;
		}
		if (ta_f46_cfg.bio_ta_enabled) {
			uint32_t dummy = 0;
			if (!PE_parse_boot_argn("vayu_fp_ta_scm", &dummy, sizeof(dummy))) ta_scm = true;
			if (!PE_parse_boot_argn("vayu_fp_ta_start", &dummy, sizeof(dummy))) ta_start_enabled = true;
			if (!PE_parse_boot_argn("vayu_fp_ta_cmnlib", &dummy, sizeof(dummy))) ta_start_cmnlib = true;
			if (!PE_parse_boot_argn("vayu_fp_gf_real", &dummy, sizeof(dummy))) ta_gf_real_enabled = true;
			if (!PE_parse_boot_argn("vayu_fp_ta_region", &dummy, sizeof(dummy))) ta_region = true;
			if (!PE_parse_boot_argn("vayu_fp_ta_load", &dummy, sizeof(dummy))) ta_load = true;
			if (!PE_parse_boot_argn("vayu_fp_gpfile", &dummy, sizeof(dummy))) ta_gpfile_mode = 2u;
			note("f46: vayu_fp_bio_ta=1 armed gfvayu TA (scm=%d start=%d cmnlib=%d gf_real=%d region=%d gpfile=%u f45=%d)\n",
			    ta_scm ? 1 : 0, ta_start_enabled ? 1 : 0, ta_start_cmnlib ? 1 : 0,
			    ta_gf_real_enabled ? 1 : 0, ta_region ? 1 : 0, ta_gpfile_mode,
			    ta_f46_cfg.f45_enabled ? 1 : 0);
		}
	}
	if (ta_start_enabled && ta_scm && ta_start_pre_va == 0) {
		kern_return_t kr_pre = kmem_alloc_contig(kernel_map, &ta_start_pre_va, TA_START_PRE_SIZE, PAGE_MASK,
		    TA_MAX_PNUM_4G, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		if (kr_pre == KERN_SUCCESS && ta_start_pre_va != 0) {
			uint64_t pre_pa = kvtophys(ta_start_pre_va);
			if (pre_pa != 0 && pre_pa + TA_START_PRE_SIZE <= 0x100000000ULL) {
				note("app_start: pre-reserved %u B <4GiB contig at pa=%#llx\n", TA_START_PRE_SIZE, pre_pa);
			} else {
				note("app_start: early pre-reserve pa=%#llx is >= 4GiB, freeing\n", pre_pa);
				kmem_free(kernel_map, ta_start_pre_va, TA_START_PRE_SIZE);
				ta_start_pre_va = 0;
			}
		} else {
			ta_start_pre_va = 0;
			note("app_start: early pre-reserve %u B <4GiB failed (%d)\n", TA_START_PRE_SIZE, kr_pre);
		}
	}
	/* ta_gf_big is mapped lazily inside vayu_fp_ta_gf_irq() AFTER app_start verifies qseecom_region */
	if (PE_parse_boot_argn("vayu_fp_ta_name", ta_name, sizeof(ta_name)) && ta_name[0] == 0) {
		strlcpy(ta_name, "gfvayu", sizeof(ta_name));
	}
	/*
	 * This tree's own five: vayu_fp_qsee=1 opens the channel by itself (bsd/dev/vayu_fp.c has always
	 * documented it that way, and iokit/Kernel/arm/MiniAppleBiometric.cpp asks for it), the two
	 * dispatch codes are what VAYU_FP_IOC_QSEE sends when its caller gives none, and the last two are
	 * the AUTH's behaviours below.
	 */
	{
		uint32_t v = 0;
		if (PE_parse_boot_argn("vayu_fp_qsee", &v, sizeof(v)) && v != 0) {
			ta_scm = true;
		}
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_qsee_code", &v, sizeof(v))) {
			ta_code = v;
		}
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_qsee_cap", &v, sizeof(v))) {
			ta_capture_code = v;
		}
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_f15", &v, sizeof(v))) {
			ta_gf_f15 = v;
		}
		v = 0;
		if (PE_parse_boot_argn("vayu_fp_gf_op_id", &v, sizeof(v))) {
			ta_gf_op_id_on = v != 0;
		}
	}
	if (ta_gf_f15 != 0 || ta_gf_op_id_on) {
		note("auth: vayu_fp_f15=%u (an arm is kept on %d/%d: %s), vayu_fp_gf_op_id=%u\n", ta_gf_f15,
		    TA_GF_ERROR_NOT_MATCH, TA_GF_ERROR_1094,
		    ta_gf_f15 >= 2 ? "and a new touch is required, the line drained first" :
		    ta_gf_f15 != 0 ? "a new touch is required" : "no retry", ta_gf_op_id_on ? 1 : 0);
	}
	note("level %u (vayu_fp_real), application \"%s\": the QSEECOM calls are %s, the image is %s, "
	    "the qseecom region is %s\n", level, ta_name,
	    ta_scm ? "allowed (vayu_fp_ta_scm=1)" : "off (vayu_fp_ta_scm=1 allows them)",
	    ta_load ? "written when the region allows it (vayu_fp_ta_load=1)" :
	    "only read and checked (vayu_fp_ta_load=1 writes it)",
	    ta_region ? "writable (vayu_fp_ta_region=1)" :
	    "not mapped at all (vayu_fp_ta_region=1 maps it)");
}

/*
 * On the way back to the loader and on a panic: no lock, no sleep, no printf, exactly as
 * bsd/dev/vayu_fp.c's quiesce is written -- only the flag and the loader's own log, character by
 * character, because this runs with interrupts off.
 */
void
vayu_fp_ta_quiesce(void)
{
	ta_quiescing = true;
	if (ta_level >= 2) {
		const char *line = "vayu-fp-ta: no further call into TrustZone from here on\n";

		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
	}
}

/* ================================================================================================== */
/* ---- the face this tree's callers already speak --------------------------------------------------- */
/* ================================================================================================== */

/*
 * bsd/dev/vayu_fp.c, iokit/Kernel/arm/MiniAppleBiometric.cpp and sys/vayu_fp_ta.h were written
 * against two things this loader must keep: a channel that answers one dispatch code at a time, and a
 * record that says whether the scanner may be asked at all.  Both are a thin layer over the same
 * pages and the same APP_SEND that the loader above uses -- nothing below invents a call, and a
 * refusal from the application is reported as the refusal it is.
 *
 * The interrupt line: the AUTH below waits for the touch the sensor announces, and the pin's window
 * belongs to bsd/dev/vayu_fp.c, which is what resolves the TLMM tile.  The driver hands the window
 * over once, at its init, with vayu_fp_ta_irq_pin(); 0 (a boot without vayu_fp_irq_tile= or
 * vayu_fp_tile_scan=1) means the AUTH arms the application and reports EBUSY rather than guessing an
 * edge that nothing watches.
 */

#define TA_TLMM_IO_OFF          0x4u            /* the pin's io register (bsd/dev/vayu_fp.c:254) */
#define TA_TLMM_IO_IN           0x1u            /* its input bit (:261) */
#define TA_IRQ_POLL_US          2000u           /* the poll bsd/dev/vayu_fp.c's own wait uses (:2078) */
#define TA_AUTH_ARM_DELAY_US    50000u          /* between two arms (fp.c:2527) */
#define TA_AUTH_SETTLE_DELAY_US 10000u          /* the same once the touch has been drained (fp.c:2527) */
#define TA_GF_IRQ_STEP_DONE     0x80u           /* the trustlet's irq word: the step it was asked ran */

void
vayu_fp_ta_irq_pin(vm_offset_t pin)
{
	ta_irq_pin = pin;
}

static int
ta_irq_level(void)
{
	return ta_irq_pin != 0 &&
	    (*(volatile uint32_t *)(ta_irq_pin + TA_TLMM_IO_OFF) & TA_TLMM_IO_IN) != 0;
}

/*
 * A rising edge on the line, as bsd/dev/vayu_fp.c:2066 waits for one: allow_high answers true at once
 * when the line is already high (a touch the trustlet has not taken yet), and otherwise a low-to-high
 * change is what counts.  A cancel request ends the wait, which is what lets a cancelled
 * authentication return inside its caller's lifetime.
 */
static bool
ta_wait_irq_rising(uint32_t timeout_ms, bool allow_high)
{
	uint64_t deadline;
	int previous;

	if (ta_irq_pin == 0) {
		return false;
	}
	deadline = ta_now_us() + (uint64_t)(timeout_ms != 0 ? timeout_ms : 4000u) * 1000ull;
	previous = ta_irq_level();
	if (allow_high && previous != 0) {
		return true;
	}
	for (;;) {
		int level;

		if (ta_gf_cancel_req != 0) {
			return false;
		}
		level = ta_irq_level();
		if (level != 0 && previous == 0) {
			return true;
		}
		previous = level;
		if (ta_now_us() >= deadline) {
			return false;
		}
		delay_for_interval(TA_IRQ_POLL_US, NSEC_PER_USEC);
	}
}

static bool
ta_wait_irq_low(uint32_t timeout_ms)
{
	uint64_t deadline;

	if (ta_irq_pin == 0) {
		return false;
	}
	deadline = ta_now_us() + (uint64_t)(timeout_ms != 0 ? timeout_ms : 400u) * 1000ull;
	for (;;) {
		if (ta_gf_cancel_req != 0) {
			return false;
		}
		if (ta_irq_level() == 0) {
			return true;
		}
		if (ta_now_us() >= deadline) {
			return false;
		}
		delay_for_interval(TA_IRQ_POLL_US, NSEC_PER_USEC);
	}
}

bool
vayu_fp_ta_ready(void)
{
	return ta_app_id != 0 && !ta_quiescing;
}

void
vayu_fp_ta_status_get(struct vayu_fp_ta_status *out)
{
	if (out == NULL) {
		return;
	}
	lck_mtx_lock(ta_lock);
	memset(out, 0, sizeof(*out));
	out->ts_ready = ta_app_id != 0 ? 1u : 0u;
	out->ts_app = ta_app_id;
	out->ts_version = ta_version_word;
	out->ts_calls = ta_calls;
	out->ts_convention = ta_convention != 0 ? 64u : 32u;
	out->ts_result = ta_last_result;
	lck_mtx_unlock(ta_lock);
}

uint32_t
vayu_fp_ta_code(void)
{
	return ta_code;
}

uint32_t
vayu_fp_ta_capture_code(void)
{
	return ta_capture_code;
}

/* The 16-byte header bsd/sys/vayu_fp.h's VAYU_FP_IOC_QSEE carries in front of a request. */
struct ta_header {
	uint32_t qh_cmd;
	uint32_t qh_status;
	uint32_t qh_length;
	uint32_t qh_reserved;
};

/*
 * One dispatch code, one answer: the request's header and payload into a page of ours, one APP_SEND,
 * then the answer's header and payload out.  This is the shape bsd/dev/vayu_fp.c's VAYU_FP_IOC_QSEE
 * and the IOKit client ask for; the call underneath is the same ta_send() the loader uses, so the
 * answer is the application's (a nonzero header status is reported as it stands, never as success).
 */
int
vayu_fp_ta_send(uint32_t code, const void *payload, uint32_t length, void *answer, uint32_t capacity,
    uint32_t *answer_length, uint32_t *status)
{
	struct ta_header *header;
	uint8_t *request = NULL, *response = NULL;
	uint32_t got = 0;
	int error = 0;

	if (answer_length != NULL) {
		*answer_length = 0;
	}
	if (status != NULL) {
		*status = 0;
	}
	if (code == 0) {
		return EINVAL;
	}
	if (length > TA_PAGE_DATA - sizeof(struct ta_header) ||
	    capacity > TA_PAGE_DATA - sizeof(struct ta_header) || (length != 0 && payload == NULL)) {
		return EINVAL;
	}
	if (!vayu_fp_ta_ready()) {
		return ENOTCONN;
	}
	request = kalloc_data(PAGE_SIZE, Z_WAITOK | Z_ZERO);
	response = kalloc_data(PAGE_SIZE, Z_WAITOK | Z_ZERO);
	if (request == NULL || response == NULL) {
		error = ENOMEM;
		goto out;
	}
	header = (struct ta_header *)(void *)request;
	header->qh_cmd = code;
	header->qh_status = 0;
	header->qh_length = length;
	header->qh_reserved = 0;
	if (length != 0) {
		memcpy(request + sizeof(*header), payload, length);
	}
	error = ta_send(ta_app_id, request, (uint32_t)sizeof(*header) + length, response,
	    (uint32_t)sizeof(*header) + capacity, &got);
	ta_calls++;
	if (error != 0) {
		goto out;
	}
	header = (struct ta_header *)(void *)response;
	if (header->qh_cmd != code) {
		note("code %#x: the answer carries command %#x instead\n", code, header->qh_cmd);
		error = EPROTO;
		goto out;
	}
	if (header->qh_length > capacity) {
		note("code %#x: the answer is %u bytes, the room was %u\n", code, header->qh_length, capacity);
		error = EMSGSIZE;
		goto out;
	}
	if (header->qh_length != 0 && answer != NULL) {
		memcpy(answer, response + sizeof(*header), header->qh_length);
	}
	if (answer_length != NULL) {
		*answer_length = header->qh_length;
	}
	if (status != NULL) {
		*status = header->qh_status;
	}
out:
	if (request != NULL) {
		kfree_data(request, PAGE_SIZE);
	}
	if (response != NULL) {
		kfree_data(response, PAGE_SIZE);
	}
	ta_last_result = error;
	return error;
}

/* ---- the record VAYU_FP_TA_IOC_BIO_INFO answers with --------------------------------------------- */

/*
 * The trustlet's half of it; bsd/dev/vayu_fp.c fills the sensor's half (its chip id, what it has read
 * of the pins and whether the SE is configured) after this returns, exactly as the 8796 line's
 * fp_bio_info() does.  The flags below are the ones this file can answer for.
 */
int
vayu_fp_ta_bio_info(struct vayu_fp_ta_bio_info *info)
{
	struct vayu_fp_ta_state state;

	if (info == NULL) {
		return EINVAL;
	}
	if (info->bi_magic != VAYU_FP_TA_MAGIC || info->bi_version != VAYU_FP_TA_VERSION) {
		note("bio: magic %#x version %u is not this ABI's (%#x, %u)\n", info->bi_magic,
		    info->bi_version, VAYU_FP_TA_MAGIC, VAYU_FP_TA_VERSION);
		return EINVAL;
	}
	lck_mtx_lock(ta_lock);
	memset(&state, 0, sizeof(state));
	ta_state_locked(&state);
	info->bi_level = ta_level;
	info->bi_calls = ta_calls;
	lck_mtx_unlock(ta_lock);

	info->bi_flags = 0;
	info->bi_ready = 0;
	if (state.ts_ready != 0) {
		info->bi_flags |= VAYU_FP_TA_F_TA | VAYU_FP_TA_F_SECURE;
	}
	if (ta_gf_sensor_ready) {
		info->bi_flags |= VAYU_FP_TA_F_READY | VAYU_FP_TA_F_DETECT;
	}
	if (ta_gf_real_enabled && state.ts_ready != 0) {
		info->bi_flags |= VAYU_FP_TA_F_CAPTURE;
	}
	info->bi_max_fingers = VAYU_FP_TA_MAX_FINGERS;
	info->bi_ta_version = state.ts_version;
	info->bi_segments = state.ts_segments;
	info->bi_image_bytes = (uint32_t)state.ts_image_bytes;
	info->bi_placed_phys = state.ts_placed_phys;
	snprintf(info->bi_detail, sizeof(info->bi_detail), "app \"%s\" %s, image %s, region %s, gf %s", ta_name,
	    state.ts_ready != 0 ? "reachable" : "not loaded",
	    state.ts_image == VAYU_FP_TA_IMAGE_PLACED ? "placed" :
	    state.ts_image == VAYU_FP_TA_IMAGE_READ ? "read" :
	    state.ts_image == VAYU_FP_TA_IMAGE_FAILED ? "failed" : "not read",
	    ta_region ? "writable" : "not mapped", ta_gf_real_enabled ? "on" : "off");
	return 0;
}

/* ---- the Goodix operations, one ioctl each ------------------------------------------------------ */

/*
 * AUTHENTICATE with the two behaviours vayu_fp_f15 names, both from i16-f12's fp_bio_auth()
 * (bsd/dev/vayu_fp.c:2397-2554):
 *
 *   1 (or more)  an authentication the trustlet refuses with GF_ERROR_NOT_MATCH, or with its "sensor
 *                not ready" 1094, arms the application again instead of ending the caller's wait:
 *                the finger stays on the part, and the retry is what turns a partial touch into a
 *                match. 1094 is armed four times at most (fp.c:2412, :2499-2500).
 *   2 (or more)  the touch is drained first -- a cancel, then the line watched until it is low -- and
 *                only a NEW rising edge counts (allow_high false, fp.c:2462-2473); between two arms
 *                the line is watched low again (fp.c:2506).  Without it a touch the trustlet has
 *                already taken is re-read as a second one and the match after it is lost.
 *
 * vayu_fp_gf_op_id=1 gives every arm its own operation id (fp.c:2413, :2507), which is what lets the
 * trustlet tell two attempts at the same finger apart.
 */
static int
ta_gf_auth(struct vayu_fp_ta_gf *gf)
{
	uint32_t timeout_ms = gf->gf_timeout_ms != 0 ? gf->gf_timeout_ms : 5000u;
	uint64_t deadline;
	uint64_t op_id = 0;
	uint32_t retries_1094 = 0;
	int32_t ta_rc = -1;
	int error, result = EAGAIN;

	ta_gf_cancel_req = 0;
	/* F46-03: F45-01 debounced rising-edge + mandatory lift gate in ta_gf_auth */
	if (ta_f46_cfg.f45_enabled) {
		struct vayu_fp_f46_irq_sm irq_sm;
		bool clean_idle_seen = false;
		if (!ta_f46_fdt_inited) {
			vayu_fp_f46_fdt_init(&ta_f46_fdt);
			ta_f46_fdt_inited = true;
		}
		if (ta_irq_pin == 0) {
			gf->gf_result = -EBUSY;
			return EBUSY;
		}
		vayu_fp_f46_irq_init(&irq_sm, ta_f46_cfg.lift_low_samples,
		    ta_f46_cfg.edge_high_samples, ta_f46_cfg.max_pre_drains, 5u);
		{
			uint64_t lift_dl = ta_now_us() + 400000ULL;
			while (ta_now_us() < lift_dl && irq_sm.state != VAYU_FP_F46_IRQ_ARMED) {
				if (ta_gf_cancel_req != 0) {
					gf->gf_result = -ECANCELED;
					return ECANCELED;
				}
				enum vayu_fp_f46_irq_action act = vayu_fp_f46_irq_sample(&irq_sm, ta_irq_level());
				if (act == VAYU_FP_F46_ACT_DRAIN) {
					uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
					int32_t d_rc = 0;
					(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
					(void)vayu_fp_ta_gf_cancel(NULL);
				} else if (act == VAYU_FP_F46_ACT_FAULT_BACKOFF) {
					if (ta_f46_cfg.fdt_auto_recal) {
						(void)vayu_fp_ta_gf_recal_fdt(NULL);
						vayu_fp_f46_fdt_note_recalibrated(&ta_f46_fdt);
					}
					gf->gf_result = -EAGAIN;
					return EAGAIN;
				}
				delay_for_interval(10, NSEC_PER_MSEC);
			}
			if (irq_sm.state == VAYU_FP_F46_IRQ_ARMED) {
				clean_idle_seen = true;
				vayu_fp_f46_fdt_note_clean_idle(&ta_f46_fdt);
			}
		}
		if (ta_gf_op_id_on) {
			lck_mtx_lock(ta_lock);
			op_id = ++ta_gf_op_id;
			lck_mtx_unlock(ta_lock);
		}
		error = vayu_fp_ta_gf_auth_start(gf->gf_group, op_id, &ta_rc);
		gf->gf_ta_result = ta_rc;
		if (error != 0) {
			gf->gf_result = -error;
			return error;
		}
		deadline = ta_now_us() + (uint64_t)timeout_ms * 1000ull;
		while (ta_now_us() < deadline) {
			if (ta_gf_cancel_req != 0) {
				result = ECANCELED;
				break;
			}
			enum vayu_fp_f46_irq_action act = vayu_fp_f46_irq_sample(&irq_sm, ta_irq_level());
			if (act == VAYU_FP_F46_ACT_NONE) {
				delay_for_interval(TA_IRQ_POLL_US, NSEC_PER_USEC);
				continue;
			}
			if (act == VAYU_FP_F46_ACT_FAULT_BACKOFF) {
				if (ta_f46_cfg.fdt_auto_recal) {
					(void)vayu_fp_ta_gf_recal_fdt(NULL);
					vayu_fp_f46_fdt_note_recalibrated(&ta_f46_fdt);
				}
				result = EAGAIN;
				break;
			}
			if (act == VAYU_FP_F46_ACT_DRAIN) {
				uint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;
				int32_t d_rc = 0;
				(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);
				delay_for_interval(10, NSEC_PER_MSEC);
				continue;
			}
			uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
			error = vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &ta_rc);
			gf->gf_irq = irq_type;
			gf->gf_step = rem;
			gf->gf_ta_result = ta_rc;
			if (error != 0 || irq_type == 0xffffffffu || fid == 0xffffffffu) {
				vayu_fp_f46_irq_require_lift(&irq_sm);
				delay_for_interval(15, NSEC_PER_MSEC);
				continue;
			}
			if ((irq_type & VAYU_FP_F46_GF_IRQ_IMAGE) == 0u) {
				vayu_fp_f46_irq_require_lift(&irq_sm);
				continue;
			}
			if (ta_rc == 0 && vayu_fp_f46_finger_id_valid(fid)) {
				vayu_fp_f46_fdt_note_clean_idle(&ta_f46_fdt);
				gf->gf_finger = fid;
				if (grp != 0) gf->gf_group = grp;
				gf->gf_result = 0;
				(void)vayu_fp_ta_gf_cancel(NULL);
				(void)ta_wait_irq_low(400);
				return 0;
			}
			if (ta_rc == VAYU_FP_F46_GF_ERR_NOT_MATCH) {
				bool accept = vayu_fp_f46_fdt_accept_mismatch(&ta_f46_fdt,
				    ta_now_us(), clean_idle_seen, 0u);
				clean_idle_seen = false;
				if (!accept && ta_f46_cfg.fdt_auto_recal) {
					(void)vayu_fp_ta_gf_recal_fdt(NULL);
					vayu_fp_f46_fdt_note_recalibrated(&ta_f46_fdt);
					result = EAGAIN;
					break;
				}
				(void)vayu_fp_ta_gf_cancel(NULL);
				(void)ta_wait_irq_low(400);
				gf->gf_finger = 0;
				gf->gf_result = -ENOENT;
				return ENOENT;
			}
			(void)vayu_fp_ta_gf_cancel(NULL);
			vayu_fp_f46_irq_require_lift(&irq_sm);
			if (ta_gf_op_id_on) {
				lck_mtx_lock(ta_lock);
				op_id = ++ta_gf_op_id;
				lck_mtx_unlock(ta_lock);
			}
			if (vayu_fp_ta_gf_auth_start(gf->gf_group, op_id, &ta_rc) != 0) break;
		}
		(void)vayu_fp_ta_gf_cancel(NULL);
		gf->gf_result = -result;
		return result;
	}
	if (ta_gf_f15 >= 2u) {
		(void)vayu_fp_ta_gf_cancel(NULL);
		if (ta_irq_pin != 0 && !ta_wait_irq_low(400)) {
			note("auth: the interrupt line is still high 400 ms after a cancel\n");
		}
	}
	if (ta_gf_op_id_on) {
		lck_mtx_lock(ta_lock);
		op_id = ++ta_gf_op_id;
		lck_mtx_unlock(ta_lock);
	}
	error = vayu_fp_ta_gf_auth_start(gf->gf_group, op_id, &ta_rc);
	gf->gf_ta_result = ta_rc;
	if (error != 0) {
		gf->gf_result = -error;
		return error;
	}
	if (ta_irq_pin == 0) {
		note("auth: armed, and no interrupt line to wait on (vayu_fp_irq_tile= or vayu_fp_tile_scan=1 "
		    "gives one): the match is the caller's to read\n");
		gf->gf_result = -EBUSY;
		return EBUSY;
	}
	deadline = ta_now_us() + (uint64_t)timeout_ms * 1000ull;
	for (;;) {
		uint32_t irq_type = 0, op = 0, mode = 0, grp = 0, fid = 0, rem = 0;
		bool allow_high = ta_gf_f15 < 2u;
		uint32_t left_ms;

		if (ta_gf_cancel_req != 0) {
			result = ECANCELED;
			break;
		}
		if (ta_now_us() >= deadline) {
			break;
		}
		left_ms = (uint32_t)((deadline - ta_now_us()) / 1000ull);
		if (left_ms == 0) {
			break;
		}
		if (!ta_wait_irq_rising(left_ms > 1000u ? 1000u : left_ms, allow_high)) {
			continue;
		}
		error = vayu_fp_ta_gf_irq(&irq_type, &op, &mode, &grp, &fid, &rem, &ta_rc);
		gf->gf_irq = irq_type;
		gf->gf_step = rem;
		gf->gf_ta_result = ta_rc;
		if (error == 0 && ta_rc == 0 && (irq_type & TA_GF_IRQ_STEP_DONE) != 0) {
			gf->gf_finger = fid;
			if (grp != 0) {
				gf->gf_group = grp;
			}
			gf->gf_result = 0;
			return 0;
		}
		if (ta_gf_f15 == 0 ||
		    (ta_rc != TA_GF_ERROR_NOT_MATCH &&
		     !(ta_rc == TA_GF_ERROR_1094 && retries_1094 < TA_GF_1094_RETRIES))) {
			result = error != 0 ? error : EIO;
			break;
		}
		if (ta_rc == TA_GF_ERROR_1094) {
			retries_1094++;
		}
		if (ta_gf_f15 >= 2u) {
			(void)ta_wait_irq_low(400);
		}
		if (ta_gf_op_id_on) {
			lck_mtx_lock(ta_lock);
			op_id = ++ta_gf_op_id;
			lck_mtx_unlock(ta_lock);
		}
		error = vayu_fp_ta_gf_auth_start(gf->gf_group, op_id, &ta_rc);
		gf->gf_ta_result = ta_rc;
		if (error != 0) {
			result = error;
			break;
		}
		delay_for_interval(ta_gf_f15 >= 2 ? TA_AUTH_SETTLE_DELAY_US : TA_AUTH_ARM_DELAY_US, NSEC_PER_USEC);
	}
	gf->gf_result = -result;
	return result;
}

static int
ta_ioctl_gf(struct vayu_fp_ta_gf *gf)
{
	int32_t ta_rc = 0;
	int error = 0;

	if (gf == NULL) {
		return EINVAL;
	}
	if (gf->gf_magic != VAYU_FP_TA_MAGIC || gf->gf_version != VAYU_FP_TA_VERSION) {
		note("gf: magic %#x version %u is not this ABI's (%#x, %u)\n", gf->gf_magic, gf->gf_version,
		    VAYU_FP_TA_MAGIC, VAYU_FP_TA_VERSION);
		return EINVAL;
	}
	gf->gf_result = 0;
	gf->gf_ta_result = 0;
	gf->gf_irq = 0;
	gf->gf_step = 0;
	gf->gf_count = 0;
	if (!ta_gf_real_enabled) {
		note("gf: op %u needs vayu_fp_gf_real=1 (the application's own command ABI and its 384 KB "
		    "payload page)\n", gf->gf_op);
		gf->gf_result = -ENOTSUP;
		return ENOTSUP;
	}
	if (ta_app_id == 0) {
		gf->gf_result = -ENOTCONN;
		return ENOTCONN;
	}
	switch (gf->gf_op) {
	case VAYU_FP_TA_GF_DETECT:
		error = ta_gf_run_step(1);
		break;
	case VAYU_FP_TA_GF_INIT:
		error = ta_gf_run_step(2);
		if (error == 0) {
			error = ta_gf_run_step(3);
		}
		break;
	case VAYU_FP_TA_GF_ENUMERATE:
		error = vayu_fp_ta_gf_enumerate(gf->gf_ids, VAYU_FP_TA_MAX_FINGERS, &gf->gf_count, &ta_rc);
		break;
	case VAYU_FP_TA_GF_ENROLL_START:
		error = vayu_fp_ta_gf_enroll_start(gf->gf_group, &ta_rc);
		break;
	case VAYU_FP_TA_GF_IRQ: {
		uint32_t op = 0, mode = 0, grp = 0, rem = 0;

		error = vayu_fp_ta_gf_irq(&gf->gf_irq, &op, &mode, &grp, &gf->gf_finger, &rem, &ta_rc);
		gf->gf_step = rem;
		if (grp != 0) {
			gf->gf_group = grp;
		}
		break;
	}
	case VAYU_FP_TA_GF_ENROLL_FINISH:
		error = vayu_fp_ta_gf_enroll_save(gf->gf_group, gf->gf_finger, gf->gf_auth_id, &ta_rc);
		break;
	case VAYU_FP_TA_GF_AUTH:
		error = ta_gf_auth(gf);
		ta_rc = gf->gf_ta_result;
		break;
	case VAYU_FP_TA_GF_CANCEL:
		ta_gf_cancel_req = 1;
		error = vayu_fp_ta_gf_cancel(&ta_rc);
		break;
	case VAYU_FP_TA_GF_REMOVE:
		error = vayu_fp_ta_gf_remove(gf->gf_group, gf->gf_finger, &ta_rc);
		break;
	default:
		error = EINVAL;
		break;
	}
	gf->gf_ta_result = ta_rc;
	if (error != 0) {
		gf->gf_result = -error;
	}
	ta_last_result = error;
	return error;
}

/* The two commands this file answers outside ta_lock: a GF operation may wait for a finger. */
static int
ta_ioctl_face(u_long command, caddr_t data)
{
	if (command == VAYU_FP_TA_IOC_BIO_INFO) {
		int error = vayu_fp_ta_bio_info((struct vayu_fp_ta_bio_info *)(void *)data);

		ta_last_result = error;
		return error;
	}
	if (command == VAYU_FP_TA_IOC_GF) {
		return ta_ioctl_gf((struct vayu_fp_ta_gf *)(void *)data);
	}
	return ENOTTY;
}
