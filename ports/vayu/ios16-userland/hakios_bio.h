/*
 * The sensor's user-space half, as the two programs of this port use it: src/inject_bio.c
 * implements it, src/vayu_biod.c (and anything else that needs the part) calls it.
 *
 * This is AppleMesaLib's conversation with the sensor service (iokit/Kernel/MiniAppleBiometric.cpp:
 * IOServiceOpen type 1 and the selectors the study read out of the 20F66 cache), written as C so
 * that it can live both in a daemon and in an injected library. Nothing here decides anything about
 * a finger: a capture is a sample, a detect is a level, and a refusal is an errno.
 *
 * Every call is answered with 0 or an errno; none of them blocks longer than the kernel's own
 * capture timeout (boot-arg vayu_fp_capture_timeout, default 2000 ms).
 */
#ifndef _HAKIOS_BIO_H_
#define _HAKIOS_BIO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include <IOKit/IOKitLib.h>

#include "vayu_fp.h"

struct bio_mesa {
	io_connect_t connection;
	time_t       opened;            /* when it was opened, for the log and for the idle timeout */
};

int  bio_mesa_open(struct bio_mesa *mesa);              /* the service and Mesa's Open (selector 3) */
void bio_mesa_close(struct bio_mesa *mesa);
int  bio_mesa_status(struct bio_mesa *mesa, struct vayu_fp_info *info);
int  bio_mesa_capture(struct bio_mesa *mesa, void *buffer, size_t capacity, size_t *length);
int  bio_mesa_detect(struct bio_mesa *mesa);            /* 1 a finger, 0 none, otherwise -errno */
int  bio_mesa_reset(struct bio_mesa *mesa);
int  bio_mesa_provision(struct bio_mesa *mesa, const uint8_t payload[VAYU_FP_PROVISION_BYTES]);
int  bio_mesa_set_power(struct bio_mesa *mesa, int on);
int  bio_mesa_set_parameters(struct bio_mesa *mesa, const uint32_t *pairs, size_t count);
int  bio_mesa_set_timeouts(struct bio_mesa *mesa, unsigned capture_ms, unsigned detect_ms);
bool bio_mesa_present(void);                            /* is the service in the registry at all */
bool bio_mesa_usable(void);                             /* can this phone read a finger at all */

#endif /* _HAKIOS_BIO_H_ */
