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
/* Read-only diagnostic views; QMAP v1 control layout: downstream rmnet_map.h. */
#ifndef _SYS_VAYU_IPA_TX_DIAG_H_
#define _SYS_VAYU_IPA_TX_DIAG_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct vayu_ipa_map_diag {
	bool valid;
	uint8_t opcode, flags, kind, mux;
	uint32_t txn_wire; /* Four opaque bytes, printed in wire order, not host order. */
};
static inline struct vayu_ipa_map_diag
vayu_ipa_map_classify(const uint8_t *p, size_t n, uint8_t mux, bool next_header)
{
	struct vayu_ipa_map_diag r = { .mux = mux };
	if (next_header || n < 8 || p == NULL) return r;
	r.valid = true;
	r.opcode = p[0]; r.flags = p[1]; r.kind = p[1] & 3;
	r.txn_wire = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
	return r;
}
static inline const char *
vayu_ipa_map_name(uint8_t opcode)
{
	switch (opcode) {
	case 0: return "NONE";
	case 1: return "FLOW_DISABLE";
	case 2: return "FLOW_ENABLE";
	case 7: return "FLOW_START";
	case 8: return "FLOW_END";
	default: return "UNKNOWN";
	}
}
static inline const char *
vayu_ipa_map_kind(uint8_t kind)
{
	switch (kind & 3) {
	case 0: return "REQUEST";
	case 1: return "ACK";
	case 2: return "UNSUPPORTED";
	default: return "INVALID";
	}
}

struct vayu_ipa_safe_dump {
	uint8_t bytes[64], visible[64];
	size_t size;
};
/* Preserve offsets, never store raw addresses/options/L4 or unknown formats. */
static inline void
vayu_ipa_safe_qmap_dump(const uint8_t *p, size_t n, struct vayu_ipa_safe_dump *out)
{
	for (unsigned i = 0; i < 64; i++) out->bytes[i] = out->visible[i] = 0;
	out->size = n < 64 ? n : 64;
	if (p == NULL || n < 4) return;
	for (unsigned i = 0; i < 4; i++) { out->bytes[i] = p[i]; out->visible[i] = 1; }
	if (p[0] & 0xc0) return; /* No command payload or unparsed next header. */
	size_t payload = (size_t)p[2] << 8 | p[3];
	unsigned pad = p[0] & 63;
	if (payload > n - 4 || pad > payload || payload - pad < 20) return;
	const uint8_t *ip = p + 4;
	if ((ip[0] >> 4) == 4) {
		unsigned hdr = (ip[0] & 15u) * 4;
		size_t total = (size_t)ip[2] << 8 | ip[3];
		if (hdr < 20 || hdr > payload - pad || total < hdr || total > payload - pad) return;
		for (unsigned i = 0; i < 10; i++) { out->bytes[4 + i] = ip[i]; out->visible[4 + i] = 1; }
		/* IPv4 checksum also depends on the redacted addresses. */
	} else if ((ip[0] >> 4) == 6 && payload - pad >= 40) {
		size_t total = 40 + ((size_t)ip[4] << 8 | ip[5]);
		if (total > payload - pad) return;
		for (unsigned i = 0; i < 8; i++) { out->bytes[4 + i] = ip[i]; out->visible[4 + i] = 1; }
	}
}
#endif
