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
/* vayu IPA 4.1 bring-up and its modem-facing readiness gate. */
#ifndef _SYS_VAYU_IPA_H_
#define _SYS_VAYU_IPA_H_

#ifdef KERNEL
#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

struct vayu_qrtr;

/* Pre-modem stage: IPA PAS, clock, memory/SMMU and SMP2P prerequisites (opt-in vayu_ipa=1). */
void vayu_ipa_prepare(void);
/* After MPSS is up (vayu_modem.c step 2): -1 vayu_ipa not asked, 0 IPA/GSI not up, 1 up.
 * With vayu_ipa_loader=1 the AP does no PAS, so 1 means the modem brought IPA/GSI up itself. */
int vayu_ipa_modem_probe(void);
/* QRTR stage: modem's IPA service 0x31, INIT_MODEM_DRIVER and the host indication path. */
void vayu_ipa_start(struct vayu_qrtr *q);
void vayu_ipa_stop(void);
void vayu_ipa_prepare_stop(void);
bool vayu_ipa_smmu_enable(void);
/* vayu_ipa_fault_dump=1: one "ipa-fault:" line of the SMMU's recorded faults for the IPA streams (reads only);
 * the OR of the fault status words, 0 when none. */
uint32_t vayu_ipa_smmu_faults(const char *when);
/* SMP2P "ipa" entries: ours (item 428) and the modem's (item 435), found by name. */
void vayu_ipa_smp2p_read(bool *ours_found, uint32_t *ours, bool *theirs_found, uint32_t *theirs);
/* a11-qmi: the value our 428 "ipa" entry is made with before MPSS (3, or 0 with vayu_ipa_smp2p_mainline=1),
 * and whether that mainline mode is on (vayu_ipa_qmi.c then skips its 0 -> 3 dance). */
uint32_t vayu_ipa_smp2p_initial(void);
bool vayu_ipa_smp2p_is_mainline(void);
/* True only after this boot's verification of our own 428 entry after MPSS, never from stale Android
 * SMEM. It says nothing about the modem's 435 entry. */
bool vayu_ipa_modem_started(void);
/* vayu_ipa_qmi=N stage (absent: 2). 0 none, 1 SMP2P + lookup, 2 INIT_MODEM_DRIVER handshake,
 * 3 + read-only WDS probe, 4 + WDS Start allowed (vayu_cell_data). */
uint32_t vayu_ipa_qmi_stage(void);
/* Only true after the modem accepted INIT_MODEM_DRIVER and INIT_COMPLETE was sent. WDS Start must
 * not run before this: 0641 showed ipa_ipfltr.init_done FATAL without it. */
bool vayu_ipa_ready(void);
/* a11: read only, one or two lines: the modem's crash-reason item 421 and its SMP2P item 435 entries. */
void vayu_ipa_modem_snapshot(const char *when);
/* a11: the modem sent DRIVER_INIT_COMPLETE (0x35) and it was answered (INIT said "init pending" until then). */
bool vayu_ipa_modem_init_complete(void);
/* True when a run was explicitly enabled but has not become ready; useful to explain the gate. */
bool vayu_ipa_pending(void);
/* AP->modem and modem->AP IPA endpoint IDs from the vayu IPA 4.1 table (2 and 11). */
void vayu_ipa_modem_endpoints(uint32_t *to_modem, uint32_t *from_modem);
/* Read IPA_SHARED_MEM_SIZE-derived restricted bytes, required by INIT_MODEM_DRIVER. */
uint32_t vayu_ipa_restricted_bytes(void);
/* Base of the IPA local SW SRAM this boot uses (0x1e47000 with vayu_ipa_sram=1, else 0x1e50000). */
uint32_t vayu_ipa_sram_base(void);
/* Read the uC shared area, polling up to ms for INIT_COMPLETED; logs one line with the raw values.
 * True when the uC said IPA_HW_2_CPU_RESPONSE_INIT_COMPLETED. */
bool vayu_ipa_uc_look(const char *when, uint64_t ms);
/* c-cell: the uC's own INIT_COMPLETED was read from its shared area this boot (by vayu_ipa_uc_look or
 * vayu_ipa_uc_watch=1). Not the modem's 0x35 and not the skip_uc_load the AP asked for. */
bool vayu_ipa_uc_hw_ready(void);
/* Read AP IRQ status and the uC header around the first INIT_MODEM_DRIVER request. */
void vayu_ipa_init_snapshot(const char *phase);
bool vayu_ipa_init_observe_start(uint32_t timeout_ms);
void vayu_ipa_init_observe_end(int result);
/* CELL5: diagnostic reads only; the resource-table opt-in also enables this. */
bool vayu_ipa_diag5_enabled(void);
void vayu_ipa_diag5_snapshot(const char *phase);
void vayu_ipa_diag5_probe_result(int ret, uint16_t result, uint16_t error);
void vayu_ipa_diag5_qrtr(uint32_t command, uint32_t node, uint32_t port,
    uint32_t service, uint32_t instance, uint32_t server_node, uint32_t server_port);
/* c-cell vayu_ipa_uc_counter_notify=1: stock ipa3_uc_map_cntr_reg_notify(), the uC command DEBUG_GET_INFO
 * (IPA 4.1, after both the INIT_MODEM_DRIVER answer and 0x35). 1 completed, 0 not sent, -1 no completion. */
int vayu_ipa_uc_counter_notify(const char *why);
/* "about to <what>" with the usual pause (ipa_post_auth_ms/ipa_step_ms), for other IPA files. */
void vayu_ipa_step(const char *what);
/* The same, only with vayu_ipa_pause_trace=1 (vayu_ipa_data.c: before each GSI/endpoint group). */
void vayu_ipa_data_step(const char *what);
/* vayu_ipa_data_trace=1 (vayu_ipa_data.c): one persist breadcrumb (stage "GSI data path") for a single
 * GSI/IPA access at pa, BEFORE it (done false) or AFTER it. The tag is copied into the record. */
void vayu_ipa_data_mark(const char *tag, uint32_t pa, bool write, bool done);
/* vayu_ipa_timeline=1 (vayu_ipa.c): one "ipa-tl:" event, timed from MPSS up and kept for the SUMMARY;
 * nothing without the boot-arg. vayu_ipa_tl_summary() repeats the whole timeline now. */
void vayu_ipa_tl(const char *format, ...) __printflike(1, 2);
void vayu_ipa_tl_summary(const char *why);

bool vayu_ipa_filter_smem(uint64_t *phys, const volatile uint8_t **virt, uint32_t *size);
bool vayu_ipa_smmu_cb6_read(uint32_t *fsr, uint64_t *far);

#endif

#endif /* _SYS_VAYU_IPA_H_ */
