/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 *
 */
#ifndef _SYS_VAYU_IPA_FLT_H_
#define _SYS_VAYU_IPA_FLT_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/vayu_ipa_qmi.h>

#define VAYU_IPA_FLT_WARN_GT_35_RULES       (1u << 0)
#define VAYU_IPA_FLT_WARN_EQ_COUNT          (1u << 1)
#define VAYU_IPA_FLT_WARN_ENUM_RANGE        (1u << 2)
#define VAYU_IPA_FLT_WARN_V4V6_SUM_MISMATCH  (1u << 3)
#define VAYU_IPA_FLT_WARN_MUX_GT_255        (1u << 4)
#define VAYU_IPA_FLT_WARN_RT_IDX_GE_15      (1u << 5)
#define VAYU_IPA_FLT_WARN_UNKNOWN_TLV       (1u << 6)
#define VAYU_IPA_FLT_WARN_DUP_TLV           (1u << 7)
#define VAYU_IPA_FLT_WARN_LEGACY_SHAPE      (1u << 8)

enum vayu_ipa_flt_kind { VAYU_IPA_FLT_NONE, VAYU_IPA_FLT_EX, VAYU_IPA_FLT_EX2 };
struct vayu_ipa_flt_rule {
	int32_t ip_type, action;
	uint8_t rt_tbl_idx_valid;
	uint32_t rt_tbl_idx;
	uint8_t mux_id_valid;
	uint32_t mux_id, rule_id;
	uint8_t is_hashable, is_xlat, replicate_needed, uncommittable;
	struct vayu_ipa_filter_rule_v01 eq;
};
struct vayu_ipa_flt_state {
	uint32_t generation;
	enum vayu_ipa_flt_kind kind;
	uint8_t source_pipe_valid;
	uint32_t source_pipe;
	uint8_t num_v4_valid;
	uint32_t num_v4;
	uint8_t num_v6_valid;
	uint32_t num_v6, num_rules;
	struct vayu_ipa_flt_rule rules[VAYU_IPA_FLT_MAX_RULES];
	uint8_t xlat_valid;
	uint32_t xlat_len, xlat_idx[VAYU_IPA_FLT_MAX_RULES];
	uint8_t fw_valid;
	uint32_t fw_len, fw_idx[VAYU_IPA_FLT_MAX_RULES];
};
struct vayu_ipa_flt_tlv_seen { uint8_t type; uint16_t len; };
struct vayu_ipa_flt_diag {
	uint16_t txn_id, msg_id, payload_len;
	uint32_t tlv_count, unknown_tlv_count;
	struct vayu_ipa_flt_tlv_seen tlvs[16];
	uint8_t has_legacy_0x10, legacy_count, has_ex_0x15, ex_count, has_ex2_0x16, ex2_count;
	uint32_t soft_warnings;
	uint16_t qmi_error;
	const char *fail_reason;
};
bool vayu_ipa_flt_decode_req(const uint8_t *, size_t, struct vayu_ipa_install_fltr_req_v01 *,
    struct vayu_ipa_flt_state *, struct vayu_ipa_flt_diag *);
size_t vayu_ipa_flt_encode_resp(uint16_t, bool, uint16_t, const struct vayu_ipa_flt_state *, uint8_t *, size_t);
bool vayu_ipa_flt_state_same(const struct vayu_ipa_flt_state *, const struct vayu_ipa_flt_state *);
size_t vayu_ipa_flt_fmt_tlvs(const struct vayu_ipa_flt_diag *, char *, size_t);
size_t vayu_ipa_flt_fmt_rule(unsigned, enum vayu_ipa_flt_kind, const struct vayu_ipa_flt_rule *, char *, size_t);
#ifdef KERNEL
bool vayu_ipa_flt_snapshot(struct vayu_ipa_flt_state *);
uint32_t vayu_ipa_flt_count(uint32_t *);
#endif
#endif
