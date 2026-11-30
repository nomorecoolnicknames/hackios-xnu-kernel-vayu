/*
 * The Skywalk kernel pipe for bluetoothd's H4BC transport (bsd/dev/vayu_btsk.c), behind vayu_bt_skywalk=1
 * and, on xnu-12377, the vayu_bt.c hook's vayu27=1 + vayu_bt27=1. Needs SKYWALK and CONFIG_NEXUS_KERNEL_PIPE
 * (config/MASTER.arm64.vayu's SKYWALK_BASE has the second); without them only the H4 cutter exists.
 * Ported from oosexgang/hakios-xnu-kernel, branch mtk, commit c36d664 (redwood_btsk.c); APSL 2.0.
 */
#ifndef _SYS_VAYU_BTSK_H_
#define _SYS_VAYU_BTSK_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>
#include <uuid/uuid.h>

/* IOAOSSKYGETCHANNELUUID: bluetoothd's getsockopt on com.apple.uart.sk.bluetooth, 16 bytes (_IOR('T', 0x12, uuid_t)) */
#define VAYU_BTSK_GETCHANNELUUID        0x40105412u

/* Whole H4 packets out of a byte stream: 04 event, 02 ACL, 03 SCO; a packet up to one slot (2048 bytes). */
struct vayu_btsk_cut {
	uint8_t packet[2048];
	uint32_t have;          /* bytes of the packet so far */
	uint32_t need;          /* the head's length, then the whole packet's */
	uint32_t head;          /* 3, 5 or 4 by the type byte */
};

void vayu_btsk_cut_reset(struct vayu_btsk_cut *c);
uint32_t vayu_btsk_cut_feed(struct vayu_btsk_cut *c, const uint8_t *bytes, uint32_t count,
    void (*put)(void *context, const uint8_t *packet, uint32_t length), void *context);

/* Make the nexus once; true when it exists (its UUID can be given out). Not called unless vayu_bt_skywalk=1. */
bool vayu_btsk_init(void);
/* The nexus's UUID; false before vayu_btsk_init() made it. */
bool vayu_btsk_uuid(uuid_t out);
/* The controller's bytes for an open channel's RX ring; false (and nothing taken) when no channel is open. */
bool vayu_btsk_deliver(const uint8_t *bytes, uint32_t count);

/* vayu_bt.c: one H4 packet from the channel's TX ring into the kctl TX ring, all or nothing. */
bool vayu_bt_skywalk_tx(const uint8_t *bytes, uint32_t count);
/* vayu_bt.c: its printf, which also goes into the loader's log. */
int vayu_bt_printf(const char *format, ...) __printflike(1, 2);

#endif /* _SYS_VAYU_BTSK_H_ */
