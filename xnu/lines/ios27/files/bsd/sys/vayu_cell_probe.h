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
/* Pure bounded diagnostics and raw DNS probe; no logging, sockets or hardware. */
#ifndef _SYS_VAYU_CELL_PROBE_H_
#define _SYS_VAYU_CELL_PROBE_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static inline uint16_t vayu_probe_be16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] << 8 | p[1]); }
static inline uint32_t vayu_probe_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint32_t vayu_probe_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void vayu_probe_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void vayu_probe_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static inline uint32_t
vayu_probe_sum(const uint8_t *p, size_t n, uint32_t sum)
{
	while (n >= 2) { sum += vayu_probe_be16(p); p += 2; n -= 2; }
	if (n) sum += (uint32_t)p[0] << 8;
	while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
	return sum;
}
static inline uint16_t vayu_probe_checksum(const uint8_t *p, size_t n) { return (uint16_t)~vayu_probe_sum(p, n, 0); }
static inline uint32_t
vayu_probe_udp_seed(const uint8_t *ip, size_t n)
{
	return vayu_probe_sum(ip + 12, 8, (uint32_t)17 + (uint32_t)n);
}
static inline uint32_t vayu_probe_ping_size(uint32_t n) { return n>=36 && n<=1400 && !(n&1) ? n : 0; }
struct vayu_probe_tx_check {
	bool qmap_ok, ip_ok, ip_csum_ok, icmp_checked, icmp_csum_ok, udp_checked, udp_csum_ok;
	bool reference_valid, src_matches_wds, dst_matches_target;
	uint32_t generation;
	uint16_t frame_len, ip_len, ihl, l4_len;
	uint8_t proto, type, code;
};
/* Verification uses the preserved checksum and an independent folded-sum test. */
static inline struct vayu_probe_tx_check
vayu_probe_check_tx(const uint8_t *p, size_t n, bool reference_valid, uint32_t src, uint32_t dst, uint32_t generation)
{
	struct vayu_probe_tx_check r = { .reference_valid = reference_valid, .generation = generation, .frame_len = (uint16_t)n };
	if (p == NULL || n < 24 || (p[0] & 0xc0)) return r;
	size_t size = vayu_probe_be16(p + 2), pad = p[0] & 63;
	if (size > n - 4 || pad > size || size - pad < 20) return r;
	r.qmap_ok = true;
	const uint8_t *ip = p + 4;
	r.ip_len = vayu_probe_be16(ip + 2); r.ihl = (ip[0] & 15u) * 4; r.proto = ip[9];
	if ((ip[0] >> 4) != 4 || r.ihl < 20 || r.ihl > size - pad || r.ip_len < r.ihl || r.ip_len != size - pad) return r;
	r.ip_ok = true; r.l4_len = r.ip_len - r.ihl;
	r.ip_csum_ok = vayu_probe_sum(ip, r.ihl, 0) == 0xffff;
	r.src_matches_wds = reference_valid && vayu_probe_be32(ip + 12) == src;
	r.dst_matches_target = reference_valid && vayu_probe_be32(ip + 16) == dst;
	const uint8_t *l4 = ip + r.ihl;
	if (r.proto == 1 && r.l4_len >= 8) {
		r.icmp_checked = true; r.type = l4[0]; r.code = l4[1];
		r.icmp_csum_ok = vayu_probe_sum(l4, r.l4_len, 0) == 0xffff;
	}
	if (r.proto == 17 && r.l4_len >= 8 && vayu_probe_be16(l4 + 4) == r.l4_len) {
		r.udp_checked = true;
		r.udp_csum_ok = vayu_probe_be16(l4 + 6) != 0 && vayu_probe_sum(l4, r.l4_len, vayu_probe_udp_seed(ip, r.l4_len)) == 0xffff;
	}
	return r;
}

enum vayu_probe_qmap_reason { VAYU_QB_OK, VAYU_QB_SHORT, VAYU_QB_ZERO, VAYU_QB_PADDING, VAYU_QB_INCOMPLETE, VAYU_QB_EMPTY };
struct vayu_probe_qmap_check {
	enum vayu_probe_qmap_reason reason;
	bool all_zero, header_known;
	uint16_t length;
	uint8_t flags, mux, pad;
};
static inline const char *
vayu_probe_qmap_reason(enum vayu_probe_qmap_reason reason)
{
	switch (reason) {
	case VAYU_QB_OK: return "ok";
	case VAYU_QB_SHORT: return "short_header";
	case VAYU_QB_ZERO: return "zero_len";
	case VAYU_QB_PADDING: return "padding_invalid";
	case VAYU_QB_INCOMPLETE: return "incomplete";
	default: return "empty_payload";
	}
}
static inline struct vayu_probe_qmap_check
vayu_probe_qmap_check(const uint8_t *p, size_t n)
{
	struct vayu_probe_qmap_check r = { .reason = VAYU_QB_SHORT, .all_zero = true };
	if (!p) { r.all_zero = false; return r; }
	for (size_t i = 0; i < n; i++) if (p[i]) { r.all_zero = false; break; }
	if (n < 4) return r;
	unsigned len = vayu_probe_be16(p + 2), pad = p[0] & 63;
	if (!len) r.reason = VAYU_QB_ZERO;
	else if (pad > len) r.reason = VAYU_QB_PADDING;
	else if (len > n - 4) r.reason = VAYU_QB_INCOMPLETE;
	else if (len == pad) r.reason = VAYU_QB_EMPTY;
	else r.reason = VAYU_QB_OK;
	/* Failed candidates may be unknown residual data, not a trusted MAP header. */
	r.header_known = r.reason == VAYU_QB_OK || (r.reason == VAYU_QB_ZERO && r.all_zero);
	if (r.header_known) { r.flags = p[0]; r.mux = p[1]; r.pad = pad; r.length = len; }
	return r;
}

struct vayu_probe_dl_marker {
	bool valid, start, flows_fit;
	uint32_t seq, bytes, packets, flows;
};
/* Both downstream V1 and V2 handlers read these common scalar fields as LE.
 * No claim about negotiated marker version or variable flow descriptors. */
static inline struct vayu_probe_dl_marker
vayu_probe_dl_marker(const uint8_t *p, size_t n, bool next)
{
	struct vayu_probe_dl_marker r = { 0 };
	if (!p || next || n < 8 || (p[1] & 3) || (p[0] != 7 && p[0] != 8)) return r;
	r.start = p[0] == 7;
	if (n < (r.start ? 24u : 12u)) return r;
	r.valid = true; r.seq = vayu_probe_le32(p + 8);
	if (r.start) {
		r.bytes = vayu_probe_le32(p + 12); r.packets = vayu_probe_le32(p + 16); r.flows = vayu_probe_le32(p + 20);
		r.flows_fit = r.flows <= (n - 24) / 16;
	}
	return r;
}

#define VAYU_DNS_PROBE_SIZE 57u
#define VAYU_DNS_PROBE_PORT 49152u
static const uint8_t vayu_dns_question[] = { 7,'e','x','a','m','p','l','e',3,'c','o','m',0,0,1,0,1 };
static inline size_t
vayu_probe_build_dns(uint8_t *p, size_t cap, uint32_t src, uint32_t dns, unsigned seq)
{
	if (!p || cap < VAYU_DNS_PROBE_SIZE || !src || !dns || seq < 1 || seq > 4) return 0;
	for (size_t i = 0; i < VAYU_DNS_PROBE_SIZE; i++) p[i] = 0;
	p[0] = 0x45; p[8] = 64; p[9] = 17;
	vayu_probe_put16(p + 2, VAYU_DNS_PROBE_SIZE); vayu_probe_put16(p + 4, (uint16_t)(0x7200 + seq));
	vayu_probe_put32(p + 12, src); vayu_probe_put32(p + 16, dns);
	vayu_probe_put16(p + 10, vayu_probe_checksum(p, 20));
	uint8_t *udp = p + 20, *d = udp + 8;
	vayu_probe_put16(udp, (uint16_t)(VAYU_DNS_PROBE_PORT + seq)); vayu_probe_put16(udp + 2, 53); vayu_probe_put16(udp + 4, VAYU_DNS_PROBE_SIZE - 20);
	vayu_probe_put16(d, (uint16_t)(0x7200 + seq)); d[2] = 1; d[5] = 1;
	for (unsigned i = 0; i < sizeof(vayu_dns_question); i++) d[12 + i] = vayu_dns_question[i];
	uint16_t sum = (uint16_t)~vayu_probe_sum(udp, VAYU_DNS_PROBE_SIZE - 20, vayu_probe_udp_seed(p, VAYU_DNS_PROBE_SIZE - 20));
	vayu_probe_put16(udp + 6, sum ? sum : 0xffff);
	return VAYU_DNS_PROBE_SIZE;
}
/* Validate serialized RR bounds without decoding or exposing names/RDATA. */
static inline bool
vayu_probe_dns_records(const uint8_t *d, size_t n)
{
	unsigned records = (unsigned)vayu_probe_be16(d+6) + vayu_probe_be16(d+8) + vayu_probe_be16(d+10);
	size_t at = 12 + sizeof(vayu_dns_question);
	if (records > 64) return false;
	for (unsigned r = 0; r < records; r++) {
		bool ended = false;
		for (unsigned labels = 0; labels < 128 && at < n; labels++) {
			unsigned tag = d[at++];
			if (!tag) { ended = true; break; }
			if ((tag & 0xc0) == 0xc0) {
				if (at >= n) return false;
				unsigned target = (tag & 63u) * 256u + d[at];
				if (target < 12 || target >= at-1) return false;
				at++; ended = true; break;
			}
			if ((tag & 0xc0) || tag > n-at) return false;
			at += tag;
		}
		if (!ended || at > n || n-at < 10) return false;
		size_t rdlen = vayu_probe_be16(d+at+8); at += 10;
		if (rdlen > n-at) return false;
		at += rdlen;
	}
	return true;
}
struct vayu_probe_dns_reply { uint8_t kind, seq, type, code, rcode; bool truncated; uint16_t answers; };
/* kind 1 DNS response, 2 correlated ICMP error, 0 not a valid matching probe. */
static inline struct vayu_probe_dns_reply
vayu_probe_dns_reply(const uint8_t *p, size_t n, uint32_t local, uint32_t dns, unsigned sent)
{
	struct vayu_probe_dns_reply r = { 0 };
	if (!p || n < 20 || !local || !dns || (p[0] >> 4) != 4) return r;
	size_t h = (p[0] & 15u) * 4, total = vayu_probe_be16(p + 2);
	if (h < 20 || h > n || total < h || total > n || (vayu_probe_be16(p + 6) & 0x3fff) || vayu_probe_checksum(p,h) || vayu_probe_be32(p + 16) != local) return r;
	const uint8_t *l4 = p + h; size_t len = total - h;
	if (p[9] == 17 && len >= 37 && vayu_probe_be32(p + 12) == dns && vayu_probe_be16(l4) == 53) {
		size_t ulen = vayu_probe_be16(l4 + 4);
		if (ulen < 37 || ulen > len || (vayu_probe_be16(l4 + 6) && vayu_probe_sum(l4,ulen,vayu_probe_udp_seed(p,ulen)) != 0xffff)) return r;
		unsigned port = vayu_probe_be16(l4 + 2);
		if (port <= VAYU_DNS_PROBE_PORT || port > VAYU_DNS_PROBE_PORT + 4) return r;
		unsigned seq = port - VAYU_DNS_PROBE_PORT;
		const uint8_t *d = l4 + 8;
		if (seq > sent || vayu_probe_be16(d) != 0x7200 + seq || !(d[2] & 0x80) || (d[2] & 0x78) || vayu_probe_be16(d + 4) != 1) return r;
		for (unsigned i = 0; i < sizeof(vayu_dns_question); i++) if (d[12 + i] != vayu_dns_question[i]) return r;
		if (!(d[2] & 2) && !vayu_probe_dns_records(d,ulen-8)) return r;
		r.kind = 1; r.seq = seq; r.rcode = d[3] & 15; r.truncated = (d[2] & 2) != 0; r.answers = vayu_probe_be16(d + 6);
	} else if (p[9] == 1 && len >= 36 && (l4[0] == 3 || l4[0] == 11 || l4[0] == 12) && !vayu_probe_checksum(l4,len)) {
		const uint8_t *q = l4 + 8; size_t available = len - 8, ih = (q[0] & 15u) * 4;
		if ((q[0] >> 4) != 4 || ih < 20 || ih > available || available - ih < 8 || q[9] != 17 ||
		    vayu_probe_be32(q + 12) != local || vayu_probe_be32(q + 16) != dns ||
		    (vayu_probe_be16(q + 6) & 0x3fff) || vayu_probe_checksum(q,ih)) return r;
		const uint8_t *u = q + ih; unsigned port = vayu_probe_be16(u);
		if (port <= VAYU_DNS_PROBE_PORT || port > VAYU_DNS_PROBE_PORT + 4 || vayu_probe_be16(u + 2) != 53) return r;
		unsigned seq = port - VAYU_DNS_PROBE_PORT;
		if (seq > sent || vayu_probe_be16(q + 4) != 0x7200 + seq) return r;
		r.kind = 2; r.seq = seq; r.type = l4[0]; r.code = l4[1];
	}
	return r;
}
#endif
