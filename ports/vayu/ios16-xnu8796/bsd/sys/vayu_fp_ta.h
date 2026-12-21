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

#ifdef KERNEL
#include <stdbool.h>
#include <sys/ioccom.h>
#include <sys/types.h>
#include <sys/vayu_fp.h>                /* the two states the probe publishes (VAYU_FP_TA_IMAGE_*) */

#define VAYU_FP_TA_NAME_MAX     64
#define VAYU_FP_TA_REPORT_MAX   4096    /* the loader's own lines, kept for the diagnostic probe */
#define VAYU_FP_TA_MAX_DATA     4000            /* each way: two of these and the header fit 8191 bytes */
#define VAYU_FP_TA_GROUP        'T'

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
	char     ts_note[VAYU_FP_DIAG_NOTE];
	uint32_t ts_scm;                /* 0/1: vayu_fp_ta_scm, the QSEECOM calls are allowed */
	uint32_t ts_region;             /* 0/1: vayu_fp_ta_region, the qseecom region may be written */
};

void vayu_fp_ta_init(uint32_t level);   /* level: vayu_fp_real, 1 = no TrustZone work, 2 and above = it */
void vayu_fp_ta_quiesce(void);          /* the loader's way back: no further call into TrustZone */
int vayu_fp_ta_ioctl(u_long command, caddr_t data);
size_t vayu_fp_ta_report(char *text, size_t size);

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
/* F45-01: clean-air FDT recalibration helper */
int vayu_fp_ta_gf_recal_fdt(int32_t *ta_rc_out);
#endif /* KERNEL */

#endif /* _SYS_VAYU_FP_TA_H_ */
