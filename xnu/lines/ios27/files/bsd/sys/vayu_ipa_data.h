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
/* vayu IPA 4.1 / GSI 2.0 packet transport (separate from the modem QMI handshake). */
#ifndef _SYS_VAYU_IPA_DATA_H_
#define _SYS_VAYU_IPA_DATA_H_

#ifdef KERNEL
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* After ipa_fws and IPA HW init, before MPSS: channels, endpoints and empty tables.
 * vayu_ipa_data=1 opts in; 0 leaves only the control-plane handshake available. */
bool vayu_ipa_data_prepare(void);
/* False if the polling thread or a channel did not stop: caller must leave IPA powered. */
bool vayu_ipa_data_stop(void);
/* True only when all four channels started, RX was primed and all table commands completed.
 * A modem filter request which is not implemented clears this again; WDS must fail closed. */
bool vayu_ipa_data_ready(void);
void vayu_ipa_data_filter_error(void);
/* vayu_ipa_wan_after_qmi=1: phase 2 of the GSI start, WAN TX/RX after 0x22 (no-op without it). */
bool vayu_ipa_data_start_wan(const char *why);
/* Raw IP packet, copied into a QMAP/TX slot before returning. */
bool vayu_ipa_data_transmit(uint8_t mux, const void *packet, size_t length);
void vayu_ipa_flt_diag_poll(void);
void vayu_ipa_dl_observe_request(unsigned phase);
void vayu_ipa_dl_observe_deferred(void);
/* Diagnostic only, default 0: false after an accepted direct ping, true after its wait. */
void vayu_ipa_data_ping_diag(bool final);
void vayu_ipa_tx_diag_deferred(void);
void vayu_ipa_status_deferred(void);
void vayu_cell_boundary_session(bool up, uint32_t src, uint32_t dns, uint32_t generation);
void vayu_cell_boundary_probe(uint32_t generation);
void vayu_cell_boundary_deferred(void);
void vayu_cell_boundary_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif

#endif /* _SYS_VAYU_IPA_DATA_H_ */
