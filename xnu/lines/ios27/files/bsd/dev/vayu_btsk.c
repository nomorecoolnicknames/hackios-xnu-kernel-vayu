/*
 * The Skywalk channel iOS's bluetoothd reaches the Bluetooth controller by, on the POCO X3 Pro (vayu,
 * SM8150), behind vayu_bt_skywalk=1 (off by default; see vayu_bt.c) -- and thereby behind the file's two
 * gates on xnu-12377, vayu27=1 and vayu_bt27=1 (the VAYU_HOOK of vayu_bt.c): this file has no start of
 * its own and makes nothing without them.
 *
 * bluetoothd's default HCI transport, with no BT_HCI_TRANSPORT in its environment, is "H4BC": it looks up
 * the kernel control com.apple.uart.sk.bluetooth (vayu_bt.c registers it as BT_KCTL_ALIAS_NAME), sets a
 * channel specification on it (IOAOSSKYSETCHANNELSPEC, a setsockopt), asks for a channel's UUID
 * (IOAOSSKYGETCHANNELUUID, getsockopt 0x40105412, 16 bytes), then os_channel_create()s that channel,
 * syncs its rings and waits for them on a kqueue. On an iPhone the other end is Apple's IOSkywalkFamily, a
 * kernel pipe (NEXUS_TYPE_KERNEL_PIPE) whose "driver" is the Bluetooth UART's. Here the other end is the
 * Qualcomm controller behind vayu_bt.c's H4 path, and this file is the pipe's provider, made by
 * bsd/skywalk/nexus/kpipe/nx_kpipe_loopback.c's pattern:
 *   user TX ring -> btsk_sync_tx -> each slot's H4 bytes into vayu_bt.c's kctl TX ring (vayu_bt_skywalk_tx),
 *                   which step 9's io thread drains through the same H4 framer and VSC shim as the socket;
 *   controller   -> vayu_bt.c's bt_deliver_to_host -> vayu_btsk_deliver: cut into whole H4 packets here,
 *                   queued, and btsk_sync_rx puts one packet in each slot of the user's RX ring.
 * Nothing here touches hardware: the only device the bytes reach is the UART vayu_bt.c already owns.
 *
 * Ported from oosexgang/hakios-xnu-kernel, branch mtk, commit c36d664 (xnu/files/bsd/dev/redwood_btsk.c, and
 * the IOAOSSKYGETCHANNELUUID answer of redwood_connsys.c's bt_ctl_getopt), APSL 2.0 as that kernel and this
 * file. What is different: the MT6631/STP transport is replaced by vayu_bt.c's Qualcomm H4 path; RX is cut
 * at H4 packet boundaries (upstream filled a slot with whatever bytes were queued); a TX packet the ring
 * cannot take is counted and said instead of dropped silently; a selftest (vayu_bt_skywalk_selftest=1).
 */

#include <kern/locks.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/random.h>
#include <sys/vayu_btsk.h>

#if SKYWALK && CONFIG_NEXUS_KERNEL_PIPE
#include <skywalk/os_skywalk_private.h>
#endif

/* ---- the H4 cutter: whole packets out of the controller's byte stream (no Skywalk in it, for the selftest) ---- */

void
vayu_btsk_cut_reset(struct vayu_btsk_cut *c)
{
	c->have = 0;
	c->need = 0;
	c->head = 0;
}

/*
 * Bytes from the controller, in any pieces; each whole H4 packet (type byte first) is handed to put().
 * 04 event: 3-byte head (type, code, length u8); 02 ACL: 5 (type, handle le16, length le16); 03 SCO: 4
 * (type, handle le16, length u8). vayu_bt.c's framer has taken the in-band sleep bytes out already; any
 * other byte where a packet should begin is dropped and counted. Returns the bytes dropped.
 */
uint32_t
vayu_btsk_cut_feed(struct vayu_btsk_cut *c, const uint8_t *bytes, uint32_t count,
    void (*put)(void *context, const uint8_t *packet, uint32_t length), void *context)
{
	uint32_t dropped = 0;

	for (uint32_t i = 0; i < count; i++) {
		uint8_t b = bytes[i];

		if (c->have == 0) {
			if (b != 0x04 && b != 0x02 && b != 0x03) {
				dropped++;
				continue;
			}
			c->head = b == 0x04 ? 3 : b == 0x02 ? 5 : 4;
			c->need = c->head;
		}
		c->packet[c->have++] = b;
		if (c->have < c->need) {
			continue;
		}
		if (c->need == c->head) {
			/* the head is complete: its length field gives the body's */
			uint32_t body = c->packet[0] == 0x04 ? c->packet[2] :
			    c->packet[0] == 0x02 ? (uint32_t)(c->packet[3] | c->packet[4] << 8) : c->packet[3];

			if (c->head + body > sizeof(c->packet)) {
				dropped += c->have;     /* no slot holds it: dropped, and the next byte must begin a packet */
				vayu_btsk_cut_reset(c);
				continue;
			}
			if (body != 0) {
				c->need = c->head + body;
				continue;
			}
		}
		put(context, c->packet, c->have);
		vayu_btsk_cut_reset(c);
	}
	return dropped;
}

#if SKYWALK && CONFIG_NEXUS_KERNEL_PIPE

static LCK_GRP_DECLARE(btsk_lck_grp, "vayu-btsk");
static LCK_MTX_DECLARE(btsk_lock, &btsk_lck_grp);

/* Whole packets waiting for the user's RX ring: their bytes in one FIFO, their lengths in another. */
#define BTSK_RXQ_BYTES          16384u
#define BTSK_RXQ_PACKETS        256u
static uint8_t btsk_rxq[BTSK_RXQ_BYTES];
static uint32_t btsk_rxq_head, btsk_rxq_count;
static uint16_t btsk_rxl[BTSK_RXQ_PACKETS];
static uint32_t btsk_rxl_head, btsk_rxl_count;
static struct vayu_btsk_cut btsk_cut;

static nexus_controller_t btsk_ncd;
static uuid_t btsk_dom_uuid, btsk_prov_uuid, btsk_nx_uuid;
static bool btsk_ready;                 /* the nexus exists: its UUID can be given out */
static bool btsk_started;
static uintptr_t btsk_nx_ctx;
static kern_channel_ring_t btsk_txring, btsk_rxring;
static kern_pbufpool_t btsk_tx_pp, btsk_rx_pp;

static uint32_t btsk_said;
static uint32_t btsk_rx_dropped_packets, btsk_rx_dropped_bytes, btsk_tx_refused;
static uint64_t btsk_rx_packets, btsk_tx_packets;

#define SAY(...) do { if (btsk_said < 200) { btsk_said++; vayu_bt_printf(__VA_ARGS__); } } while (0)

/* Under btsk_lock: forget every queued packet and the cutter's partial one (a new channel starts clean). */
static void
btsk_rxq_clear_locked(void)
{
	btsk_rxq_head = btsk_rxq_count = 0;
	btsk_rxl_head = btsk_rxl_count = 0;
	vayu_btsk_cut_reset(&btsk_cut);
}

/* The cutter's put(): one whole packet into the queue, under btsk_lock; all of it or none. */
static void
btsk_rxq_put(__unused void *context, const uint8_t *packet, uint32_t length)
{
	if (btsk_rxl_count == BTSK_RXQ_PACKETS || length > BTSK_RXQ_BYTES - btsk_rxq_count) {
		btsk_rx_dropped_packets++;
		btsk_rx_dropped_bytes += length;
		return;
	}
	for (uint32_t i = 0; i < length; i++) {
		btsk_rxq[(btsk_rxq_head + btsk_rxq_count + i) % BTSK_RXQ_BYTES] = packet[i];
	}
	btsk_rxq_count += length;
	btsk_rxl[(btsk_rxl_head + btsk_rxl_count) % BTSK_RXQ_PACKETS] = (uint16_t)length;
	btsk_rxl_count++;
	btsk_rx_packets++;
}

static errno_t
btsk_dom_init(__unused kern_nexus_domain_provider_t domprov)
{
	return 0;
}

static void
btsk_dom_fini(__unused kern_nexus_domain_provider_t domprov)
{
}

static errno_t
btsk_pre_connect(__unused kern_nexus_provider_t nxprov, proc_t p, kern_nexus_t nexus, nexus_port_t port,
    kern_channel_t channel, void **ch_ctx)
{
	errno_t error = kern_nexus_get_pbufpool(nexus, &btsk_tx_pp, &btsk_rx_pp);

	*ch_ctx = channel;
	SAY("vayu-bt: skywalk: pre_connect by pid %d, port %u: packet pools %s (%d)\n", proc_pid(p), port,
	    btsk_tx_pp != NULL && btsk_rx_pp != NULL ? "both" : "NOT BOTH", error);
	return 0;
}

static errno_t
btsk_connected(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_t channel)
{
	SAY("vayu-bt: skywalk: the channel is connected\n");
	return 0;
}

static void
btsk_pre_disconnect(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_t channel)
{
	SAY("vayu-bt: skywalk: pre_disconnect\n");
}

static void
btsk_disconnected(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_t channel)
{
	SAY("vayu-bt: skywalk: disconnected (RX %llu packets, %u dropped; TX %llu packets, %u refused)\n",
	    btsk_rx_packets, btsk_rx_dropped_packets, btsk_tx_packets, btsk_tx_refused);
}

static errno_t
btsk_ring_init(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_t channel,
    kern_channel_ring_t ring, boolean_t is_tx_ring, void **ring_ctx)
{
	lck_mtx_lock(&btsk_lock);
	if (is_tx_ring) {
		btsk_txring = ring;
	} else {
		btsk_rxring = ring;
		btsk_rxq_clear_locked();        /* bytes from before this channel are not its answers */
	}
	lck_mtx_unlock(&btsk_lock);
	*ring_ctx = ring;
	SAY("vayu-bt: skywalk: the %s ring is made\n", is_tx_ring ? "TX" : "RX");
	return 0;
}

static void
btsk_ring_fini(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, kern_channel_ring_t ring)
{
	lck_mtx_lock(&btsk_lock);
	if (ring == btsk_txring) {
		btsk_txring = NULL;
	} else if (ring == btsk_rxring) {
		btsk_rxring = NULL;
		btsk_rxq_clear_locked();
	}
	lck_mtx_unlock(&btsk_lock);
}

static errno_t
btsk_slot_init(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_ring_t ring,
    channel_slot_t slot, __unused uint32_t slot_id, struct kern_slot_prop **slot_prop_addr, void **pslot_ctx)
{
	*slot_prop_addr = NULL;
	*pslot_ctx = slot;
	return 0;
}

static void
btsk_slot_fini(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_ring_t ring,
    __unused channel_slot_t slot, __unused uint32_t slot_id)
{
}

/* The user's packets, one H4 packet a slot, to the controller through vayu_bt.c's TX ring. */
static errno_t
btsk_sync_tx(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, kern_channel_ring_t ring,
    __unused uint32_t flags)
{
	kern_channel_slot_t slot = kern_channel_get_next_slot(ring, NULL, NULL), last = NULL;

	while (slot != NULL) {
		kern_packet_t ph = kern_channel_slot_get_packet(ring, slot);

		if (ph != 0) {
			kern_buflet_t buf = kern_packet_get_next_buflet(ph, NULL);

			if (buf != NULL) {
				uint8_t *base = kern_buflet_get_data_address(buf);
				/* xnu-12377 widened these to 32 bits (os_packet.h); the values are the slot's 2048 bytes */
				uint32_t length = kern_buflet_get_data_length(buf), offset = kern_buflet_get_data_offset(buf);

				if (base != NULL && length > 0) {
					if (vayu_bt_skywalk_tx(base + offset, length)) {
						btsk_tx_packets++;
					} else {
						btsk_tx_refused++;
						if (btsk_tx_refused == 1 || btsk_tx_refused % 100 == 0) {
							vayu_bt_printf("vayu-bt: skywalk: TX: a packet of %u bytes refused (the TX ring "
							    "is full; %u so far)\n", length, btsk_tx_refused);
						}
					}
				}
			}
			(void)kern_channel_slot_detach_packet(ring, slot, ph);
			if (btsk_tx_pp != NULL) {
				kern_pbufpool_free(btsk_tx_pp, ph);
			}
		}
		last = slot;
		slot = kern_channel_get_next_slot(ring, slot, NULL);
	}
	if (last != NULL) {
		kern_channel_advance_slot(ring, last);
	}
	(void)kern_channel_reclaim(ring);
	return 0;
}

/* The controller's packets into the user's RX ring, one whole H4 packet a slot. */
static errno_t
btsk_sync_rx(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, kern_channel_ring_t ring,
    __unused uint32_t flags)
{
	kern_channel_slot_t slot, last = NULL;

	(void)kern_channel_reclaim(ring);
	slot = kern_channel_get_next_slot(ring, NULL, NULL);
	lck_mtx_lock(&btsk_lock);
	while (slot != NULL && btsk_rxl_count > 0 && btsk_rx_pp != NULL) {
		kern_packet_t ph = 0;
		kern_buflet_t buf;
		uint8_t *base;
		uint32_t room, n = btsk_rxl[btsk_rxl_head];

		if (kern_pbufpool_alloc_nosleep(btsk_rx_pp, 1, &ph) != 0 || ph == 0) {
			SAY("vayu-bt: skywalk: no packet for an RX slot\n");
			break;
		}
		buf = kern_packet_get_next_buflet(ph, NULL);
		base = buf != NULL ? kern_buflet_get_data_address(buf) : NULL;
		room = buf != NULL ? kern_buflet_get_data_limit(buf) : 0;
		if (base == NULL || room == 0) {
			kern_pbufpool_free(btsk_rx_pp, ph);
			break;
		}
		if (n > room) {
			/* a slot is 2048 bytes and no H4 packet of this controller is longer: should not happen */
			SAY("vayu-bt: skywalk: an RX packet of %u bytes does not fit a slot of %u: dropped\n", n, room);
			kern_pbufpool_free(btsk_rx_pp, ph);
			btsk_rxq_head = (btsk_rxq_head + n) % BTSK_RXQ_BYTES;
			btsk_rxq_count -= n;
			btsk_rxl_head = (btsk_rxl_head + 1) % BTSK_RXQ_PACKETS;
			btsk_rxl_count--;
			btsk_rx_dropped_packets++;
			btsk_rx_dropped_bytes += n;
			continue;
		}
		for (uint32_t i = 0; i < n; i++) {
			base[i] = btsk_rxq[(btsk_rxq_head + i) % BTSK_RXQ_BYTES];
		}
		(void)kern_buflet_set_data_offset(buf, 0);
		(void)kern_buflet_set_data_length(buf, n);
		(void)kern_packet_finalize(ph);
		if (kern_channel_slot_attach_packet(ring, slot, ph) != 0) {
			kern_pbufpool_free(btsk_rx_pp, ph);
			break;                          /* the packet stays queued for the next sync */
		}
		btsk_rxq_head = (btsk_rxq_head + n) % BTSK_RXQ_BYTES;
		btsk_rxq_count -= n;
		btsk_rxl_head = (btsk_rxl_head + 1) % BTSK_RXQ_PACKETS;
		btsk_rxl_count--;
		last = slot;
		slot = kern_channel_get_next_slot(ring, slot, NULL);
	}
	lck_mtx_unlock(&btsk_lock);
	if (last != NULL) {
		kern_channel_advance_slot(ring, last);
	}
	return 0;
}

bool
vayu_btsk_deliver(const uint8_t *bytes, uint32_t count)
{
	kern_channel_ring_t ring;
	uint32_t dropped_before, dropped, cut;

	lck_mtx_lock(&btsk_lock);
	if (!btsk_ready || btsk_rxring == NULL) {
		lck_mtx_unlock(&btsk_lock);
		return false;                   /* no channel: the socket and the tty have the bytes, as without this */
	}
	dropped_before = btsk_rx_dropped_packets;
	cut = vayu_btsk_cut_feed(&btsk_cut, bytes, count, btsk_rxq_put, NULL);
	dropped = btsk_rx_dropped_packets - dropped_before;
	ring = btsk_rxring;
	lck_mtx_unlock(&btsk_lock);
	if (cut != 0) {
		SAY("vayu-bt: skywalk: RX: %u byte(s) where no H4 packet begins: dropped\n", cut);
	}
	if (dropped != 0) {
		SAY("vayu-bt: skywalk: RX: the queue is full: %u packet(s) dropped (%u in all)\n", dropped,
		    btsk_rx_dropped_packets);
	}
	(void)kern_channel_notify(ring, 0);
	return true;
}

bool
vayu_btsk_uuid(uuid_t out)
{
	bool ready;

	lck_mtx_lock(&btsk_lock);
	ready = btsk_ready;
	if (ready) {
		uuid_copy(out, btsk_nx_uuid);
	}
	lck_mtx_unlock(&btsk_lock);
	return ready;
}

bool
vayu_btsk_init(void)
{
	nexus_attr_t nxa = NULL;
	errno_t error;
	uuid_string_t text;
	struct kern_nexus_domain_provider_init dom_init = {
		.nxdpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION,
		.nxdpi_flags = 0,
		.nxdpi_init = btsk_dom_init,
		.nxdpi_fini = btsk_dom_fini,
	};
	struct kern_nexus_provider_init prov_init = {
		.nxpi_version = KERN_NEXUS_PROVIDER_CURRENT_VERSION,
		.nxpi_flags = NXPIF_VIRTUAL_DEVICE,
		.nxpi_pre_connect = btsk_pre_connect,
		.nxpi_connected = btsk_connected,
		.nxpi_pre_disconnect = btsk_pre_disconnect,
		.nxpi_disconnected = btsk_disconnected,
		.nxpi_ring_init = btsk_ring_init,
		.nxpi_ring_fini = btsk_ring_fini,
		.nxpi_slot_init = btsk_slot_init,
		.nxpi_slot_fini = btsk_slot_fini,
		.nxpi_sync_tx = btsk_sync_tx,
		.nxpi_sync_rx = btsk_sync_rx,
		.nxpi_tx_doorbell = NULL,
	};
	struct kern_nexus_init nx_init = {
		.nxi_version = KERN_NEXUS_CURRENT_VERSION,
		.nxi_flags = 0,
		.nxi_tx_pbufpool = NULL,
		.nxi_rx_pbufpool = NULL,
	};

	lck_mtx_lock(&btsk_lock);
	if (btsk_started) {
		bool ready = btsk_ready;

		lck_mtx_unlock(&btsk_lock);
		return ready;
	}
	btsk_started = true;
	lck_mtx_unlock(&btsk_lock);

	read_random(&btsk_nx_ctx, sizeof(btsk_nx_ctx));
	error = kern_nexus_register_domain_provider(NEXUS_TYPE_KERNEL_PIPE, (const uint8_t *)"vayu_bt", &dom_init,
	    sizeof(dom_init), &btsk_dom_uuid);
	if (error != 0) {
		vayu_bt_printf("vayu-bt: skywalk: the domain provider: error %d\n", error);
		return false;
	}
	if ((error = kern_nexus_controller_create(&btsk_ncd)) != 0) {
		vayu_bt_printf("vayu-bt: skywalk: the nexus controller: error %d\n", error);
		return false;
	}
	if ((error = kern_nexus_attr_create(&nxa)) != 0) {
		vayu_bt_printf("vayu-bt: skywalk: the nexus attributes: error %d\n", error);
		return false;
	}
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_ANONYMOUS, 1);   /* bluetoothd runs as mobile */
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_TX_RINGS, 1);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_RX_RINGS, 1);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_TX_SLOTS, 64);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_RX_SLOTS, 64);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_SLOT_BUF_SIZE, 2048);
	error = kern_nexus_controller_register_provider(btsk_ncd, btsk_dom_uuid, (const uint8_t *)"com.apple.nexus.vayu_bt",
	    &prov_init, sizeof(prov_init), nxa, &btsk_prov_uuid);
	kern_nexus_attr_destroy(nxa);
	if (error != 0) {
		vayu_bt_printf("vayu-bt: skywalk: the provider: error %d\n", error);
		return false;
	}
	error = kern_nexus_controller_alloc_provider_instance(btsk_ncd, btsk_prov_uuid, (const void *)btsk_nx_ctx, NULL,
	    &btsk_nx_uuid, &nx_init);
	if (error != 0) {
		vayu_bt_printf("vayu-bt: skywalk: the provider's instance: error %d\n", error);
		return false;
	}
	lck_mtx_lock(&btsk_lock);
	btsk_ready = true;
	lck_mtx_unlock(&btsk_lock);
	uuid_unparse_upper(btsk_nx_uuid, text);
	vayu_bt_printf("vayu-bt: skywalk: the kernel pipe %s is up (64 slots of 2048 bytes each way); its UUID is "
	    "getsockopt %#x on %s\n", text, VAYU_BTSK_GETCHANNELUUID, "com.apple.uart.sk.bluetooth");
	return true;
}

#else /* !(SKYWALK && CONFIG_NEXUS_KERNEL_PIPE) */

bool
vayu_btsk_init(void)
{
	vayu_bt_printf("vayu-bt: skywalk: this kernel is built without Skywalk: vayu_bt_skywalk=1 does nothing\n");
	return false;
}

bool
vayu_btsk_deliver(__unused const uint8_t *bytes, __unused uint32_t count)
{
	return false;
}

bool
vayu_btsk_uuid(__unused uuid_t out)
{
	return false;
}

#endif /* SKYWALK && CONFIG_NEXUS_KERNEL_PIPE */
