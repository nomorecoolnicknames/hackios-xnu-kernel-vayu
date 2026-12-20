/*
 * The side fingerprint scanner of the POCO X3 Pro (vayu, SM8150-AC): a Goodix sensor in the
 * power button behind Qualcomm's secure world, /dev/vayu-fp (bsd/dev/vayu_fp.c).
 *
 * Two halves meet in this header, and both of them are the real thing:
 *
 *   the sensor's own bus  spi@88c000 = qupv3_se3_spi (QUP wrapper 0, SE registers at physical
 *                         0x88c000, wrapper qcom,qupv3_0_geni_se@8c0000). It is the only
 *                         enabled SPI bus of vayu's device tree with no REE device on it (spi@884000
 *                         is the IR blaster, spi@c80000 the touch panel). The sensor's control
 *                         pins are goodix,gpio-reset = TLMM 37 and goodix,gpio-irq = TLMM 120
 *                         (the Goodix study of this sensor, the electrical part).
 *   the trusted app        gfvayu.mdt/.b00-.b07 in the firmware partition, called by
 *                         libgf_ca.so through QSEECom_start_app/QSEECom_send_cmd. The TA owns the
 *                         sensor: it is the TA that runs qsee_spi_open1/qsee_spi_write/
 *                         qsee_spi_full_duplex (the same study's QSEE section), so the
 *                         register-level work below is diagnostic and the real work happens as
 *                         commands to that TA.
 *
 * read() returns one event per call (struct vayu_fp_event), blocking until there is one unless
 * O_NONBLOCK is set (then EAGAIN); select()/poll() report readable when one is queued. The events
 * are the interrupt line's edges (sampled, see vayu_fp.c: this kernel has no route for the TLMM
 * line) and the outcomes of the TA commands.
 *
 * The TA command set is the one gfvayu.b02 carries, by its own names: gf_ta_get_user_id,
 * gf_ta_pre_enroll, gf_ta_enroll, gf_ta_post_enroll, gf_ta_authenticate, gf_ta_cancel (and
 * gf_ta_cancel_operation), gf_ta_get_id_list, gf_ta_get_authenticator_version, ... and the chip
 * series' gf_ta_test_* entry points (the strings gfvayu.b02 carries). Every command here has the
 * request and response payload the TA validates: one shared buffer, a 16-byte header and then the
 * payload (struct vayu_fp_ta_hdr, "cmd_id=%s, cmd_id_code=%u" in the TA's own log). What this header
 * does NOT carry -- and never guesses -- are the TA's numeric dispatch codes: they are in no source
 * this tree holds, and the study that looked for them says so in as many words. A caller therefore
 * passes the code in the request, or installs it once with VAYU_FP_IOC_TA_MAP (or the boot-arg
 * vayu_fp_ta_codes=...). The driver logs every code it sends and refuses to send an unset one.
 *
 * Nothing here is on by default: without boot-arg vayu_fp_real=N (see vayu_fp.c's header) the
 * driver does nothing at all, the node does not exist, no pin, SE, PMIC or flash register is
 * written.
 */
#ifndef _SYS_VAYU_FP_H_
#define _SYS_VAYU_FP_H_

#include <stdint.h>

#define VAYU_FP_DEVICE          "/dev/vayu-fp"
#define VAYU_FP_ABI             1

/* ---- what read() hands out ------------------------------------------------------------------- */

/* fe_kind */
#define VAYU_FP_EV_NONE         0
#define VAYU_FP_EV_IRQ          1       /* the interrupt line moved: fe_irq says which class */
#define VAYU_FP_EV_ENROLL       2       /* an interim enrol step: fe_value is the progress, 0-100 */
#define VAYU_FP_EV_ENROLL_DONE  3       /* fe_finger is the template that was made */
#define VAYU_FP_EV_AUTH         4       /* fe_code 0: matched, 1: not this finger; fe_finger names it */
#define VAYU_FP_EV_CANCEL       5       /* the command in flight was cancelled, as asked */
#define VAYU_FP_EV_ERROR        6       /* fe_code is the errno that stopped the work */

/* fe_irq: the classes gfvayu's gf_hw_get_irq_type() knows, from its own log strings
 * ("[gf_milan] FDT_UP ...", "FDT_UP update up base", "receive reset irq", ...). The driver can only
 * say IRQ_UNKNOWN until the TA is asked (that classification lives in the TA); an edge on the line
 * is still reported, with the level it settled at. */
#define VAYU_FP_IRQ_NONE        0
#define VAYU_FP_IRQ_FDT_DOWN    1
#define VAYU_FP_IRQ_FDT_UP      2
#define VAYU_FP_IRQ_IMAGE       3
#define VAYU_FP_IRQ_NAV         4
#define VAYU_FP_IRQ_ESD         5
#define VAYU_FP_IRQ_RESET       6
#define VAYU_FP_IRQ_UNKNOWN     7

struct vayu_fp_event {
	uint64_t fe_time_us;            /* mach_absolute_time, microseconds */
	uint64_t fe_seq;                /* 1, 2, 3, ... for this run of the driver */
	uint32_t fe_kind;               /* VAYU_FP_EV_* */
	uint32_t fe_irq;                /* VAYU_FP_IRQ_*, for VAYU_FP_EV_IRQ */
	uint32_t fe_code;               /* 0 = the work ran; else the errno/TA status that stopped it */
	uint32_t fe_value;              /* progress percent, frame count, or the line's level */
	uint32_t fe_group;
	uint32_t fe_finger;
};                                      /* 40 bytes */

/* ---- what the sensor is ---------------------------------------------------------------------- */

/* fc_chip_type: the three the TA names in its own log ("current chip_type is GF_CHIP_5658ZN1",
 * "... GF_CHIP_5658ZN2", "... GF_CHIP_3658DN3", gf_milan_chip_init). The numeric chip ids behind
 * them are not in any source here, so the type is either declared with vayu_fp_chip_type=N or
 * answered by the TA (gf_ta_get_device_info); the raw four bytes read at register 0x0000 are
 * always reported as they came. */
#define VAYU_FP_CHIP_UNKNOWN    0
#define VAYU_FP_CHIP_5658ZN1    1
#define VAYU_FP_CHIP_5658ZN2    2
#define VAYU_FP_CHIP_3658DN3    3

/* fc_cover: the OTP's cover, as the TA says it ("current otp version is hv cover" / "is coating"). */
#define VAYU_FP_COVER_UNKNOWN   0
#define VAYU_FP_COVER_COATING   1
#define VAYU_FP_COVER_HV        2

/* fc_flags: the chip's own state, VAYU_FP_CF_*. The biometric half's VAYU_FP_F_* below is
 * another set -- what the scanner can do, in struct vayu_fp_info -- and its numbers are the
 * ones iokit/Kernel/MiniAppleBiometric.cpp was built against. */
#define VAYU_FP_CF_SE_READY      0x0001  /* the SE is mapped, in SPI mode, configured */
#define VAYU_FP_CF_PROBED        0x0002  /* register 0x0000 was read over the SE */
#define VAYU_FP_CF_OTP           0x0004  /* an OTP window was read and checked */
#define VAYU_FP_CF_TA            0x0008  /* the shared buffer is TrustZone's and the app was looked up */
#define VAYU_FP_CF_RST_PIN       0x0010  /* the reset pin's tile is known (vayu_fp_rst_tile) */
#define VAYU_FP_CF_IRQ_PIN       0x0020  /* the interrupt pin's tile is known (vayu_fp_irq_tile) */
#define VAYU_FP_CF_IRQ_SAMPLED   0x0040  /* the interrupt line is being sampled */

#define VAYU_FP_OTP_MAX         64
#define VAYU_FP_DATA_MAX        1024
#define VAYU_FP_TEXT_MAX        64
#define VAYU_FP_MAX_FINGERS     32
#define VAYU_FP_TOKEN_MAX       128

struct vayu_fp_chip {
	uint32_t fc_chip_id;            /* the four bytes at 0x0000, first byte in bits 31:24 */
	uint32_t fc_chip_type;          /* VAYU_FP_CHIP_* */
	uint32_t fc_cover;              /* VAYU_FP_COVER_* */
	uint32_t fc_otp_len;            /* 0: no OTP window was read (vayu_fp_otp_addr) */
	uint32_t fc_otp_crc;            /* the 16-bit check the block ends with */
	uint32_t fc_otp_crc_ok;         /* 0/1: the check's verdict */
	uint32_t fc_product_id;
	uint32_t fc_vendor_id;
	uint32_t fc_otp_version;
	uint32_t fc_default_dac[4];     /* otp_info.default_dac[4] of the TA's own log */
	uint32_t fc_image_fifo_hz;      /* milan_get_fifo_spi_rates' two rates */
	uint32_t fc_nav_fifo_hz;
	uint32_t fc_spi_hz;             /* the SE's divider: what it is now */
	uint32_t fc_rows, fc_cols;
	uint32_t fc_se_status;          /* SE_GENI_STATUS */
	uint32_t fc_fw_revision;        /* GENI_FW_REVISION_RO: protocol in [15:8], version in [7:0] */
	uint32_t fc_wrapper_rev;        /* the QUP wrapper's QUPV3_HW_VER */
	uint32_t fc_flags;              /* VAYU_FP_F_* */
	uint8_t fc_otp[VAYU_FP_OTP_MAX];
};

/* ---- the TA command set ---------------------------------------------------------------------- */

/* One command in the shared buffer:
 *
 *   +--------------------------+-----------------------------------------+
 *   | struct vayu_fp_ta_hdr(16)| payload (th_length bytes, the q_/p_ struct) |
 *   +--------------------------+-----------------------------------------+
 *
 * Request and response are separate buffers (VAYU_FP_TA_BUF each): the TA reads the first and
 * writes the second, exactly as QSEECom_send_cmd() does with a request and a response buffer.
 * th_status is the TA's answer for the command: 0 means it ran (gf_ta's own contract, its log's
 * "exit. err=%s, errno=%d" lines); anything else is the status it returned, never a success.
 */
struct vayu_fp_ta_hdr {
	uint32_t th_cmd;                /* one of VAYU_FP_TA_* below */
	uint32_t th_code;               /* the TA's dispatch number for it (never invented: see below) */
	uint32_t th_status;             /* response: 0 = the command ran */
	uint32_t th_length;             /* payload bytes after this header */
};

/*
 * The entry points of gfvayu.b02, in the order its own string table lists them
 * (the strings gfvayu.b02 carries). The names are the TA's; the payload structs follow the fields it
 * logs and validates (group_id, finger_id, the token, the OTP's fields, the nav result).
 */
enum vayu_fp_ta_op {
	VAYU_FP_TA_GET_USER_ID = 0,
	VAYU_FP_TA_PRE_ENROLL,
	VAYU_FP_TA_ENROLL,
	VAYU_FP_TA_POST_ENROLL,
	VAYU_FP_TA_AUTHENTICATE,
	VAYU_FP_TA_CANCEL,
	VAYU_FP_TA_CANCEL_OPERATION,
	VAYU_FP_TA_GET_AUTH_ID,
	VAYU_FP_TA_GET_LAST_IDENTIFY_ID,
	VAYU_FP_TA_GET_ID_LIST,
	VAYU_FP_TA_GET_AUTHENTICATOR_VERSION,
	VAYU_FP_TA_SAVE,
	VAYU_FP_TA_REMOVE,
	VAYU_FP_TA_SET_ACTIVE_GROUP,
	VAYU_FP_TA_ENUMERATE,
	VAYU_FP_TA_SET_HMAC_KEY,
	VAYU_FP_TA_GET_HMAC_KEY,
	VAYU_FP_TA_GENERATE_64BIT_RAND,
	VAYU_FP_TA_DETECT_SENSOR,
	VAYU_FP_TA_INIT_FINISHED,
	VAYU_FP_TA_AUTHENTICATE_FIDO,
	VAYU_FP_TA_SYNC_FINGER_LIST,
	VAYU_FP_TA_FIND_SLOT,
	VAYU_FP_TA_SWITCH_FP_USER,
	VAYU_FP_TA_LOAD_FINGER,
	VAYU_FP_TA_SAVE_AUTH_TOKEN,
	VAYU_FP_TA_LOAD_AUTH_TOKEN,
	VAYU_FP_TA_UPDATE_STITCH,
	VAYU_FP_TA_SET_SAFE_CLASS,
	VAYU_FP_TA_NAVIGATE,
	VAYU_FP_TA_NAV_COMPLETE,
	VAYU_FP_TA_NAV_STOP,
	VAYU_FP_TA_DETECT_NAV_EVENT,
	VAYU_FP_TA_SCREEN_ON,
	VAYU_FP_TA_SCREEN_OFF,
	VAYU_FP_TA_LOCKOUT,
	VAYU_FP_TA_PAUSE_ENROLL,
	VAYU_FP_TA_CANCEL_SWIPE_ENROLL,
	VAYU_FP_TA_ENABLE_FP_MODULE,
	VAYU_FP_TA_ENABLE_FF_FEATURE,
	VAYU_FP_TA_CAMERA_CAPTURE,
	VAYU_FP_TA_GET_DEVICE_INFO,
	VAYU_FP_TA_AUTHENTICATE_FINISH,
	VAYU_FP_TA_TEST_PRE_GET_VERSION,
	VAYU_FP_TA_TEST_GET_VERSION,
	VAYU_FP_TA_TEST_SPI,
	VAYU_FP_TA_TEST_SPI_RW,
	VAYU_FP_TA_TEST_SPI_TRANSFER,
	VAYU_FP_TA_TEST_SPI_PERFORMANCE,
	VAYU_FP_TA_TEST_INTERRUPT_PIN,
	VAYU_FP_TA_TEST_RESET_PIN1,
	VAYU_FP_TA_TEST_RESET_PIN2,
	VAYU_FP_TA_TEST_POLLING_IMAGE,
	VAYU_FP_TA_TEST_SENSOR_VALIDITY,
	VAYU_FP_TA_TEST_BAD_POINT,
	VAYU_FP_TA_TEST_PIXEL_OPEN_STEP1,
	VAYU_FP_TA_TEST_PIXEL_OPEN_FINISH,
	VAYU_FP_TA_TEST_DRIVER_CMD,
	VAYU_FP_TA_TEST_SET_CONFIG,
	VAYU_FP_TA_TEST_REAL_TIME_DATA,
	VAYU_FP_TA_TEST_BMP_DATA,
	VAYU_FP_TA_TEST_DATA_NOISE,
	VAYU_FP_TA_TEST_DATA_NOISE_BASE,
	VAYU_FP_TA_TEST_PIXEL_OPEN,
	VAYU_FP_TA_TEST_MEMORY_CHECK,
	VAYU_FP_TA_TEST_UNTRUSTED_ENROLL,
	VAYU_FP_TA_TEST_UNTRUSTED_AUTHENTICATE,
	VAYU_FP_TA_TEST_UNTRUSTED_REMOVE,
	VAYU_FP_TA_TEST_UNTRUSTED_PAUSE_ENROLL,
	VAYU_FP_TA_TEST_PRIOR_CANCEL,
	VAYU_FP_TA_TEST_CANCEL,
	VAYU_FP_TA_TEST_FRR_FAR_INIT,
	VAYU_FP_TA_TEST_FRR_FAR_PREPROCESS_INIT,
	VAYU_FP_TA_TEST_FRR_FAR_LOAD_GROUP_FINGER,
	VAYU_FP_TA_TEST_FRR_FAR_RECORD_CALIBRATION,
	VAYU_FP_TA_TEST_FRR_FAR_RECORD_ENROLL,
	VAYU_FP_TA_TEST_FRR_FAR_RECORD_AUTHENTICATE,
	VAYU_FP_TA_TEST_FRR_FAR_RECORD_AUTHENTICATE_FINISH,
	VAYU_FP_TA_TEST_FRR_FAR_PLAY_CALIBRATION,
	VAYU_FP_TA_TEST_FRR_FAR_PLAY_ENROLL,
	VAYU_FP_TA_TEST_FRR_FAR_PLAY_AUTHENTICATE,
	VAYU_FP_TA_TEST_FRR_FAR_ENROLL_FINISH,
	VAYU_FP_TA_TEST_FRR_FAR_SAVE,
	VAYU_FP_TA_TEST_FRR_FAR_SAVE_GROUP_FINGER,
	VAYU_FP_TA_TEST_FRR_FAR_REMOVE,
	VAYU_FP_TA_TEST_FRR_FAR_CANCEL,
	VAYU_FP_TA_COUNT
};

/* Requests. One per shape the TA distinguishes; a command with no payload sends the header alone. */

struct vayu_fp_q_group {                /* SET_ACTIVE_GROUP is the one with a path, see q_active */
	uint32_t qg_group;
};

struct vayu_fp_q_slot {                 /* SAVE, REMOVE, LOAD_FINGER, SAVE/LOAD_AUTH_TOKEN */
	uint32_t qs_group;
	uint32_t qs_finger;
	uint32_t qs_flags;
	uint32_t qs_reserved;
};

struct vayu_fp_q_enroll {
	uint32_t qe_group;
	uint32_t qe_finger;             /* 0: the TA picks a free slot */
	uint32_t qe_flags;
	uint32_t qe_reserved;
};

struct vayu_fp_q_auth {
	uint32_t qa_group;
	uint32_t qa_operation;
	uint32_t qa_reserved[2];
};

struct vayu_fp_q_id_list {
	uint32_t qi_group;
	uint32_t qi_max;                /* at most VAYU_FP_MAX_FINGERS */
};

struct vayu_fp_q_key {
	uint8_t qk_key[32];             /* gf_ta_set_hmac_key's key */
};

struct vayu_fp_q_active {
	uint32_t qt_group;
	uint32_t qt_path_len;
	char qt_path[VAYU_FP_TEXT_MAX];
};

struct vayu_fp_q_nav {
	uint32_t qv_mode;               /* gf_ta_navigate's mode */
	uint32_t qv_code;               /* NAV_COMPLETE: gf_ta_navigate_complete's result */
	uint32_t qv_frames;
	uint32_t qv_finger_up;
};

struct vayu_fp_q_enable {
	uint32_t qn_feature;            /* ENABLE_FF_FEATURE: which one; ENABLE_FP_MODULE: ignored */
	uint32_t qn_enable;
};

struct vayu_fp_q_value {
	uint32_t qu_value;              /* SET_SAFE_CLASS, SWITCH_FP_USER, UPDATE_STITCH, TEST_RESET_PIN */
	uint32_t qu_extra;
};

struct vayu_fp_q_spi {
	uint32_t qp_write;              /* 1: write, 0: read */
	uint32_t qp_addr;
	uint32_t qp_value;              /* what to write, for a write */
	uint32_t qp_length;
};

struct vayu_fp_q_image {
	uint32_t qm_rows;
	uint32_t qm_cols;
	uint32_t qm_max;                /* the room in the response: at most VAYU_FP_DATA_MAX */
	uint32_t qm_mode;
};

struct vayu_fp_q_driver {
	uint32_t qd_command;            /* gf_ta_test_driver_cmd's command word */
	uint32_t qd_length;
	uint8_t qd_data[VAYU_FP_TEXT_MAX];
};

struct vayu_fp_q_frr {                  /* the frr_far test entry points: which finger, which name */
	uint32_t qr_group;
	uint32_t qr_finger;
	uint32_t qr_length;
	char qr_name[VAYU_FP_TEXT_MAX];
};

/* Responses. */

struct vayu_fp_p_user {
	uint8_t pu_id[32];              /* gf_ta_get_user_id's id */
};

struct vayu_fp_p_enroll {
	uint32_t py_finger;
	uint32_t py_group;
	uint32_t py_progress;           /* 0-100 */
	uint32_t py_remaining;          /* steps left, if the TA says */
};

struct vayu_fp_p_auth {
	uint32_t pa_matched;
	uint32_t pa_finger;
	uint32_t pa_group;
	uint32_t pa_score;
	uint32_t pa_token_len;
	uint32_t pa_reserved;
	uint8_t pa_token[VAYU_FP_TOKEN_MAX];
};

struct vayu_fp_p_id_list {
	uint32_t pi_count;
	uint32_t pi_reserved;
	uint32_t pi_ids[VAYU_FP_MAX_FINGERS];
};

struct vayu_fp_p_finger {
	uint32_t pf_finger;
	uint32_t pf_group;
};

struct vayu_fp_p_value {
	uint32_t pz_value;
	uint32_t pz_extra;
};

struct vayu_fp_p_version {
	uint32_t pv_major;
	uint32_t pv_minor;
	uint32_t pv_patch;
};

struct vayu_fp_p_key {
	uint8_t pk_key[32];
};

struct vayu_fp_p_rand {
	uint64_t pr_value;              /* gf_ta_generate_64bit_rand */
};

struct vayu_fp_p_sensor {
	uint32_t pn_present;
	uint32_t pn_chip_type;          /* VAYU_FP_CHIP_* */
	uint32_t pn_chip_id;
	uint32_t pn_cover;
};

struct vayu_fp_p_device {
	uint32_t pd_chip_type;
	uint32_t pd_cover;
	uint32_t pd_product_id;
	uint32_t pd_vendor_id;
	uint32_t pd_otp_version;
	uint32_t pd_otp_crc;
	uint32_t pd_otp_crc_ok;
	uint32_t pd_default_dac[4];
	uint32_t pd_image_fifo_hz;
	uint32_t pd_nav_fifo_hz;
	uint32_t pd_rows;
	uint32_t pd_cols;
	uint32_t pd_fw_revision;
	uint32_t pd_reserved;
};

struct vayu_fp_p_nav {
	uint32_t pv_code;               /* "nav_code=%d, total_frame_num=%d, finger_up_flag=%u" */
	uint32_t pv_frames;
	uint32_t pv_finger_up;
	uint32_t pv_reserved;
};

struct vayu_fp_p_spi {
	uint32_t pp_value;
	uint32_t pp_status;
};

struct vayu_fp_p_test_version {
	uint32_t pt_chip_id;            /* "chip_id=0x%02X, 0x%02X, 0x%02X, 0x%02X" */
	uint32_t pt_vendor_id;          /* "vendor_id=0x%02X, ..." */
	uint32_t pt_production_date;    /* "production_date=0x%02X, ..." */
	uint32_t pt_chip_type;
};

struct vayu_fp_p_image {
	uint32_t pm_length;
	uint32_t pm_rows;
	uint32_t pm_cols;
	uint32_t pm_crc;                /* "crc32 check frame failed" -- the frame's own check */
	uint8_t pm_data[VAYU_FP_DATA_MAX];
};

struct vayu_fp_p_data {
	uint32_t pz_length;
	uint32_t pz_status;
	uint8_t pz_data[VAYU_FP_DATA_MAX];
};

/* ---- the four operations the device was built for -------------------------------------------- */

struct vayu_fp_op_enroll {
	uint32_t en_group;
	uint32_t en_finger;             /* in: 0 = the TA picks; out: the template that was made */
	uint32_t en_flags;
	uint32_t en_progress;           /* out: 0-100 */
	uint32_t en_remaining;
	int32_t  en_result;             /* out: 0 = enrolled; else the errno */
};

struct vayu_fp_op_auth {
	uint32_t au_group;
	uint32_t au_operation;
	uint32_t au_matched;            /* out: 1 = this finger, 0 = another/no finger */
	uint32_t au_finger;
	uint32_t au_score;
	uint32_t au_token_len;
	int32_t  au_result;
	uint8_t au_token[VAYU_FP_TOKEN_MAX];
};

struct vayu_fp_id_list {
	uint32_t il_group;
	uint32_t il_count;
	int32_t  il_result;
	uint32_t il_ids[VAYU_FP_MAX_FINGERS];
};

/* ---- the two diagnostic paths ---------------------------------------------------------------- */

/* One full-duplex SPI transfer through the SE (level >= 2). tx_addr/rx_addr are user pointers;
 * length is 1..VAYU_FP_XFER_MAX. This is the shell's own bus, not the TA's: it is for identifying
 * the chip when the TA is not running. */
struct vayu_fp_xfer {
	uint64_t tx_addr;
	uint64_t rx_addr;
	uint32_t length;
	uint32_t reserved;
};
#define VAYU_FP_XFER_MAX        4096

/* The SE's registers as they are, and the two control pins' TLMM blocks (read only). */
struct vayu_fp_hw {
	uint32_t hw_se_status;
	uint32_t hw_fw_revision;
	uint32_t hw_hw_param0;
	uint32_t hw_hw_param1;
	uint32_t hw_m_clk_cfg;
	uint32_t hw_clk_sel;
	uint32_t hw_fifo_disable;
	uint32_t hw_wrapper_rev;
	uint32_t hw_rst_cfg;
	uint32_t hw_rst_io;
	uint32_t hw_irq_cfg;
	uint32_t hw_irq_io;
	uint32_t hw_irq_level;
	uint32_t hw_flags;
};

/* ---- the command table, as the driver holds it ----------------------------------------------- */

#define VAYU_FP_TA_BUF          2048    /* request and response, each */
#define VAYU_FP_TA_NAME_MAX     40

struct vayu_fp_ta_info {
	uint32_t ti_op;                 /* VAYU_FP_TA_* */
	uint32_t ti_code;               /* the dispatch number installed for it; 0 = not installed */
	uint32_t ti_req_max;
	uint32_t ti_rsp_max;
	char     ti_name[VAYU_FP_TA_NAME_MAX];
};

struct vayu_fp_ta_table {
	uint32_t tt_count;
	uint32_t tt_reserved[3];
	struct vayu_fp_ta_info tt_entry[VAYU_FP_TA_COUNT];
};

/* One command with its own request and response bytes: the generic way to run any entry of the
 * table, including the ones with no shorthand ioctl. tc_code picks the dispatch number for this
 * call; 0 means "the table's" (installed with VAYU_FP_IOC_TA_MAP or vayu_fp_ta_codes=...). */
struct vayu_fp_ta_call {
	uint32_t tc_op;
	uint32_t tc_code;
	uint32_t tc_status;             /* out: the TA's th_status */
	int32_t  tc_result;             /* out: the errno of the transfer itself */
	uint32_t tc_req_len;
	uint32_t tc_rsp_len;            /* in: the room; out: what the TA wrote */
	uint8_t  tc_req[VAYU_FP_TA_BUF];
	uint8_t  tc_rsp[VAYU_FP_TA_BUF];
};

/*
 * The ioctl numbers, written out the way XNU's <sys/ioccom.h> encodes them (_IOC: the direction in
 * the top three bits, the structure's size in 16..28, the group in 8..15, the command in 0..7) so
 * that this one file compiles in both worlds: userland/src/vayu_fp.h is the same file, and a
 * program built without the kernel headers still computes the same values.
 *
 * Group 'F' is the driver's own face -- the bus, the pins, the trusted app's table, the operations,
 * the probe. Group 'P' is the biometrics face: the structures BiometricKit's daemon and the kernel's
 * IOKit client (iokit/Kernel/MiniAppleBiometric.cpp) were built against (userland/src/vayu_biod.c),
 * with the numbers unchanged. bsd/dev/vayu_fp.c answers both.
 */
#define VAYU_FP_IOC_VOID        0x20000000u
#define VAYU_FP_IOC_OUT         0x40000000u
#define VAYU_FP_IOC_IN          0x80000000u
#define VAYU_FP_IOC_INOUT       0xc0000000u
#define VAYU_FP_IOC(group, direction, number, type) \
	((uint32_t)(direction) | (((uint32_t)sizeof(type) & 0x1fffu) << 16) | \
	 ((uint32_t)(group) << 8) | (uint32_t)(number))

#define VAYU_FP_IOC_MAGIC       'F'
#define VAYU_FP_IOC_CHIP        VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_INOUT, 1, struct vayu_fp_chip)
#define VAYU_FP_IOC_STATUS      VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_OUT, 2, struct vayu_fp_chip)
#define VAYU_FP_IOC_ENROLL      VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_INOUT, 3, struct vayu_fp_op_enroll)
#define VAYU_FP_IOC_AUTH        VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_INOUT, 4, struct vayu_fp_op_auth)
#define VAYU_FP_IOC_CANCEL      VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_VOID, 5, uint32_t)
#define VAYU_FP_IOC_ID_LIST     VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_INOUT, 6, struct vayu_fp_id_list)
#define VAYU_FP_IOC_TA          VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_INOUT, 7, struct vayu_fp_ta_call)
#define VAYU_FP_IOC_TA_TABLE    VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_INOUT, 8, struct vayu_fp_ta_table)
#define VAYU_FP_IOC_HW          VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_OUT, 9, struct vayu_fp_hw)
#define VAYU_FP_IOC_XFER        VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_INOUT, 10, struct vayu_fp_xfer)
#define VAYU_FP_IOC_RESET       VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_VOID, 11, uint32_t)
#define VAYU_FP_IOC_TA_MAP      VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_IN, 12, struct vayu_fp_ta_table)
#define VAYU_FP_IOC_DIAG        VAYU_FP_IOC(VAYU_FP_IOC_MAGIC, VAYU_FP_IOC_INOUT, 13, struct vayu_fp_diag)

/* The biometrics face: the numbers BiometricKit's daemon and the IOKit client were built with. */
#define VAYU_FP_BIO_MAGIC       'P'
#define VAYU_FP_IOC_BIO_INFO    VAYU_FP_IOC(VAYU_FP_BIO_MAGIC, VAYU_FP_IOC_INOUT, 1, struct vayu_fp_info)
#define VAYU_FP_IOC_BIO_IDS     VAYU_FP_IOC(VAYU_FP_BIO_MAGIC, VAYU_FP_IOC_INOUT, 2, struct vayu_fp_ids)
#define VAYU_FP_IOC_BIO_ENROLL  VAYU_FP_IOC(VAYU_FP_BIO_MAGIC, VAYU_FP_IOC_INOUT, 3, struct vayu_fp_enroll)
#define VAYU_FP_IOC_BIO_AUTH    VAYU_FP_IOC(VAYU_FP_BIO_MAGIC, VAYU_FP_IOC_INOUT, 4, struct vayu_fp_auth)
#define VAYU_FP_IOC_BIO_CANCEL  VAYU_FP_IOC(VAYU_FP_BIO_MAGIC, VAYU_FP_IOC_INOUT, 5, struct vayu_fp_cancel)
#define VAYU_FP_IOC_BIO_REMOVE  VAYU_FP_IOC(VAYU_FP_BIO_MAGIC, VAYU_FP_IOC_INOUT, 6, struct vayu_fp_remove)
#define VAYU_FP_IOC_BIO_CAPTURE VAYU_FP_IOC(VAYU_FP_BIO_MAGIC, VAYU_FP_IOC_INOUT, 7, struct vayu_fp_capture)
#define VAYU_FP_IOC_BIO_DETECT  VAYU_FP_IOC(VAYU_FP_BIO_MAGIC, VAYU_FP_IOC_INOUT, 8, struct vayu_fp_detect)

/* ---- the biometrics face: what BiometricKit's daemon and the IOKit client talk to -------------- */

/*
 * These structures are the ABI that was written for BiometricKit before this driver existed, and
 * they are kept exactly: userland/src/vayu_biod.c answers the Mach service com.apple.biometrickitd
 * with them, and iokit/Kernel/MiniAppleBiometric.cpp answers AppleBiometricServices with the same
 * seven calls. Group 'P' of the ioctl set below is their doorway; each one is answered by a real
 * operation of this driver (the TA's enrolment, the TA's authentication, the TA's id list) or
 * refused with the errno that says why -- never with an invented success.
 *
 * An identity is the trustlet's: what a finger is lives in the TA's own store, and what crosses
 * this boundary is its slot number and an opaque token -- never anything that could be taken for a
 * fingerprint template (reports/P/BIO-FINGERPRINT-STUDY.md, the trust boundary section).
 */

#define VAYU_FP_MAGIC            0x31504656u    /* "VFP1", little-endian, first field of every structure */
#define VAYU_FP_VERSION          1
#define VAYU_FP_DETAIL_MAX       64
#define VAYU_FP_NAME_MAX         32
#define VAYU_FP_TOKEN_BYTES      32             /* the TA's opaque per-finger token */
#define VAYU_FP_SAMPLE_MAX       4096           /* one raw sample of the sensor, as it comes out of the TA */
#define VAYU_FP_PROVISION_BYTES  32             /* AppleMesaLib's Provision payload (selector 14) */

/* vayu_fp_info.flags */
#define VAYU_FP_F_READY          0x00000001u    /* the sensor answered its chip-id probe */
#define VAYU_FP_F_TA             0x00000002u    /* the trustlet's session is up: the commands below are answered */
#define VAYU_FP_F_CAPTURE        0x00000004u    /* a sample can be read when a finger is on the part */
#define VAYU_FP_F_DETECT         0x00000008u    /* the interrupt line reports a finger by itself */
#define VAYU_FP_F_SECURE         0x00000010u    /* the TA's template is the authority: the token is meaningful */
#define VAYU_FP_F_POWERED        0x00000020u    /* the sensor's supply is on */

/* The state of the scanner, and the only answer that says whether anything can work. */
struct vayu_fp_info {
	uint32_t magic;                 /* VAYU_FP_MAGIC */
	uint32_t version;               /* VAYU_FP_VERSION */
	uint32_t level;                 /* the driver's vayu_fp_real level, 0 when it is not running */
	uint32_t ready;                 /* the sensor answered */
	uint32_t flags;                 /* VAYU_FP_F_* */
	uint32_t max_fingers;           /* how many identities the TA keeps (VAYU_FP_MAX_FINGERS at most) */
	uint32_t enrolled;              /* how many it holds now */
	uint32_t sample_bytes;          /* one sample's length, 0 until the sensor has been asked */
	uint64_t transfers;             /* SPI transfers the driver has made since it started */
	uint64_t faults;                /* ... and those that failed */
	uint32_t chip_id;               /* the Goodix part's id, as the TA reports it */
	uint32_t ta_version;            /* the trustlet's version word, 0 when it did not say */
	char     detail[VAYU_FP_DETAIL_MAX];    /* one line: what the driver is doing or what stopped it */
};

/* VAYU_FP_IOC_ENROLL */
struct vayu_fp_enroll {
	uint32_t magic;
	uint32_t version;
	uint32_t action;                /* VAYU_FP_ENROLL_* */
	uint32_t finger_id;             /* out: the TA's slot for this finger; in, for FINISH and ABORT */
	uint32_t samples_done;          /* out: captures the TA has taken for it */
	uint32_t samples_wanted;        /* in at START: how many the caller will give (1..16) */
	int32_t  result;                /* the TA's own code; 0 = done, otherwise negative errno */
	uint8_t  token[VAYU_FP_TOKEN_BYTES];    /* out at FINISH: the TA's opaque token for the finger */
	uint32_t reserved[5];
};

#define VAYU_FP_ENROLL_START     1      /* a new identity: out finger_id and samples_done (0) */
#define VAYU_FP_ENROLL_STEP      2      /* one image more: waits for the finger, then takes it */
#define VAYU_FP_ENROLL_FINISH    3      /* the TA commits the template: out finger_id and token */
#define VAYU_FP_ENROLL_ABORT     4      /* throw the pending one away */

/* VAYU_FP_IOC_AUTH: is this finger one of them */
struct vayu_fp_auth {
	uint32_t magic;
	uint32_t version;
	uint32_t timeout_ms;            /* how long to wait for a finger (0: the driver's default) */
	uint32_t finger_id;             /* out on success: which identity matched */
	int32_t  result;                /* 0 matched; EAGAIN no finger; ENOENT none enrolled; EIO sensor fault */
	uint32_t reserved[4];
};

/* VAYU_FP_IOC_CAPTURE: one raw sample, for a diagnostic that needs to see what the TA sees */
struct vayu_fp_capture {
	uint32_t magic;
	uint32_t version;
	uint32_t timeout_ms;            /* how long to wait for a finger */
	uint32_t length;                /* in: capacity of data, out: bytes written */
	uint32_t reserved[4];
	uint8_t  data[VAYU_FP_SAMPLE_MAX];
};

/* VAYU_FP_IOC_DETECT: a finger on the part or not */
struct vayu_fp_detect {
	uint32_t magic;
	uint32_t version;
	uint32_t timeout_ms;
	int32_t  result;                /* 1 a finger is down, 0 none within the timeout, otherwise -errno */
	uint32_t reserved[2];
};

/* vayu_fp_identity.flags */
#define VAYU_FP_ID_ENROLLED      0x00000001u    /* the TA holds a template for it */

struct vayu_fp_identity {
	uint32_t finger_id;             /* the TA's slot number: the identity of the identity */
	uint32_t flags;
	uint64_t created;               /* when, in seconds since 1970, as the caller first recorded it */
	char     name[VAYU_FP_NAME_MAX];        /* what the caller calls it; the TA knows nothing of names */
};

/* VAYU_FP_IOC_IDS: what the TA holds */
struct vayu_fp_ids {
	uint32_t magic;
	uint32_t version;
	uint32_t count;                 /* out */
	uint32_t reserved;
	struct vayu_fp_identity fingers[VAYU_FP_MAX_FINGERS];
};

/* VAYU_FP_IOC_CANCEL: stop whatever is waiting for a finger */
struct vayu_fp_cancel {
	uint32_t magic;
	uint32_t version;
	int32_t  result;                /* out: 0 when there was something to stop or nothing was going on */
	uint32_t reserved;
};

/* VAYU_FP_IOC_REMOVE */
struct vayu_fp_remove {
	uint32_t magic;
	uint32_t version;
	uint32_t finger_id;             /* in */
	int32_t  result;                /* out: 0 removed, ENOENT no such identity, EIO the TA refused */
	uint32_t reserved[2];
};

/* ---- the probe -------------------------------------------------------------------------------- */

/*
 * One structure, filled by VAYU_FP_IOC_DIAG, holding what the probe found: the QUP wrapper and the
 * serial engine 3 at their addresses, the clock the divider currently means, both control pins'
 * TLMM blocks as they are, the part's answer to Goodix's own read frame at register 0x0000, and the
 * trusted app's image. userland/src/vayu_fp_probe.c prints it; the verdict below is computed here,
 * once, so that the tool and the log cannot disagree.
 *
 * Nothing in it is an opinion: dg_chip_answer is 0 when the frame came back blank, dg_se_protocol is
 * the field the SE itself reports, and dg_verdict names only what those numbers establish.
 */

/* VAYU_FP_TA_IMAGE_*: how far bsd/dev/vayu_fp_ta.c got with the application's bundle. */
#define VAYU_FP_TA_IMAGE_NONE    0      /* not read: no ioctl asked for it yet */
#define VAYU_FP_TA_IMAGE_READ    1      /* read and checked, not written (vayu_fp_ta_load=0) */
#define VAYU_FP_TA_IMAGE_PLACED  2      /* written into the qseecom region and looked up */
#define VAYU_FP_TA_IMAGE_FAILED  3      /* a step of the above failed: dg_ta_result says which */

#define VAYU_FP_DIAG_UNKNOWN     0      /* nothing was read: the driver is not running */
#define VAYU_FP_DIAG_NO_QUP      1      /* neither the wrapper nor the SE answers: their clock is off */
#define VAYU_FP_DIAG_NOT_SPI     2      /* the SE answers and its protocol is not SPI: no firmware */
#define VAYU_FP_DIAG_READ_ONLY   3      /* vayu_fp_real=1: registers read, no transfer made */
#define VAYU_FP_DIAG_NO_CHIP     4      /* the SE transfers and nothing drove MISO back */
#define VAYU_FP_DIAG_CHIP_ID     5      /* a part answered Goodix's read frame: dg_chip_id is it */
#define VAYU_FP_DIAG_TA_READY    6      /* the image is in the shared region and QSEEOS knows it */

#define VAYU_FP_DIAG_NOTE        192    /* room for the loader's own last line */

struct vayu_fp_diag {
	int32_t  dg_result;             /* 0: every step ran; else the errno of the first that did not */
	uint32_t dg_verdict;            /* VAYU_FP_DIAG_* */
	uint32_t dg_level;              /* vayu_fp_real as it was given */
	/* the QUP wrapper and the serial engine */
	uint64_t dg_wrapper_phys;
	uint32_t dg_wrapper_rev;        /* QUPV3_HW_VER: 0 or all ones means it did not answer */
	uint64_t dg_se_phys;
	uint32_t dg_se_status;          /* SE_GENI_STATUS */
	uint32_t dg_se_fw_revision;     /* GENI_FW_REVISION_RO: protocol [15:8], version [7:0] */
	uint32_t dg_se_protocol;        /* the protocol field of the above: 1 is SPI */
	uint32_t dg_se_clk_cfg;         /* GENI_SER_M_CLK_CFG: SER_CLK_EN and the divider */
	uint32_t dg_se_clk_sel;         /* SE_GENI_CLK_SEL */
	uint32_t dg_se_spi_hz;          /* what the divider currently means */
	uint32_t dg_se_configured;      /* 0/1: SPI mode 0, 8-bit words and FIFO mode were written */
	/* the two control pins: the TLMM block's cfg and io registers */
	uint32_t dg_rst_gpio;
	uint32_t dg_rst_cfg;
	uint32_t dg_rst_io;
	uint32_t dg_irq_gpio;
	uint32_t dg_irq_cfg;
	uint32_t dg_irq_io;
	/* the part */
	uint32_t dg_chip_id;            /* the four bytes at 0x0000, the first in bits 31:24 */
	uint32_t dg_chip_answer;        /* 0: the frame came back blank, 1: the part drove MISO */
	uint32_t dg_chip_type;          /* vayu_fp_chip_type, 0: not declared */
	/* the trusted app */
	uint32_t dg_ta_level;
	uint32_t dg_ta_load;            /* 0/1: vayu_fp_ta_load, the boot-arg that allows the write */
	uint32_t dg_ta_image;           /* VAYU_FP_TA_IMAGE_* */
	uint32_t dg_ta_segments;
	uint32_t dg_ta_elf_class;
	uint32_t dg_ta_app_id;
	uint32_t dg_ta_ready;           /* 0/1: QSEEOS knows the app, its id is dg_ta_app_id */
	uint32_t dg_ta_result;          /* the errno of the staging step, 0 when it ran */
	uint64_t dg_ta_header_bytes;
	uint64_t dg_ta_files_bytes;
	uint64_t dg_ta_image_bytes;
	uint64_t dg_ta_placed_phys;
	char     dg_ta_note[VAYU_FP_DIAG_NOTE];
};

/* ---- entry points ---------------------------------------------------------------------------- */

#ifdef __cplusplus
extern "C" {
#endif

/* From bsd/dev/hakios.input.c, beside the other vayu_*_init()s: nothing at all without boot-arg
 * vayu_fp_real=N. It starts the trusted app's loader (bsd/dev/vayu_fp_ta.c) as well, which reads
 * vayu_fp_ta_load and vayu_fp_ta_name but touches nothing until an ioctl asks it to. */
void vayu_fp_init(void);

/* From osfmk/arm64/loader_return.c, on the way back to the loader and on a panic: stop a transfer
 * in flight with the bounded cancel-then-abort, and say so with loader_log_putc() only -- no lock,
 * no sleep, no printf there. The trusted app's loader is told the same way, so that no SMC is made
 * once the kernel is on its way out. */
void vayu_fp_quiesce(void);

#ifdef KERNEL
/*
 * The scanner as the kernel's own client (iokit/Kernel/MiniAppleBiometric.cpp) asks it. These are
 * bsd/dev/vayu_fp.c's; a kernel built without that file links the client's weak copies, which
 * answer ENXIO, and the bridge then reports "no sensor" instead of pretending.
 *
 * They may sleep. capture() and detect() wait for the sensor at most timeout_ms; capture() answers
 * EOPNOTSUPP, because the image is the TA's and its dispatch code is in no source this tree holds,
 * while detect() reports the interrupt line's edge, which the vendor driver also triggers on
 * (gf_spi.c:650-668). provision() is refused for the same reason: the TA of this generation has no
 * provisioning entry point in the table bsd/dev/vayu_fp.c keeps.
 */
int  vayu_fp_sensor_open(void);
void vayu_fp_sensor_close(void);
int  vayu_fp_sensor_status(struct vayu_fp_info *info);
int  vayu_fp_sensor_capture(uint8_t *buffer, uint32_t capacity, uint32_t *length, uint32_t timeout_ms);
int  vayu_fp_sensor_detect(uint32_t timeout_ms);
int  vayu_fp_sensor_reset(void);
int  vayu_fp_sensor_provision(const uint8_t *bytes, uint32_t length);
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* _SYS_VAYU_FP_H_ */
