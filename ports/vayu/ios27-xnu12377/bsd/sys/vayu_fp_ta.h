/*
 * vayu fingerprint, the TrustZone half: the control surface between the scanner's device
 * (bsd/dev/vayu_fp.c, /dev/vayu-fp) and the signed Goodix application "gfvayu" that runs in the
 * secure world (bsd/dev/vayu_fp_ta.c).
 *
 * The kernel does here what libQSEECom does on Android: read the application's ELF/MDT image
 * (/fw/gfvayu.mdt and gfvayu.b00..b07), look the application up in QSEEOS and hand the client's
 * requests to it; with vayu_fp_ta_load=1 the image may also be placed in the memory TrustZone shares
 * with us (the qseecom region).  Every one of those steps is its own permission, all default 0:
 * vayu_fp_ta_scm=1 for the QSEECOM calls, vayu_fp_ta_load=1 for the image, vayu_fp_ta_region=1 for
 * the qseecom region itself.  See bsd/dev/vayu_fp_ta.c for what each one covers and why.
 *
 * The name, the request, the answer and the register spill of APP_SEND live in pages of our own
 * (kalloc_data + MEM_PROT_ASSIGN), not in the qseecom region: a lookup and a command need a buffer
 * TrustZone may read, not a buffer in that particular window.
 *
 * The commands are _IOR()/_IOWR()-encoded, unlike /dev/vayu-sms's plain numbers: ioctl() copies the
 * argument only when the command carries its length (bsd/kern/sys_generic.c:875-891), and a plain
 * number hands the driver a 128-byte stack buffer instead (STK_PARAMS, :853).  One argument may be
 * 8191 bytes at most (IOCPARM_MASK, sys/ioccom.h:74), which is what bounds the request and the
 * answer below.  A tool built without these headers encodes the same values: _IOR is
 * 0x40000000 | sizeof(struct) << 16 | 'T' << 8 | command, and _IOWR sets 0xc0000000 instead.
 */
#ifndef _SYS_VAYU_FP_TA_H_
#define _SYS_VAYU_FP_TA_H_

#ifdef __cplusplus
extern "C" {
#endif

#ifdef KERNEL
#include <stdbool.h>
#include <sys/ioccom.h>
#include <sys/types.h>
#include <sys/vayu_fp.h>                /* bsd/dev/vayu_fp.c's device and its records */

/*
 * The four states the loader publishes, as the 8796 line's bsd/sys/vayu_fp.h names them
 * (VAYU_FP_TA_IMAGE_*).  This tree's vayu_fp.h calls the same four VAYU_FP_TA_ST_*; the names below
 * are the ones this ABI and its log use, and they are defined here because the header that carried
 * them on the 8796 line is not this tree's.
 */
#ifndef VAYU_FP_TA_IMAGE_NONE
#define VAYU_FP_TA_IMAGE_NONE   0u
#endif
#ifndef VAYU_FP_TA_IMAGE_READ
#define VAYU_FP_TA_IMAGE_READ   1u
#endif
#ifndef VAYU_FP_TA_IMAGE_PLACED
#define VAYU_FP_TA_IMAGE_PLACED 2u
#endif
#ifndef VAYU_FP_TA_IMAGE_FAILED
#define VAYU_FP_TA_IMAGE_FAILED 3u
#endif

#define VAYU_FP_TA_NAME_MAX     64
#define VAYU_FP_TA_REPORT_MAX   4096    /* the loader's own lines, kept for the diagnostic probe */
#define VAYU_FP_TA_MAX_DATA     4000            /* each way: two of these and the header fit 8191 bytes */
#define VAYU_FP_TA_NOTE_MAX     192     /* one line of the loader's log, as a probe reports it */
#define VAYU_FP_TA_GROUP        'T'
#define VAYU_FP_TA_MAGIC        0x46505441u     /* "FPTA": the records below start with it */
#define VAYU_FP_TA_VERSION      1u

struct vayu_fp_ta_probe {
	int32_t  status;                /* 0, or the errno of the step that failed */
	uint32_t convention;            /* 1: the 64-bit SCM calls answer, 0: the 32-bit ones do */
	uint32_t available;             /* 1: TrustZone says the QSEECOM app manager answers */
	uint32_t version;               /* QSEEOS's version word, queried as Linux does (feature 10) */
};

struct vayu_fp_ta_mdt {
	int32_t  status;                /* 0, or the errno of the step that failed */
	uint32_t segments;              /* loadable segments in the header */
	uint32_t elf_class;             /* 1: ELF32, 2: ELF64 */
	uint32_t relocatable;           /* 1: a segment is marked relocatable (bit 27 of p_flags) */
	uint64_t header_bytes;          /* the .mdt as it was read */
	uint64_t files_bytes;           /* the .bNN sections together */
	uint64_t image_bytes;           /* page-aligned footprint, from the image's lowest address */
	uint64_t placed_phys;           /* 0 until the image is in the shared memory, then its address */
};

struct vayu_fp_ta_lookup {
	int32_t  status;                /* 0, or the errno of the step that failed */
	uint32_t app_id;                /* QSEEOS's id for the application: what a request takes */
	char     name[VAYU_FP_TA_NAME_MAX];
};

struct vayu_fp_ta_send {
	int32_t  status;                /* 0, or the errno of the step that failed */
	uint32_t request_length;        /* in: bytes of request[] to hand to the application */
	uint32_t response_capacity;     /* in: bytes of response[] the application may fill */
	uint32_t response_length;       /* out: response_capacity (the whole buffer came back) */
	uint8_t  request[VAYU_FP_TA_MAX_DATA];
	uint8_t  response[VAYU_FP_TA_MAX_DATA];
};

#define VAYU_FP_TA_IOC_PROBE    _IOR(VAYU_FP_TA_GROUP, 1, struct vayu_fp_ta_probe)
#define VAYU_FP_TA_IOC_MDT      _IOR(VAYU_FP_TA_GROUP, 2, struct vayu_fp_ta_mdt)
#define VAYU_FP_TA_IOC_LOAD     _IOR(VAYU_FP_TA_GROUP, 3, struct vayu_fp_ta_mdt)
#define VAYU_FP_TA_IOC_LOOKUP   _IOR(VAYU_FP_TA_GROUP, 4, struct vayu_fp_ta_lookup)
#define VAYU_FP_TA_IOC_SEND     _IOWR(VAYU_FP_TA_GROUP, 5, struct vayu_fp_ta_send)
#define VAYU_FP_TA_IOC_RELEASE  _IOR(VAYU_FP_TA_GROUP, 6, uint32_t)   /* the id that was released, 0: none */

/*
 * What the loader knows now, and how far it got: the image's headers, where it was placed, the id
 * QSEEOS gave the application, and the last line of the loader's own log. Kept in one structure so
 * that bsd/dev/vayu_fp.c's probe (VAYU_FP_IOC_DIAG) publishes it without reading anything itself.
 */
struct vayu_fp_ta_state {
	int32_t  ts_result;             /* 0, or the errno of the step that failed */
	uint32_t ts_level;              /* vayu_fp_real, as it was given */
	uint32_t ts_load;               /* 0/1: vayu_fp_ta_load, the boot-arg that allows the write */
	uint32_t ts_image;              /* VAYU_FP_TA_IMAGE_* */
	uint32_t ts_segments;
	uint32_t ts_elf_class;
	uint32_t ts_app_id;
	uint32_t ts_ready;              /* 0/1: the application's id is known */
	uint32_t ts_version;            /* QSEEOS's version word, 0 until it answered */
	uint64_t ts_header_bytes;
	uint64_t ts_files_bytes;
	uint64_t ts_image_bytes;
	uint64_t ts_placed_phys;
	char     ts_note[VAYU_FP_TA_NOTE_MAX];
	uint32_t ts_scm;                /* 0/1: vayu_fp_ta_scm, the QSEECOM calls are allowed */
	uint32_t ts_region;             /* 0/1: vayu_fp_ta_region, the qseecom region may be written */
};

/* ---- the biometrics face: what BiometricKit's daemon and the IOKit client ask of the sensor ---- */

/*
 * The record VAYU_FP_TA_IOC_BIO_INFO answers with: origin, readiness and the capability bits, then
 * what the sensor and the application are.  The flags are the 8796 line's (VAYU_FP_F_* in its
 * bsd/sys/vayu_fp.h), bit for bit: 1 = the interrupt line has been sampled, 2 = the trustlet is
 * reachable, 4 = its own capture step can run, and the head bits say what the sensor answered.
 */
#define VAYU_FP_TA_F_TA         (1u << 0)       /* the application's id is known: a command can go out */
#define VAYU_FP_TA_F_CAPTURE    (1u << 1)       /* the enrolment step the trustlet captures with is known */
#define VAYU_FP_TA_F_READY      (1u << 2)
#define VAYU_FP_TA_F_DETECT     (1u << 3)
#define VAYU_FP_TA_F_SECURE     (1u << 4)

#define VAYU_FP_TA_MAX_FINGERS  10u

struct vayu_fp_ta_bio_info {
	uint32_t bi_magic;              /* in: VAYU_FP_TA_MAGIC; out: the same */
	uint32_t bi_version;            /* in: VAYU_FP_TA_VERSION; out: the same */
	uint32_t bi_level;              /* vayu_fp_real */
	uint32_t bi_ready;              /* 1: the sensor may be asked (SE configured, or the trustlet there) */
	uint32_t bi_flags;              /* VAYU_FP_TA_F_* */
	uint32_t bi_enrolled;
	uint32_t bi_max_fingers;
	uint32_t bi_chip_id;            /* the sensor's own id word, 0: not read */
	uint32_t bi_ta_version;         /* QSEEOS's version word */
	uint32_t bi_segments;           /* the application's image, as the loader read it */
	uint32_t bi_image_bytes;
	uint32_t bi_calls;              /* commands the application has answered this boot */
	uint64_t bi_placed_phys;        /* where the image went, 0: nowhere */
	char     bi_detail[96];
};

/*
 * One Goodix GF_CMD over the application's own ABI (bsd/dev/vayu_fp_ta.c's vayu_fp_ta_gf_cmd()):
 * the caller names the operation, the group and the finger, and this file builds the record, the
 * payload page and the status words.  gf_result is 0 or a negative errno of this side; gf_ta_result
 * is the application's own status word, and a nonzero one is never turned into success.
 */
#define VAYU_FP_TA_GF_DETECT        1u  /* GF_CMD_DETECT_SENSOR 1000, 576 B */
#define VAYU_FP_TA_GF_INIT          2u  /* GF_CMD_INIT 1001 (384 B) then GF_CMD_INIT_FINISHED 1005 (192 B) */
#define VAYU_FP_TA_GF_ENUMERATE     3u  /* GF_CMD_ENUMERATE 1015: the finger ids the trustlet holds */
#define VAYU_FP_TA_GF_ENROLL_START  4u  /* GF_CMD_PRE_ENROLL 1006 + GF_CMD_ENROLL 1007 */
#define VAYU_FP_TA_GF_IRQ           5u  /* GF_CMD_IRQ 1016: one step of the trustlet's state machine */
#define VAYU_FP_TA_GF_ENROLL_FINISH 6u  /* GF_CMD_SAVE 1012 + GF_CMD_POST_ENROLL 1008 + GET_AUTH_ID 1011 */
#define VAYU_FP_TA_GF_AUTH          7u  /* GF_CMD_AUTHENTICATE 1010, then the IRQ steps while a finger waits */
#define VAYU_FP_TA_GF_CANCEL        8u  /* GF_CMD_CANCEL 1009 */
#define VAYU_FP_TA_GF_REMOVE        9u  /* GF_CMD_REMOVE 1013 */

struct vayu_fp_ta_gf {
	uint32_t gf_magic;              /* in: VAYU_FP_TA_MAGIC */
	uint32_t gf_version;            /* in: VAYU_FP_TA_VERSION */
	uint32_t gf_op;                 /* in: VAYU_FP_TA_GF_* */
	uint32_t gf_group;
	uint32_t gf_finger;
	uint32_t gf_timeout_ms;         /* in: how long the AUTH waits for a finger (0: 5000) */
	uint32_t gf_irq;                /* out: the trustlet's irq word, bit 7: its step completed */
	uint32_t gf_step;               /* out: the GF_IRQ_STEP_* the trustlet asks for next */
	uint32_t gf_count;              /* out: ids / fingers / samples, as the operation defines */
	int32_t  gf_ta_result;          /* out: the application's own status word */
	int32_t  gf_result;             /* out: 0, or a negative errno of this side */
	uint32_t gf_ids[VAYU_FP_TA_MAX_FINGERS];        /* out: ENUMERATE's finger ids (gf_ta_enumerate's r1) */
	uint8_t  gf_auth_id[8];         /* out: ENROLL_FINISH's auth id (GET_AUTH_ID 1011) */
};

#define VAYU_FP_TA_IOC_BIO_INFO _IOR(VAYU_FP_TA_GROUP, 7, struct vayu_fp_ta_bio_info)
#define VAYU_FP_TA_IOC_GF       _IOWR(VAYU_FP_TA_GROUP, 8, struct vayu_fp_ta_gf)

/* The sizes hold: the ioctl's length word is these, and userland encodes the same numbers. */
#if !defined(__cplusplus)
_Static_assert(sizeof(struct vayu_fp_ta_bio_info) == 152, "VAYU_FP_TA_IOC_BIO_INFO's record");
_Static_assert(sizeof(struct vayu_fp_ta_gf) == 92, "VAYU_FP_TA_IOC_GF's argument");
#endif

void vayu_fp_ta_init(uint32_t level);   /* level: vayu_fp_real, 1 = no TrustZone work, 2 and above = it */
void vayu_fp_ta_quiesce(void);          /* the loader's way back: no further call into TrustZone */
int vayu_fp_ta_ioctl(u_long command, caddr_t data);
size_t vayu_fp_ta_report(char *text, size_t size);
/* The trustlet's half of VAYU_FP_TA_IOC_BIO_INFO's record; bsd/dev/vayu_fp.c fills the sensor's. */
int vayu_fp_ta_bio_info(struct vayu_fp_ta_bio_info *info);

/*
 * The two permissions above, for bsd/dev/vayu_fp.c: the driver asks before it allocates anything or
 * takes the command lock, so a boot that did not give them costs one comparison and nothing else.
 */
bool vayu_fp_ta_scm_allowed(void);      /* vayu_fp_ta_scm=1: a QSEECOM call may be made */
bool vayu_fp_ta_region_allowed(void);   /* vayu_fp_ta_region=1: the qseecom region may be written */

/* What the loader knows now: no file is read and no call into TrustZone is made. */
void vayu_fp_ta_state_get(struct vayu_fp_ta_state *state);

/* Read the application's bundle and, with vayu_fp_ta_load=1, write it into the qseecom region and
 * look it up in QSEEOS. Every step is the loader's own (ta_ioctl_mdt/ta_ioctl_lookup below in
 * bsd/dev/vayu_fp_ta.c); the errno of the first that failed is in state->ts_result. */
int vayu_fp_ta_stage(struct vayu_fp_ta_state *state);
int vayu_fp_ta_gf_cmd(uint32_t operation_id, uint32_t cmd_id, void *payload, uint32_t payload_len, int32_t *ta_result_out);
bool vayu_fp_ta_gf_real_enabled(void);
bool vayu_fp_ta_gf_sensor_ready(void);
int vayu_fp_ta_gf_irq(uint32_t *irq_type_out, uint32_t *op_out, uint32_t *mode_out,
    uint32_t *group_out, uint32_t *finger_out, uint32_t *samples_rem_out, int32_t *ta_rc_out);
int vayu_fp_ta_gf_enumerate(uint32_t *ids_out, uint32_t max_ids, uint32_t *count_out, int32_t *ta_rc_out);
int vayu_fp_ta_gf_enroll_start(uint32_t group_id, int32_t *ta_rc_out);
int vayu_fp_ta_gf_enroll_save(uint32_t group_id, uint32_t finger_id, uint8_t auth_id_out[8], int32_t *ta_rc_out);
int vayu_fp_ta_gf_auth_start(uint32_t group_id, uint64_t operation_id, int32_t *ta_rc_out);
int vayu_fp_ta_gf_cancel(int32_t *ta_rc_out);
int vayu_fp_ta_gf_remove(uint32_t group_id, uint32_t finger_id, int32_t *ta_rc_out);
/* F46-03: clean-air FDT recalibration helper */
int vayu_fp_ta_gf_recal_fdt(int32_t *ta_rc_out);

/*
 * ---- the face this tree's own callers already speak --------------------------------------------
 *
 * bsd/dev/vayu_fp.c's VAYU_FP_IOC_QSEE and iokit/Kernel/arm/MiniAppleBiometric.cpp were written
 * against a channel that answers one dispatch code at a time (the 8796 line's shape), so the ported
 * loader keeps that shape as a thin layer over the same pages and the same APP_SEND: a request of a
 * 16-byte header and a payload, an answer of a 16-byte header and a payload, one call.  Nothing here
 * is a second protocol: the same ta_send() carries it.
 */
struct vayu_fp_ta_status {
	uint32_t ts_ready;              /* 1: the app's id is known and a command can be sent */
	uint32_t ts_app;                /* QSEEOS's id for the application; 0: not looked up */
	uint32_t ts_version;            /* QSEECOM's version word; 0: it did not answer */
	uint32_t ts_calls;              /* app-send calls made this boot */
	uint32_t ts_convention;         /* 64 or 32: which SMC convention the interface answered in */
	int32_t  ts_result;             /* the last step's result (0, or an errno / the SMC's own) */
};

#if !defined(__cplusplus)
_Static_assert(sizeof(struct vayu_fp_ta_status) == 24, "the status bsd/dev/vayu_fp.c and the IOKit client read");
#endif

bool vayu_fp_ta_ready(void);
void vayu_fp_ta_status_get(struct vayu_fp_ta_status *out);
int vayu_fp_ta_send(uint32_t code, const void *payload, uint32_t length, void *answer, uint32_t capacity,
    uint32_t *answer_length, uint32_t *status);
uint32_t vayu_fp_ta_code(void);                 /* vayu_fp_qsee_code= */
uint32_t vayu_fp_ta_capture_code(void);        /* vayu_fp_qsee_cap= */
/*
 * The interrupt line's register window (bsd/dev/vayu_fp.c's fp_irq_pin): the pinned GPIO's io
 * register, so that the AUTH's wait for a touch and the settle between two of them poll the same pin
 * the sensor raises. 0 (the default, and what a boot without vayu_fp_irq_tile has) means no wait:
 * VAYU_FP_TA_GF_AUTH then arms the application and returns EBUSY rather than guessing an edge.
 */
void vayu_fp_ta_irq_pin(vm_offset_t pin);
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* _SYS_VAYU_FP_TA_H_ */
