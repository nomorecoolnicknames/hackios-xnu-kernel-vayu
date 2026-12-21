/*
 * vayu_mac13_polish_f45_logic.h -- Freestanding C11/C++17 host-testable logic for Task F45-02
 *
 * Covers the 3 macOS 13.4 Ventura Aqua Desktop polish fixes observed on live mac13-f44b:
 *   1. Black Desktop Wallpaper behind Finder/Dock:
 *      - Metal compiler switch bits (T5 0x08|0x40|0x80 + T6 0x10|0x20),
 *      - 1024-constant extractor capacity & sorted uniqueness validation (VTMTSComputeFunction = 202 FCs),
 *      - T6 compute wave128 eligibility rule,
 *      - User Dock directory provisioning (/Users/<user>/Library/Application Support/Dock).
 *   2. "Keychain Not Found: Keychain 'System' cannot be found to store 'Identity Root.'" Modal:
 *      - Opt-in boot-arg parser for macos_syskc_init=N (default 0),
 *      - Native /Library/Keychains/System.keychain bootstrap decision,
 *      - Expanded non-interactive fallback error set for libbt_mac_kc.dylib.
 *   3. bluetoothd 120s Heartbeat Timing & IODataQueue ABI (vayu.bt.dt.cpp):
 *      - Opt-in boot-arg clamping for vayu_bt_hb_fix (0..4), vayu_bt_hb_init_ms (1000 default, 100..15000),
 *        vayu_bt_hb_ms (10000 default, 1000..30000),
 *      - IODataQueueMemory initialization (65536 B -> queueSize 65496) & ring enqueue wrap/full safety,
 *      - Fixed OSNotificationHeader64 field layout (msgh_id=53, type=160, reference[1]=0, reference[2]=refCon),
 *      - thread_call generation-guarded heartbeat state machine with exact 1:1 port refcount balance.
 *
 * Zero platform dependencies; compiles cleanly under -std=c11 and -std=c++17 with -Wall -Wextra -Werror.
 */
#ifndef VAYU_MAC13_POLISH_F45_LOGIC_H
#define VAYU_MAC13_POLISH_F45_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Bug #1: Metal T5+T6 Wallpaper Compute Switches & Function Constant Rules
 * ========================================================================= */

#define VAYU_F45_METAL_CC_NULL_SAMPLE        (1u << 0) /* 0x01 */
#define VAYU_F45_METAL_CC_DEAD_SCRATCH       (1u << 1) /* 0x02 */
#define VAYU_F45_METAL_CC_SCRATCH_SSA        (1u << 2) /* 0x04 */
#define VAYU_F45_METAL_CC_FULL_FC            (1u << 3) /* 0x08 (T5: 1024-entry FC extractor) */
#define VAYU_F45_METAL_CC_SCRATCH_OBJECTS    (1u << 4) /* 0x10 (T6: per-object scratch -> SSA) */
#define VAYU_F45_METAL_CC_COMPUTE_DOUBLE     (1u << 5) /* 0x20 (T6: compute wave128) */
#define VAYU_F45_METAL_CC_RESOURCE_CONSTANTS (1u << 6) /* 0x40 (T5: conditional resource folding) */
#define VAYU_F45_METAL_CC_FC_DEFINED_CAST    (1u << 7) /* 0x80 (T5: cast-aware fc_defined) */

/* Minimum mask enabling full VTMTSComputeFunction wallpaper decode (T5) */
#define VAYU_F45_METAL_CC_WALLPAPER_MIN \
	(VAYU_F45_METAL_CC_FULL_FC | VAYU_F45_METAL_CC_RESOURCE_CONSTANTS | VAYU_F45_METAL_CC_FC_DEFINED_CAST)

/* Full validated Ventura desktop mask (existing 0x07 + T5 0xC8 + T6 0x30 = 0xFF) */
#define VAYU_F45_METAL_CC_VENTURA_FULL 0xFFu

#define VAYU_F45_FC_LEGACY_CAP 64u
#define VAYU_F45_FC_FULL_CAP   1024u

static inline bool
vayu_f45_metal_cc_wallpaper_ready(uint32_t metal_cc)
{
	return (metal_cc & VAYU_F45_METAL_CC_WALLPAPER_MIN) == VAYU_F45_METAL_CC_WALLPAPER_MIN;
}

static inline uint32_t
vayu_f45_fc_capacity(uint32_t metal_cc, uint32_t declared_count, bool has_air_script)
{
	if ((metal_cc & VAYU_F45_METAL_CC_FULL_FC) == 0u) {
		return VAYU_F45_FC_LEGACY_CAP;
	}
	if (has_air_script) {
		return VAYU_F45_FC_FULL_CAP;
	}
	return declared_count < VAYU_F45_FC_FULL_CAP ? declared_count : VAYU_F45_FC_FULL_CAP;
}

/* Validates a sorted list of extracted function-constant indices (matching T5 hm_full_constants). */
static inline bool
vayu_f45_fc_validate_sorted(const uint32_t *indices, uint32_t count, uint32_t max_cap)
{
	if (count > max_cap) {
		return false;
	}
	if (count == 0u) {
		return true;
	}
	if (indices == NULL) {
		return false;
	}
	for (uint32_t i = 1u; i < count; i++) {
		if (indices[i] <= indices[i - 1u]) {
			return false; /* duplicate or unsorted */
		}
	}
	return true;
}

/* Matches T6 compiler.cpp computeDouble eligibility rule before system-value lowering. */
static inline bool
vayu_f45_compute_double_eligible(uint32_t metal_cc, bool is_compute, bool uses_subgroup,
    bool uses_shared_or_barrier, bool has_threadgroup_arg)
{
	if ((metal_cc & VAYU_F45_METAL_CC_COMPUTE_DOUBLE) == 0u) {
		return false;
	}
	return is_compute && !uses_subgroup && !uses_shared_or_barrier && !has_threadgroup_arg;
}

/* =========================================================================
 * Bug #2: System.keychain Native Bootstrap & Non-Interactive Keychain Shim
 * ========================================================================= */

#define VAYU_F45_SEC_SUCCESS                 0
#define VAYU_F45_SEC_ERR_IO                 (-36)
#define VAYU_F45_SEC_ERR_PARAM              (-50)
#define VAYU_F45_SEC_ERR_USER_CANCELED      (-128)
#define VAYU_F45_SEC_ERR_NOT_AVAILABLE      (-25291)
#define VAYU_F45_SEC_ERR_AUTH_FAILED        (-25293)
#define VAYU_F45_SEC_ERR_NO_SUCH_KEYCHAIN   (-25294)
#define VAYU_F45_SEC_ERR_INVALID_KEYCHAIN   (-25295)
#define VAYU_F45_SEC_ERR_DUPLICATE_ITEM     (-25299)
#define VAYU_F45_SEC_ERR_ITEM_NOT_FOUND     (-25300)
#define VAYU_F45_SEC_ERR_NO_DEFAULT_KC      (-25307)
#define VAYU_F45_SEC_ERR_INTERACTION_DENIED (-25308)
#define VAYU_F45_SEC_ERR_MISSING_ENT        (-34018)

static inline bool
vayu_f45_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Whole-token unsigned boot-arg parser (default_val if absent or malformed). */
static inline uint32_t
vayu_f45_parse_bootarg_u32(const char *bootargs, const char *key, uint32_t default_val)
{
	size_t key_len;
	const char *p;
	uint32_t result = default_val;

	if (bootargs == NULL || key == NULL) {
		return default_val;
	}
	key_len = strlen(key);
	if (key_len == 0u) {
		return default_val;
	}
	p = bootargs;
	while (*p != '\0') {
		while (vayu_f45_is_space(*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && !vayu_f45_is_space(*p)) {
			p++;
		}
		size_t tok_len = (size_t)(p - tok);
		if (tok_len > key_len + 1u && memcmp(tok, key, key_len) == 0 && tok[key_len] == '=') {
			const char *v = tok + key_len + 1u;
			size_t vlen = tok_len - (key_len + 1u);
			uint32_t base = 10u;
			size_t idx = 0u;
			if (vlen >= 2u && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
				base = 16u;
				idx = 2u;
			}
			if (idx < vlen) {
				uint64_t acc = 0u;
				bool valid = true;
				for (; idx < vlen; idx++) {
					char ch = v[idx];
					uint32_t d = 0u;
					if (ch >= '0' && ch <= '9') {
						d = (uint32_t)(ch - '0');
					} else if (base == 16u && ch >= 'a' && ch <= 'f') {
						d = (uint32_t)(10 + ch - 'a');
					} else if (base == 16u && ch >= 'A' && ch <= 'F') {
						d = (uint32_t)(10 + ch - 'A');
					} else {
						valid = false;
						break;
					}
					acc = acc * base + d;
					if (acc > 0xFFFFFFFFull) {
						acc = 0xFFFFFFFFull;
					}
				}
				if (valid) {
					result = (uint32_t)acc;
				}
			}
		}
	}
	return result;
}

static inline uint32_t
vayu_f45_parse_syskc_init(const char *bootargs)
{
	return vayu_f45_parse_bootarg_u32(bootargs, "macos_syskc_init", 0u);
}

/* Native System.keychain creation is opt-in (macos_syskc_init=1) and only runs if missing or empty. */
static inline bool
vayu_f45_should_create_system_keychain(uint32_t syskc_mode, bool exists, int64_t size_bytes)
{
	if (syskc_mode == 0u) {
		return false;
	}
	return !exists || size_bytes <= 0;
}

/* Expanded fallback error classifier for libbt_mac_kc.dylib (Bug #2 fix). */
static inline bool
vayu_f45_kc_is_fallback_error(int32_t st)
{
	switch (st) {
	case VAYU_F45_SEC_ERR_PARAM:
	case VAYU_F45_SEC_ERR_NOT_AVAILABLE:
	case VAYU_F45_SEC_ERR_MISSING_ENT:
	case VAYU_F45_SEC_ERR_NO_SUCH_KEYCHAIN:
	case VAYU_F45_SEC_ERR_INVALID_KEYCHAIN:
	case VAYU_F45_SEC_ERR_NO_DEFAULT_KC:
	case VAYU_F45_SEC_ERR_INTERACTION_DENIED:
	case VAYU_F45_SEC_ERR_AUTH_FAILED:
	case VAYU_F45_SEC_ERR_USER_CANCELED:
	case VAYU_F45_SEC_ERR_IO:
		return true;
	default:
		return false;
	}
}

/* =========================================================================
 * Bug #3: bluetoothd 120s Heartbeat & IODataQueue Shared Memory ABI
 * ========================================================================= */

#define VAYU_F45_BT_NOTIFY_TYPE_BLUT      0x426c7554u
#define VAYU_F45_BT_SHMEM_TYPE_FE         0xfeu
#define VAYU_F45_BT_SHMEM_TYPE_FF         0xffu
#define VAYU_F45_BT_SHMEM_SIZE            65536u

#define VAYU_F45_BT_HB_MODE_OFF           0u
#define VAYU_F45_BT_HB_MODE_DQ_NOTIFY     1u /* Recommended: bare msgh_id=0 + IODataQueueMemory */
#define VAYU_F45_BT_HB_MODE_BLUT_ID       2u /* Bare msgh_id='BluT' */
#define VAYU_F45_BT_HB_MODE_OS_NOTIFY     3u /* Fixed OSNotificationHeader64: id=53, type=160, ref[2]=refCon */
#define VAYU_F45_BT_HB_MODE_DQ_ENQUEUE    4u /* Enqueue minimal entry in 0xfe IODataQueue + msgh_id=0 */

#define VAYU_F45_BT_HB_INIT_DEFAULT_MS    1000u
#define VAYU_F45_BT_HB_INIT_MIN_MS        100u
#define VAYU_F45_BT_HB_INIT_MAX_MS        15000u

#define VAYU_F45_BT_HB_PERIOD_DEFAULT_MS  10000u
#define VAYU_F45_BT_HB_PERIOD_MIN_MS      1000u
#define VAYU_F45_BT_HB_PERIOD_MAX_MS      30000u

#define VAYU_F45_BT_HB_MAX_CONSEC_ERRS    8u

/* XNU IOKit/OSMessageNotification.h constants */
#define VAYU_F45_OS_NOTIFICATION_MSG_ID   53u  /* kOSNotificationMessageID */
#define VAYU_F45_IOSERVICE_MSG_TYPE       160u /* kIOServiceMessageNotificationType */
#define VAYU_F45_ASYNC_CALLOUT_FUNC_IDX   1u   /* kIOAsyncCalloutFuncIndex */
#define VAYU_F45_ASYNC_CALLOUT_REFCON_IDX 2u   /* kIOAsyncCalloutRefconIndex */

/* Exact XNU IOKit/IODataQueueShared.h ABI */
#define VAYU_F45_DQ_HEADER_SIZE           12u  /* sizeof(queueSize + head + tail) */
#define VAYU_F45_DQ_ENTRY_HEADER_SIZE     4u   /* sizeof(IODataQueueEntry.size) */
#define VAYU_F45_DQ_APPENDIX_SIZE         28u  /* DATA_QUEUE_MEMORY_APPENDIX_SIZE (sentinel + padding) */
#define VAYU_F45_DQ_OVERHEAD              (VAYU_F45_DQ_HEADER_SIZE + VAYU_F45_DQ_APPENDIX_SIZE)

typedef struct {
	uint32_t queueSize;
	uint32_t head;
	uint32_t tail;
} vayu_f45_dq_header_t;

typedef struct {
	uint32_t msgh_id;
	uint32_t msg_size;
	uint32_t notify_type;
	uint64_t ref_func;
	uint64_t ref_con;
	bool     uses_os_notify_header;
	bool     enqueues_dq_entry;
} vayu_f45_bt_hb_wire_t;

static inline uint32_t
vayu_f45_bt_hb_clamp_init_ms(uint32_t raw_ms)
{
	if (raw_ms == 0u) {
		return VAYU_F45_BT_HB_INIT_DEFAULT_MS;
	}
	if (raw_ms < VAYU_F45_BT_HB_INIT_MIN_MS) {
		return VAYU_F45_BT_HB_INIT_MIN_MS;
	}
	if (raw_ms > VAYU_F45_BT_HB_INIT_MAX_MS) {
		return VAYU_F45_BT_HB_INIT_MAX_MS;
	}
	return raw_ms;
}

static inline uint32_t
vayu_f45_bt_hb_clamp_period_ms(uint32_t raw_ms)
{
	if (raw_ms == 0u) {
		return VAYU_F45_BT_HB_PERIOD_DEFAULT_MS;
	}
	if (raw_ms < VAYU_F45_BT_HB_PERIOD_MIN_MS) {
		return VAYU_F45_BT_HB_PERIOD_MIN_MS;
	}
	if (raw_ms > VAYU_F45_BT_HB_PERIOD_MAX_MS) {
		return VAYU_F45_BT_HB_PERIOD_MAX_MS;
	}
	return raw_ms;
}

static inline bool
vayu_f45_bt_dq_init(void *buf, uint32_t buf_size)
{
	vayu_f45_dq_header_t hdr;

	if (buf == NULL || buf_size <= VAYU_F45_DQ_OVERHEAD) {
		return false;
	}
	memset(buf, 0, buf_size);
	hdr.queueSize = buf_size - VAYU_F45_DQ_OVERHEAD;
	hdr.head = 0u;
	hdr.tail = 0u;
	memcpy(buf, &hdr, sizeof(hdr));
	return true;
}

/* Safe ring enqueue matching XNU iokit/Kernel/IODataQueue.cpp::enqueue(). */
static inline bool
vayu_f45_bt_dq_enqueue(void *buf, uint32_t buf_size, const void *data, uint32_t data_size)
{
	vayu_f45_dq_header_t hdr;
	uint8_t *base;
	uint32_t entry_size;
	uint32_t head, tail, qsize;
	uint32_t new_tail;

	if (buf == NULL || data == NULL || data_size == 0u || buf_size <= VAYU_F45_DQ_OVERHEAD) {
		return false;
	}
	if (data_size > UINT32_MAX - VAYU_F45_DQ_ENTRY_HEADER_SIZE) {
		return false;
	}
	entry_size = data_size + VAYU_F45_DQ_ENTRY_HEADER_SIZE;
	memcpy(&hdr, buf, sizeof(hdr));
	qsize = hdr.queueSize;
	head = hdr.head;
	tail = hdr.tail;
	if (qsize == 0u || qsize > buf_size - VAYU_F45_DQ_OVERHEAD || head > qsize || tail > qsize) {
		return false;
	}
	if (entry_size >= qsize) {
		return false;
	}
	base = (uint8_t *)buf + VAYU_F45_DQ_HEADER_SIZE;

	if (tail >= head) {
		if (qsize - tail >= entry_size) {
			/* Fits at tail without wrapping; leave >= 1 byte free if head == 0 */
			new_tail = tail + entry_size;
			if (new_tail == qsize && head == 0u) {
				return false;
			}
			memcpy(base + tail, &data_size, sizeof(data_size));
			memcpy(base + tail + VAYU_F45_DQ_ENTRY_HEADER_SIZE, data, data_size);
			hdr.tail = new_tail;
			memcpy(buf, &hdr, sizeof(hdr));
			return true;
		}
		/* Wrap around to offset 0; requires head > entry_size so tail never equals head */
		if (head <= entry_size) {
			return false;
		}
		/* Write zero-size sentinel at old tail so consumer wraps to 0 */
		uint32_t zero_sz = 0u;
		memcpy(base + tail, &zero_sz, sizeof(zero_sz));
		memcpy(base, &data_size, sizeof(data_size));
		memcpy(base + VAYU_F45_DQ_ENTRY_HEADER_SIZE, data, data_size);
		hdr.tail = entry_size;
		memcpy(buf, &hdr, sizeof(hdr));
		return true;
	}

	/* tail < head: must keep strictly tail + entry_size < head */
	if (head - tail <= entry_size) {
		return false;
	}
	memcpy(base + tail, &data_size, sizeof(data_size));
	memcpy(base + tail + VAYU_F45_DQ_ENTRY_HEADER_SIZE, data, data_size);
	hdr.tail = tail + entry_size;
	memcpy(buf, &hdr, sizeof(hdr));
	return true;
}

static inline void
vayu_f45_bt_hb_format_wire(uint32_t mode, uint64_t ref_con, vayu_f45_bt_hb_wire_t *out)
{
	memset(out, 0, sizeof(*out));
	if (mode == VAYU_F45_BT_HB_MODE_OS_NOTIFY) {
		out->uses_os_notify_header = true;
		out->msgh_id = VAYU_F45_OS_NOTIFICATION_MSG_ID;
		out->msg_size = 24u + 72u; /* mach_msg_header_t (24) + OSNotificationHeader64 (72) */
		out->notify_type = VAYU_F45_IOSERVICE_MSG_TYPE;
		out->ref_func = 0u;        /* reference[1] = kIOAsyncCalloutFuncIndex (MUST NOT hold refCon!) */
		out->ref_con = ref_con;    /* reference[2] = kIOAsyncCalloutRefconIndex */
	} else if (mode == VAYU_F45_BT_HB_MODE_BLUT_ID) {
		out->msgh_id = VAYU_F45_BT_NOTIFY_TYPE_BLUT;
		out->msg_size = 24u;
	} else if (mode == VAYU_F45_BT_HB_MODE_DQ_ENQUEUE) {
		out->msgh_id = 0u;
		out->msg_size = 24u;
		out->enqueues_dq_entry = true;
	} else {
		out->msgh_id = 0u;
		out->msg_size = 24u;
	}
}

static inline bool
vayu_f45_bt_hb_should_log_tick(uint32_t sent_count)
{
	return (sent_count >= 1u && sent_count <= 4u) || ((sent_count % 16u) == 0u && sent_count > 0u);
}

/* Host-testable thread_call heartbeat state machine mirroring vayu.bt.dt.cpp */
typedef struct {
	uint32_t mode;
	uint32_t init_ms;
	uint32_t period_ms;
	bool     closing;
	bool     timer_armed;
	uint32_t timer_gen;
	uint32_t next_delay_ms;
	uint32_t sent;
	uint32_t consec_errs;
	bool     port_used[4];
	uint32_t port_types[4];
	uint64_t port_handles[4];
	uint64_t port_refcons[4];
	uint32_t ports_retained;
	uint32_t ports_released;
} vayu_f45_bt_hb_state_t;

static inline void
vayu_f45_bt_hb_init(vayu_f45_bt_hb_state_t *st, uint32_t mode, uint32_t init_ms, uint32_t period_ms)
{
	memset(st, 0, sizeof(*st));
	st->mode = mode;
	st->init_ms = vayu_f45_bt_hb_clamp_init_ms(init_ms);
	st->period_ms = vayu_f45_bt_hb_clamp_period_ms(period_ms);
}

static inline void
vayu_f45_bt_hb_register_port(vayu_f45_bt_hb_state_t *st, uint64_t port, uint32_t type,
    uint64_t ref_con, uint32_t *out_gen)
{
	unsigned slot = 4u;

	for (unsigned i = 0u; i < 4u; i++) {
		if (st->port_used[i] && st->port_types[i] == type) {
			slot = i;
			break;
		}
	}
	if (slot == 4u) {
		for (unsigned i = 0u; i < 4u; i++) {
			if (!st->port_used[i]) {
				slot = i;
				break;
			}
		}
	}
	if (slot == 4u) {
		slot = 3u;
	}
	if (st->port_handles[slot] != 0u) {
		st->ports_released++;
	}
	if (port != 0u) {
		st->ports_retained++;
	}
	st->port_used[slot] = (port != 0u);
	st->port_types[slot] = type;
	st->port_handles[slot] = port;
	st->port_refcons[slot] = ref_con;

	if (st->mode != VAYU_F45_BT_HB_MODE_OFF && type == VAYU_F45_BT_NOTIFY_TYPE_BLUT && !st->closing) {
		st->consec_errs = 0u;
		st->timer_gen++;
		if (port != 0u) {
			st->timer_armed = true;
			st->next_delay_ms = st->init_ms;
		} else {
			st->timer_armed = false;
			st->next_delay_ms = 0u;
		}
	}
	if (out_gen != NULL) {
		*out_gen = st->timer_gen;
	}
}

/* Simulates a thread_call tick; returns true if a notification was sent.
 * kr: 0 = MACH_MSG_SUCCESS, 0x10000004 = MACH_SEND_TIMED_OUT, 0x10000003 = MACH_SEND_INVALID_DEST. */
static inline bool
vayu_f45_bt_hb_tick(vayu_f45_bt_hb_state_t *st, uint32_t callback_gen, uint32_t kr,
    vayu_f45_bt_hb_wire_t *wire_out)
{
	if (st->mode == VAYU_F45_BT_HB_MODE_OFF || st->closing || !st->timer_armed ||
	    callback_gen != st->timer_gen) {
		return false;
	}
	uint64_t port = 0u;
	uint64_t ref_con = 0u;
	for (unsigned i = 0u; i < 4u; i++) {
		if (st->port_used[i] && st->port_types[i] == VAYU_F45_BT_NOTIFY_TYPE_BLUT &&
		    st->port_handles[i] != 0u) {
			port = st->port_handles[i];
			ref_con = st->port_refcons[i];
			break;
		}
	}
	if (port == 0u) {
		st->timer_armed = false;
		return false;
	}
	if (wire_out != NULL) {
		vayu_f45_bt_hb_format_wire(st->mode, ref_con, wire_out);
	}
	if (kr == 0u || kr == 0x10000004u) {
		st->sent++;
		st->consec_errs = 0u;
		st->timer_armed = !st->closing;
		st->next_delay_ms = st->timer_armed ? st->period_ms : 0u;
	} else if (kr == 0x10000003u) {
		st->consec_errs++;
		st->timer_armed = false;
		st->next_delay_ms = 0u;
	} else {
		st->consec_errs++;
		st->timer_armed = !st->closing && (st->consec_errs < VAYU_F45_BT_HB_MAX_CONSEC_ERRS);
		st->next_delay_ms = st->timer_armed ? st->period_ms : 0u;
	}
	return true;
}

static inline void
vayu_f45_bt_hb_teardown(vayu_f45_bt_hb_state_t *st)
{
	st->closing = true;
	st->timer_armed = false;
	st->timer_gen++;
	st->next_delay_ms = 0u;
	for (unsigned i = 0u; i < 4u; i++) {
		if (st->port_handles[i] != 0u) {
			st->ports_released++;
			st->port_handles[i] = 0u;
		}
		st->port_used[i] = false;
		st->port_types[i] = 0u;
		st->port_refcons[i] = 0u;
	}
}

#ifdef __cplusplus
}
#endif

#endif /* VAYU_MAC13_POLISH_F45_LOGIC_H */
