/* vayu cellular data-session control plane (DPM/WDA/WDS), not the packet data path. */
#ifndef _SYS_VAYU_CELL_DATA_H_
#define _SYS_VAYU_CELL_DATA_H_

#ifdef KERNEL
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct vayu_qrtr;

/* Enabled by vayu_cell_data=1 (legacy full path) or vayu_cell_lte=1 (control plane after the IPA
 * QMI handshake; APN internet by default) after vayu_cell_start(). */
void vayu_cell_data_start(struct vayu_qrtr *q);
void vayu_cell_data_stop(void);
/* The NAS client reports the current registration; data setup starts only on true. */
void vayu_cell_data_registered(bool registered);
/* NAS should poll promptly while registration/data setup is pending. */
bool vayu_cell_data_pending(void);
/* Sleepable probe thread requests a bounded counter read from the WDS owner. */
bool vayu_cell_data_probe_stats(bool after);
struct vayu_cell_probe_delta {
	bool tx_valid, rx_valid, drop_valid;
	uint64_t tx, rx, drop;
};
void vayu_cell_data_probe_delta(struct vayu_cell_probe_delta *delta);
struct vayu_cell_idle_sample;
bool vayu_cell_data_idle_wait(uint64_t floor, uint64_t *seq, uint64_t *dorm_ms);
int vayu_cell_data_idle_tx(uint64_t seq, const void *packet, size_t length, struct vayu_cell_idle_sample *sample);
bool vayu_cell_data_idle_finish(uint64_t *active_ms);
bool vayu_cell_data_observe_probes(bool after);
#endif

#endif /* _SYS_VAYU_CELL_DATA_H_ */
