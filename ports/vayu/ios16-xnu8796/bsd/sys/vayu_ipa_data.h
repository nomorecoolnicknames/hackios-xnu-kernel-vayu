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
struct vayu_cell_idle_sample {
	uint64_t t, tx, completions, records, ip, first, errors;
};
struct vayu_l3_ref;
void vayu_ipa_data_idle_sample(struct vayu_cell_idle_sample *sample, bool finish);
bool vayu_ipa_data_idle_transmit(const void *packet, size_t length, struct vayu_cell_idle_sample *sample);
bool vayu_ipa_data_l3_transmit(const void *packet, size_t length, unsigned kind, const struct vayu_l3_ref *ref);
unsigned vayu_ipa_data_l3_finish(uint32_t generation);
/* Why the last L3 transmit did not happen. Diagnostic only: written when the caller passed an L3
 * reference (vayu_cell_probe_l3 / vayu_cell_probe_dl3 / vayu_cell_probe_dl4), never for a plain
 * vayu_ipa_data_transmit(); vayu_cell_probe_dl4=1 prints it. */
#define VAYU_L3_TX_OK            0u
#define VAYU_L3_TX_NOT_READY     1u     /* the data path gate is closed (filter_failed, stopping) */
#define VAYU_L3_TX_BUFFER        2u     /* the frame does not fit the channel buffer, or a wrong length */
#define VAYU_L3_TX_RING_FULL     3u     /* the TX ring has no free slot */
#define VAYU_L3_TX_NO_STATUS     4u     /* no status capture and no fix3 layer: the key is refused */
#define VAYU_L3_TX_POISONED      5u     /* the status stream saw an unexpected byte */
#define VAYU_L3_TX_NO_SESSION    6u     /* no WDS session for this generation */
#define VAYU_L3_TX_GENERATION    7u     /* the probe's generation is not the session's */
#define VAYU_L3_TX_REFERENCE     8u     /* the reference's own generation or source does not match */
#define VAYU_L3_TX_QMAP          9u     /* the QMAP header could not be encoded */
uint32_t vayu_ipa_data_l3_refuse(void);
const char *vayu_ipa_data_l3_refuse_name(uint32_t reason);
/* vayu_cell_probe_dl4=1: said from the IPA deferred thread, so a probe whose own thread stopped
 * between two steps is still reported, together with the state that would silence it. */
void vayu_cell_probe_dl4_check(void);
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
