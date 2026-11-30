/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 *
 * here writes a PMIC, a pin or the flash, and with the argument absent it allocates nothing, maps nothing and starts
 * no thread.
 */
/*
 * SM8150 qcom,modem-cfg-emb-pipe-flt: cache only; EP2 and AP->modem 0x24
 * belong to the modem. ex2 replies omit TLV 0x11, as downstream's handler does.
 * Wire scratch holds 64 rules; the server enforces downstream MAX_NUM_Q6_RULE
 * (35). The encoder also caps ex IDs at 35, matching the response IDL/handler.
 */
#include <sys/vayu_ipa_flt.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#include <string.h>
#endif

#define E(t, s, f) { .data_type = t, .elem_len = 1, .elem_size = sizeof(((struct s *)0)->f), .offset = offsetof(struct s, f) }
#define S(s, f, ei) { .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(((struct s *)0)->f), .offset = offsetof(struct s, f), .ei_array = ei }
#define A(t, s, f, n, ei) { .data_type = t, .elem_len = n, .elem_size = sizeof(((struct s *)0)->f[0]), .array_type = STATIC_ARRAY, .offset = offsetof(struct s, f), .ei_array = ei }
static const struct qmi_elem_info range_eq_16_ei[] = {
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_ipfltr_range_eq_16_v01, offset),
	E(QMI_UNSIGNED_2_BYTE, vayu_ipa_ipfltr_range_eq_16_v01, range_low),
	E(QMI_UNSIGNED_2_BYTE, vayu_ipa_ipfltr_range_eq_16_v01, range_high),
	{ .data_type = QMI_EOTI },
};
static const struct qmi_elem_info mask_eq_32_ei[] = {
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_ipfltr_mask_eq_32_v01, offset),
	E(QMI_UNSIGNED_4_BYTE, vayu_ipa_ipfltr_mask_eq_32_v01, mask),
	E(QMI_UNSIGNED_4_BYTE, vayu_ipa_ipfltr_mask_eq_32_v01, value),
	{ .data_type = QMI_EOTI },
};
static const struct qmi_elem_info eq_16_ei[] = {
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_ipfltr_eq_16_v01, offset),
	E(QMI_UNSIGNED_2_BYTE, vayu_ipa_ipfltr_eq_16_v01, value),
	{ .data_type = QMI_EOTI },
};
static const struct qmi_elem_info eq_32_ei[] = {
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_ipfltr_eq_32_v01, offset),
	E(QMI_UNSIGNED_4_BYTE, vayu_ipa_ipfltr_eq_32_v01, value),
	{ .data_type = QMI_EOTI },
};
static const struct qmi_elem_info mask_eq_128_ei[] = {
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_ipfltr_mask_eq_128_v01, offset),
	A(QMI_UNSIGNED_1_BYTE, vayu_ipa_ipfltr_mask_eq_128_v01, mask, 16, NULL),
	A(QMI_UNSIGNED_1_BYTE, vayu_ipa_ipfltr_mask_eq_128_v01, value, 16, NULL),
	{ .data_type = QMI_EOTI },
};
static const struct qmi_elem_info filter_rule_ei[] = {
	E(QMI_UNSIGNED_2_BYTE, vayu_ipa_filter_rule_v01, rule_eq_bitmap),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, tos_or_pure_ack_present),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, tos_or_pure_ack),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, protocol_eq_present),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, protocol_eq),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, num_ihl_offset_range_16),
	A(QMI_STRUCT, vayu_ipa_filter_rule_v01, ihl_offset_range_16, 2, range_eq_16_ei),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, num_offset_meq_32),
	A(QMI_STRUCT, vayu_ipa_filter_rule_v01, offset_meq_32, 2, mask_eq_32_ei),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, tc_eq_present),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, tc_eq),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, flow_eq_present),
	E(QMI_UNSIGNED_4_BYTE, vayu_ipa_filter_rule_v01, flow_eq),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, ihl_offset_eq_16_present),
	S(vayu_ipa_filter_rule_v01, ihl_offset_eq_16, eq_16_ei),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, ihl_offset_eq_32_present),
	S(vayu_ipa_filter_rule_v01, ihl_offset_eq_32, eq_32_ei),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, num_ihl_offset_meq_32),
	A(QMI_STRUCT, vayu_ipa_filter_rule_v01, ihl_offset_meq_32, 2, mask_eq_32_ei),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, num_offset_meq_128),
	A(QMI_STRUCT, vayu_ipa_filter_rule_v01, offset_meq_128, 2, mask_eq_128_ei),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, metadata_meq32_present),
	S(vayu_ipa_filter_rule_v01, metadata_meq32, mask_eq_32_ei),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_rule_v01, ipv4_frag_eq_present),
	{ .data_type = QMI_EOTI },
};
static const struct qmi_elem_info filter_spec_ei[] = {
	E(QMI_SIGNED_4_BYTE_ENUM, vayu_ipa_filter_spec_ex_v01, ip_type),
	S(vayu_ipa_filter_spec_ex_v01, filter_rule, filter_rule_ei),
	E(QMI_SIGNED_4_BYTE_ENUM, vayu_ipa_filter_spec_ex_v01, filter_action),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_spec_ex_v01, is_routing_table_index_valid),
	E(QMI_UNSIGNED_4_BYTE, vayu_ipa_filter_spec_ex_v01, route_table_index),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_spec_ex_v01, is_mux_id_valid),
	E(QMI_UNSIGNED_4_BYTE, vayu_ipa_filter_spec_ex_v01, mux_id),
	E(QMI_UNSIGNED_4_BYTE, vayu_ipa_filter_spec_ex_v01, rule_id),
	E(QMI_UNSIGNED_1_BYTE, vayu_ipa_filter_spec_ex_v01, is_rule_hashable),
	{ .data_type = QMI_EOTI },
};
#define OPT(s, f, tlv) { .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = 1, .tlv_type = tlv, .offset = offsetof(struct s, f) }
#define VAL(s, f, tlv) { .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = 4, .tlv_type = tlv, .offset = offsetof(struct s, f) }
#define LEN(s, f, tlv) { .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = 1, .tlv_type = tlv, .offset = offsetof(struct s, f) }
#define LIST(t, s, f, n, tlv, ei) { .data_type = t, .elem_len = n, .elem_size = sizeof(((struct s *)0)->f[0]), .array_type = VAR_LEN_ARRAY, .tlv_type = tlv, .offset = offsetof(struct s, f), .ei_array = ei }
const struct qmi_elem_info vayu_ipa_install_fltr_req_v01_ei[] = {
	OPT(vayu_ipa_install_fltr_req_v01, source_pipe_index_valid, 0x11),
	VAL(vayu_ipa_install_fltr_req_v01, source_pipe_index, 0x11),
	OPT(vayu_ipa_install_fltr_req_v01, num_ipv4_filters_valid, 0x12),
	VAL(vayu_ipa_install_fltr_req_v01, num_ipv4_filters, 0x12),
	OPT(vayu_ipa_install_fltr_req_v01, num_ipv6_filters_valid, 0x13),
	VAL(vayu_ipa_install_fltr_req_v01, num_ipv6_filters, 0x13),
	OPT(vayu_ipa_install_fltr_req_v01, xlat_filter_indices_list_valid, 0x14),
	LEN(vayu_ipa_install_fltr_req_v01, xlat_filter_indices_list_len, 0x14),
	LIST(QMI_UNSIGNED_4_BYTE, vayu_ipa_install_fltr_req_v01, xlat_filter_indices_list, VAYU_IPA_FLT_MAX_RULES, 0x14, NULL),
	OPT(vayu_ipa_install_fltr_req_v01, filter_spec_ex_list_valid, 0x15),
	LEN(vayu_ipa_install_fltr_req_v01, filter_spec_ex_list_len, 0x15),
	LIST(QMI_STRUCT, vayu_ipa_install_fltr_req_v01, filter_spec_ex_list, VAYU_IPA_FLT_MAX_RULES, 0x15, filter_spec_ei),
	OPT(vayu_ipa_install_fltr_req_v01, filter_spec_ex2_list_valid, 0x16),
	LEN(vayu_ipa_install_fltr_req_v01, filter_spec_ex2_list_len, 0x16),
	LIST(QMI_STRUCT, vayu_ipa_install_fltr_req_v01, filter_spec_ex2_list, VAYU_IPA_FLT_MAX_RULES, 0x16, filter_spec_ei),
	OPT(vayu_ipa_install_fltr_req_v01, ul_firewall_indices_list_valid, 0x17),
	LEN(vayu_ipa_install_fltr_req_v01, ul_firewall_indices_list_len, 0x17),
	LIST(QMI_UNSIGNED_4_BYTE, vayu_ipa_install_fltr_req_v01, ul_firewall_indices_list, VAYU_IPA_FLT_MAX_RULES, 0x17, NULL),
	{ .data_type = QMI_EOTI },
};
const struct qmi_elem_info vayu_ipa_install_fltr_resp_v01_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01),
	  .tlv_type = 2, .offset = offsetof(struct vayu_ipa_install_fltr_resp_v01, resp), .ei_array = qmi_response_type_v01_ei },
	OPT(vayu_ipa_install_fltr_resp_v01, rule_id_valid, 0x11),
	LEN(vayu_ipa_install_fltr_resp_v01, rule_id_len, 0x11),
	LIST(QMI_UNSIGNED_4_BYTE, vayu_ipa_install_fltr_resp_v01, rule_id, VAYU_IPA_FLT_DS_MAX_Q6_RULES, 0x11, NULL),
	{ .data_type = QMI_EOTI },
};

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static bool
bad(struct vayu_ipa_flt_diag *d, uint16_t error, const char *reason)
{
	d->qmi_error = error;
	d->fail_reason = reason;
	return false;
}

static bool
scan_tlvs(const uint8_t *m, size_t len, struct vayu_ipa_flt_diag *d)
{
	uint8_t seen[256] = { 0 };
	size_t end;

	if (len >= 3) d->txn_id = le16(m + 1);
	if (len < 7) return bad(d, 1, "short header");
	d->msg_id = le16(m + 3);
	d->payload_len = le16(m + 5);
	end = 7 + (size_t)d->payload_len;
	if (m[0] != QMI_REQUEST || d->msg_id != VAYU_IPA_INSTALL_FILTER_RULE || end > len)
		return bad(d, 1, "header/length");
	for (size_t at = 7; at < end;) {
		if (end - at < 3) return bad(d, 1, "TLV tail");
		unsigned t = m[at], n = le16(m + at + 1);
		at += 3;
		if (n > end - at) return bad(d, 1, "TLV overrun");
		if (d->tlv_count < 16) d->tlvs[d->tlv_count] = (struct vayu_ipa_flt_tlv_seen){ t, n };
		d->tlv_count++;
		if (seen[t]++) d->soft_warnings |= VAYU_IPA_FLT_WARN_DUP_TLV;
		if (t >= 0x11 && t <= 0x13) {
			if (n != 4) return bad(d, 1, "scalar length");
		} else if (t >= 0x14 && t <= 0x17) {
			unsigned width = (t == 0x15 || t == 0x16) ? VAYU_IPA_FLT_SPEC_EX_BYTES : 4;
			if (n < 1 || m[at] > VAYU_IPA_FLT_MAX_RULES || n != 1 + width * m[at])
				return bad(d, 1, "array length/count");
			if (t == 0x15) { d->has_ex_0x15 = 1; d->ex_count = m[at]; }
			if (t == 0x16) { d->has_ex2_0x16 = 1; d->ex2_count = m[at]; }
		} else if (t == 0x10) {
			d->has_legacy_0x10 = 1;
			d->legacy_count = n ? m[at] : 0;
			if (n < 1 || m[at] > 64 || n != 1 + VAYU_IPA_FLT_SPEC_LEGACY_BYTES * m[at])
				d->soft_warnings |= VAYU_IPA_FLT_WARN_LEGACY_SHAPE;
		} else {
			d->unknown_tlv_count++;
			d->soft_warnings |= VAYU_IPA_FLT_WARN_UNKNOWN_TLV;
		}
		at += n;
	}
	return true;
}

bool
vayu_ipa_flt_decode_req(const uint8_t *m, size_t len, struct vayu_ipa_install_fltr_req_v01 *w,
    struct vayu_ipa_flt_state *s, struct vayu_ipa_flt_diag *d)
{
	const struct vayu_ipa_filter_spec_ex_v01 *list;

	memset(w, 0, sizeof(*w));
	memset(s, 0, sizeof(*s));
	memset(d, 0, sizeof(*d));
	if (!scan_tlvs(m, len, d)) return false;
	if (hakios_qmi_decode(m, 7 + (size_t)d->payload_len, vayu_ipa_install_fltr_req_v01_ei, w) < 0)
		return bad(d, 1, "hakios_qmi_decode");
	if (w->filter_spec_ex_list_valid && w->filter_spec_ex2_list_valid) return bad(d, 1, "ex and ex2");
	if (!w->filter_spec_ex_list_valid && !w->filter_spec_ex2_list_valid) return bad(d, 94, "no ex/ex2");
	s->kind = w->filter_spec_ex_list_valid ? VAYU_IPA_FLT_EX : VAYU_IPA_FLT_EX2;
	s->num_rules = w->filter_spec_ex_list_valid ? w->filter_spec_ex_list_len : w->filter_spec_ex2_list_len;
	list = w->filter_spec_ex_list_valid ? w->filter_spec_ex_list : w->filter_spec_ex2_list;
	s->source_pipe_valid = w->source_pipe_index_valid;
	s->source_pipe = w->source_pipe_index;
	s->num_v4_valid = w->num_ipv4_filters_valid; s->num_v4 = w->num_ipv4_filters;
	s->num_v6_valid = w->num_ipv6_filters_valid; s->num_v6 = w->num_ipv6_filters;
	if (s->num_rules > 35) d->soft_warnings |= VAYU_IPA_FLT_WARN_GT_35_RULES;
	if (s->num_v4_valid && s->num_v6_valid && (uint64_t)s->num_v4 + s->num_v6 != s->num_rules)
		d->soft_warnings |= VAYU_IPA_FLT_WARN_V4V6_SUM_MISMATCH;
	for (unsigned i = 0; i < s->num_rules; i++) {
		const struct vayu_ipa_filter_spec_ex_v01 *a = &list[i];
		struct vayu_ipa_flt_rule *r = &s->rules[i];
		r->ip_type = a->ip_type; r->action = a->filter_action;
		r->rt_tbl_idx_valid = a->is_routing_table_index_valid;
		r->rt_tbl_idx = r->rt_tbl_idx_valid ? a->route_table_index : 0;
		r->mux_id_valid = a->is_mux_id_valid;
		r->mux_id = r->mux_id_valid ? a->mux_id : 0;
		r->rule_id = a->rule_id; r->is_hashable = a->is_rule_hashable;
		r->eq = a->filter_rule;
		if (r->eq.num_ihl_offset_range_16 > 2 || r->eq.num_offset_meq_32 > 2 ||
		    r->eq.num_ihl_offset_meq_32 > 2 || r->eq.num_offset_meq_128 > 2) {
			d->soft_warnings |= VAYU_IPA_FLT_WARN_EQ_COUNT;
			r->uncommittable = 1;
		}
		if (r->ip_type < 0 || r->ip_type > 3 || r->action < 0 || r->action > 4)
			d->soft_warnings |= VAYU_IPA_FLT_WARN_ENUM_RANGE;
		if (r->mux_id_valid && r->mux_id > 255) d->soft_warnings |= VAYU_IPA_FLT_WARN_MUX_GT_255;
		if (r->rt_tbl_idx_valid && r->rt_tbl_idx >= 15) d->soft_warnings |= VAYU_IPA_FLT_WARN_RT_IDX_GE_15;
	}
	s->xlat_valid = w->xlat_filter_indices_list_valid; s->xlat_len = w->xlat_filter_indices_list_len;
	s->fw_valid = w->ul_firewall_indices_list_valid; s->fw_len = w->ul_firewall_indices_list_len;
	if (s->xlat_len > s->num_rules || s->fw_len > s->num_rules) return bad(d, 41, "index count > n");
	for (unsigned i = 0; i < s->xlat_len; i++) {
		unsigned idx = w->xlat_filter_indices_list[i];
		if (idx >= s->num_rules) return bad(d, 41, "xlat idx >= n");
		s->xlat_idx[i] = idx; s->rules[idx].is_xlat = 1;
	}
	for (unsigned i = 0; i < s->fw_len; i++) {
		unsigned idx = w->ul_firewall_indices_list[i];
		if (idx >= s->num_rules) return bad(d, 41, "fw idx >= n");
		s->fw_idx[i] = idx; s->rules[idx].replicate_needed = 1;
	}
	return true;
}

size_t
vayu_ipa_flt_encode_resp(uint16_t txn, bool ok, uint16_t error, const struct vayu_ipa_flt_state *s,
    uint8_t *out, size_t room)
{
	struct vayu_ipa_install_fltr_resp_v01 r = { 0 };
	size_t required = 14;
	int n;

	r.resp.result = ok ? QMI_RESULT_SUCCESS_V01 : QMI_RESULT_FAILURE_V01;
	r.resp.error = ok ? 0 : error;
	if (ok && s && s->kind == VAYU_IPA_FLT_EX) {
		r.rule_id_valid = 1;
		r.rule_id_len = s->num_rules > 35 ? 35 : s->num_rules;
		for (unsigned i = 0; i < r.rule_id_len; i++) r.rule_id[i] = s->rules[i].rule_id;
		required += 4 + 4 * r.rule_id_len;
	}
	if (room < required) return 0;
	n = hakios_qmi_encode(QMI_RESPONSE, VAYU_IPA_INSTALL_FILTER_RULE, txn,
	    vayu_ipa_install_fltr_resp_v01_ei, &r, out, room);
	return n >= 14 ? (size_t)n : 0;
}

bool
vayu_ipa_flt_state_same(const struct vayu_ipa_flt_state *a, const struct vayu_ipa_flt_state *b)
{
	/* Both states originate in zeroed staging; padding and unused entries are zero. */
	size_t off = offsetof(struct vayu_ipa_flt_state, kind);
	return memcmp((const uint8_t *)a + off, (const uint8_t *)b + off, sizeof(*a) - off) == 0;
}

size_t
vayu_ipa_flt_fmt_tlvs(const struct vayu_ipa_flt_diag *d, char *buf, size_t cap)
{
	size_t used;
	if (!cap) return 0;
	if (cap > 255) cap = 255;
	snprintf(buf, cap, "vayu-ipa-qmi: 0x23 tlvs(%u) unk=%u:", d->tlv_count, d->unknown_tlv_count);
	used = strlen(buf);
	for (unsigned i = 0; i < d->tlv_count && i < 16 && cap - used > 1; i++) {
		snprintf(buf + used, cap - used, " 0x%02x:%u", d->tlvs[i].type, d->tlvs[i].len);
		used = strlen(buf);
	}
	return used;
}

size_t
vayu_ipa_flt_fmt_rule(unsigned idx, enum vayu_ipa_flt_kind kind, const struct vayu_ipa_flt_rule *r,
    char *buf, size_t cap)
{
	const struct vayu_ipa_filter_rule_v01 *e = &r->eq;
	if (!cap) return 0;
	if (cap > 255) cap = 255;
	snprintf(buf, cap, "vayu-ipa-flt: [%02u] %s id=%#x ip=%d act=%d rt=%u:%u mux=%u:%u h=%u x=%u f=%u u=%u "
	    "bm=%#x p=%u:%u tp=%u:%u meta=%u(%u,%#x,%#x) eq(%u,%u,%u,%u,%u,%u,%u)",
	    idx, kind == VAYU_IPA_FLT_EX2 ? "ex2" : "ex", r->rule_id, r->ip_type, r->action,
	    r->rt_tbl_idx_valid, r->rt_tbl_idx, r->mux_id_valid, r->mux_id, r->is_hashable, r->is_xlat,
	    r->replicate_needed, r->uncommittable, e->rule_eq_bitmap, e->protocol_eq_present, e->protocol_eq,
	    e->tos_or_pure_ack_present, e->tos_or_pure_ack, e->metadata_meq32_present,
	    e->metadata_meq32.offset, e->metadata_meq32.mask, e->metadata_meq32.value,
	    e->num_ihl_offset_range_16, e->num_offset_meq_32, e->ihl_offset_eq_16_present,
	    e->ihl_offset_eq_32_present, e->num_ihl_offset_meq_32, e->num_offset_meq_128, e->ipv4_frag_eq_present);
	return strlen(buf);
}
