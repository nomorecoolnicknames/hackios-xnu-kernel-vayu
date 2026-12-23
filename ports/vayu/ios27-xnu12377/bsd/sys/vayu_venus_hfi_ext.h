/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * Pure C11 HFI 4xx extension to sys/vayu_venus_hfi.h:
 *   - Decoder session domain (VAYU_HFI_SESSION_TYPE_DEC = 2)
 *   - Linear NV12 (forced in Phase 1) & UBWC color format constant (off in Phase 1)
 *   - PORT_SETTINGS_CHANGED (SUFFICIENT / INSUFFICIENT) event parser
 *   - Compressed ETB builder (decoder input) & Uncompressed FBD parser (decoder output)
 *   - SESSION_FLUSH builder
 *   - Strict qhdr cache-coherency bounds sanitizer (guards against write-back cache-line
 *     clobber on xnu-12377 write-back DMA memory)
 */
#ifndef _SYS_VAYU_VENUS_HFI_EXT_H_
#define _SYS_VAYU_VENUS_HFI_EXT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Allow standalone inclusion or inclusion after sys/vayu_venus_hfi.h. */
#ifndef _SYS_VAYU_VENUS_HFI_H_
#include <sys/vayu_venus_hfi.h>
#endif

/* HFI 4xx decoder session domain and color formats. */
#ifndef VAYU_HFI_SESSION_TYPE_DEC
#define VAYU_HFI_SESSION_TYPE_DEC                       2u
#endif
#ifndef VAYU_HFI_COLOR_FORMAT_NV12
#define VAYU_HFI_COLOR_FORMAT_NV12                      0x00000002u
#endif
#ifndef VAYU_HFI_COLOR_FORMAT_NV12_UBWC
#define VAYU_HFI_COLOR_FORMAT_NV12_UBWC                 0x80000002u /* defined, off in Phase 1 */
#endif

/* HFI 4xx session events (including PORT_SETTINGS_CHANGED). */
#define VAYU_HFI_EVENT_SESSION_SETTINGS_CHANGED_SUFFICIENT   3u
#define VAYU_HFI_EVENT_SESSION_SETTINGS_CHANGED_INSUFFICIENT 4u

/* Mainline HFI 4xx event_data1 sub-codes carried inside EVT_SESSION_EVENT_CHANGE (3). */
#define VAYU_HFI_EVENT_DATA_SEQ_CHANGED_SUFFICIENT      0x01000001u
#define VAYU_HFI_EVENT_DATA_SEQ_CHANGED_INSUFFICIENT    0x01000002u

/* HFI 4xx session flush command/message & flush modes. */
#ifndef VAYU_HFI_CMD_SESSION_FLUSH
#define VAYU_HFI_CMD_SESSION_FLUSH                      0x00211008u
#endif
#ifndef VAYU_HFI_MSG_SESSION_FLUSH
#define VAYU_HFI_MSG_SESSION_FLUSH                      0x00221006u
#endif
#define VAYU_HFI_FLUSH_INPUT                            0x01000001u
#define VAYU_HFI_FLUSH_OUTPUT                           0x01000002u
#define VAYU_HFI_FLUSH_ALL                              0x01000004u

/* HFI buffer flags & picture types (mainline hfi_helper.h). */
#define VAYU_HFI_BUFFERFLAG_EOS                         0x00000001u
#define VAYU_HFI_BUFFERFLAG_DATACORRUPT                 0x00000008u
#define VAYU_HFI_BUFFERFLAG_CODECCONFIG                 0x00000080u
#define VAYU_HFI_BUFFERFLAG_TIMESTAMPINVALID            0x00000100u

#define VAYU_HFI_PICTURE_I                              0x00000001u
#define VAYU_HFI_PICTURE_P                              0x00000002u
#define VAYU_HFI_PICTURE_B                              0x00000004u
#define VAYU_HFI_PICTURE_IDR                            0x00000020u

/*
 * SESSION_FLUSH: {16, HFI_CMD_SESSION_FLUSH, session_id, flush_type}
 * (mainline hfi_cmds.h: struct hfi_session_flush_pkt).
 */
static inline uint32_t
vayu_hfi_session_flush(uint32_t *packet, uint32_t words, uint32_t session, uint32_t flush_type)
{
	if (packet == NULL || words < 4u || session == 0u) {
		return 0u;
	}
	if (flush_type != VAYU_HFI_FLUSH_INPUT &&
	    flush_type != VAYU_HFI_FLUSH_OUTPUT &&
	    flush_type != VAYU_HFI_FLUSH_ALL) {
		return 0u;
	}
	packet[0] = 16u;
	packet[1] = VAYU_HFI_CMD_SESSION_FLUSH;
	packet[2] = session;
	packet[3] = flush_type;
	return 16u;
}

/*
 * SESSION_EMPTY_BUFFER for compressed decoder input:
 * mainline hfi_cmds.h: struct hfi_session_empty_buffer_compressed_pkt (14 words = 56 bytes).
 *   [0]  size (56)
 *   [1]  pkt_type (VAYU_HFI_CMD_SESSION_EMPTY_BUFFER = 0x00211004)
 *   [2]  session_id
 *   [3]  time_stamp_hi
 *   [4]  time_stamp_lo
 *   [5]  flags
 *   [6]  mark_target
 *   [7]  mark_data
 *   [8]  offset
 *   [9]  alloc_len
 *   [10] filled_len
 *   [11] input_tag
 *   [12] packet_buffer (IOVA)
 *   [13] data (0)
 */
/* F46_08_HFI_EXT_ETB_COMP_60B: exact vayu-r-oss 15-word (60-byte) compressed ETB */
static inline uint32_t
vayu_hfi_session_empty_buffer_compressed(uint32_t *packet, uint32_t words, uint32_t session,
    uint64_t timestamp_us, uint32_t flags, uint32_t offset, uint32_t alloc_len,
    uint32_t filled_len, uint32_t input_tag, uint32_t address)
{
	if (packet == NULL || words < 15u || session == 0u || address == 0u || alloc_len == 0u) {
		return 0u;
	}
	if (offset > alloc_len || filled_len > alloc_len - offset) {
		return 0u;
	}
	packet[0] = 60u;
	packet[1] = VAYU_HFI_CMD_SESSION_EMPTY_BUFFER;
	packet[2] = session;
	packet[3] = (uint32_t)(timestamp_us >> 32);
	packet[4] = (uint32_t)(timestamp_us & 0xffffffffu);
	packet[5] = flags;
	packet[6] = 0u;                                 /* mark_target */
	packet[7] = 0u;                                 /* mark_data */
	packet[8] = offset;
	packet[9] = alloc_len;
	packet[10] = filled_len;
	packet[11] = input_tag;
	packet[12] = address;                           /* packet_buffer */
	packet[13] = 0u;                                /* extra_data_buffer */
	packet[14] = 0u;                                /* data */
	return 60u;
}

/*
 * Uncompressed FILL_BUFFER_DONE (decoder output):
 * mainline hfi_msgs.h: struct hfi_msg_session_fbd_uncompressed_plane0_pkt
 * (25 fixed header words = 100 bytes; 26 words = 104 bytes with trailing data[1]).
 */
struct vayu_hfi_fill_done_uncomp {
	uint32_t session;
	uint32_t stream_id;
	uint32_t view_id;
	uint32_t error;
	uint32_t timestamp_hi;
	uint32_t timestamp_lo;
	uint32_t flags;
	uint32_t stats;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t offset;
	uint32_t frame_width;
	uint32_t frame_height;
	uint32_t start_x;
	uint32_t start_y;
	uint32_t input_tag;
	uint32_t input_tag2;
	uint32_t output_tag;
	uint32_t picture_type;
	uint32_t packet_buffer;
	uint32_t extradata_buffer;
};

static inline bool
vayu_hfi_session_fill_done_uncompressed(const uint32_t *packet, uint32_t size,
    struct vayu_hfi_fill_done_uncomp *out)
{
	if (!vayu_hfi_message(packet, size, NULL) ||
	    packet[1] != VAYU_HFI_MSG_SESSION_FILL_BUFFER ||
	    size < 100u) {
		return false;
	}
	if (out != NULL) {
		out->session = packet[2];
		out->stream_id = packet[3];
		out->view_id = packet[4];
		out->error = packet[5];
		out->timestamp_hi = packet[6];
		out->timestamp_lo = packet[7];
		out->flags = packet[8];
		out->stats = packet[11];
		out->alloc_len = packet[12];
		out->filled_len = packet[13];
		out->offset = packet[14];
		out->frame_width = packet[15];
		out->frame_height = packet[16];
		out->start_x = packet[17];
		out->start_y = packet[18];
		out->input_tag = packet[19];
		out->input_tag2 = packet[20];
		out->output_tag = packet[21];
		out->picture_type = packet[22];
		out->packet_buffer = packet[23];
		out->extradata_buffer = packet[24];
	}
	return true;
}

/*
 * Parsed EVENT_NOTIFY payload, decoding SYS_ERROR, SESSION_ERROR, and decoder
 * PORT_SETTINGS_CHANGED (SUFFICIENT / INSUFFICIENT) along with optional
 * embedded FRAME_SIZE property TLV.
 */
struct vayu_hfi_event_info {
	uint32_t session;
	uint32_t event_id;
	uint32_t event_data1;
	uint32_t event_data2;
	bool     is_sys_error;
	bool     is_session_error;
	bool     is_port_settings_changed;
	bool     buffers_sufficient;
	bool     has_frame_size;
	uint32_t frame_width;
	uint32_t frame_height;
};

static inline bool
vayu_hfi_parse_event_notify(const uint32_t *packet, uint32_t size,
    struct vayu_hfi_event_info *out)
{
	struct vayu_hfi_event_info info;
	uint32_t ext_words;

	if (!vayu_hfi_message(packet, size, NULL) ||
	    packet[1] != VAYU_HFI_MSG_EVENT_NOTIFY ||
	    size < 16u) {
		return false;
	}
	info.session = packet[2];
	info.event_id = packet[3];
	info.event_data1 = size >= 20u ? packet[4] : 0u;
	info.event_data2 = size >= 24u ? packet[5] : 0u;
	info.is_sys_error = (info.event_id == VAYU_HFI_EVENT_SYS_ERROR);
	info.is_session_error = (info.event_id == VAYU_HFI_EVENT_SESSION_ERROR);
	info.is_port_settings_changed = false;
	info.buffers_sufficient = false;
	info.has_frame_size = false;
	info.frame_width = 0u;
	info.frame_height = 0u;

	if (info.event_id == VAYU_HFI_EVENT_SESSION_SETTINGS_CHANGED_SUFFICIENT) {
		info.is_port_settings_changed = true;
		info.buffers_sufficient = (info.event_data1 != VAYU_HFI_EVENT_DATA_SEQ_CHANGED_INSUFFICIENT);
	} else if (info.event_id == VAYU_HFI_EVENT_SESSION_SETTINGS_CHANGED_INSUFFICIENT) {
		info.is_port_settings_changed = true;
		info.buffers_sufficient = false;
	}

	/*
	 * Scan optional trailing property words (starting at packet[6]) for
	 * HFI_PROPERTY_PARAM_FRAME_SIZE: {property, buffer_type, width, height}.
	 */
	if (info.is_port_settings_changed && size > 24u) {
		ext_words = (size - 24u) / 4u;
		for (uint32_t i = 0u; i + 4u <= ext_words; i++) {
			if (packet[6u + i] == VAYU_HFI_PROPERTY_PARAM_FRAME_SIZE) {
				uint32_t w = packet[6u + i + 2u];
				uint32_t h = packet[6u + i + 3u];

				if (w >= 16u && w <= 8192u && h >= 16u && h <= 4320u) {
					info.has_frame_size = true;
					info.frame_width = w;
					info.frame_height = h;
				}
				break;
			}
		}
	}

	if (out != NULL) {
		*out = info;
	}
	return true;
}

/*
 * Strict HFI queue header bounds & integrity sanitizer.
 *
 * On xnu-12377 the HFI table lives in write-back DMA memory (sys/vayu_dma_compat.h):
 * qhdr fields share 64-byte cache lines between the AP CPU and the Venus ARM9.
 * Before trusting read_idx / write_idx after an invalidate, verify that all immutable
 * descriptor fields are intact and both ring indices and request flags are in range.
 */
static inline bool
vayu_hfi_qhdr_sane(const uint32_t *qhdr, uint32_t expected_index,
    uint32_t expected_start_addr, uint32_t expected_qsize_dwords)
{
	if (qhdr == NULL || expected_index >= VAYU_HFI_IFACEQ_NUM ||
	    expected_start_addr == 0u || expected_qsize_dwords == 0u) {
		return false;
	}
	if (qhdr[0] != 1u) {                            /* status must stay valid */
		return false;
	}
	if (qhdr[1] != expected_start_addr) {           /* start_addr clobbered */
		return false;
	}
	if (qhdr[2] != (VAYU_HFI_QHDR_TYPE | expected_index)) { /* type clobbered */
		return false;
	}
	if (qhdr[3] != expected_qsize_dwords) {         /* q_size clobbered */
		return false;
	}
	if (qhdr[4] != 0u) {                            /* pkt_size must be 0 (variable) */
		return false;
	}
	if (qhdr[8] > 1u || qhdr[9] > 1u) {             /* rx_req / tx_req must be boolean */
		return false;
	}
	if (qhdr[12] >= expected_qsize_dwords || qhdr[13] >= expected_qsize_dwords) {
		return false;                           /* read_idx / write_idx out of bounds */
	}
	return true;
}

/*
 * Extended coherency check: in addition to vayu_hfi_qhdr_sane(), verify that the
 * host-owned ring pointer (write_idx for CMD queue, read_idx for MSG queue) was
 * not unexpectedly mutated by a stale cache-line write-back from the firmware side.
 */
static inline bool
vayu_hfi_qhdr_coherency_ok(const uint32_t *qhdr, uint32_t expected_index,
    uint32_t expected_start_addr, uint32_t expected_qsize_dwords,
    uint32_t host_expected_idx)
{
	uint32_t actual_host_idx;

	if (!vayu_hfi_qhdr_sane(qhdr, expected_index, expected_start_addr, expected_qsize_dwords)) {
		return false;
	}
	if (expected_index == VAYU_HFI_QUEUE_CMD) {
		actual_host_idx = qhdr[13];             /* host owns write_idx on CMD queue */
	} else if (expected_index == VAYU_HFI_QUEUE_MSG) {
		actual_host_idx = qhdr[12];             /* host owns read_idx on MSG queue */
	} else {
		return true;
	}
	return actual_host_idx == host_expected_idx;
}

#endif /* _SYS_VAYU_VENUS_HFI_EXT_H_ */
